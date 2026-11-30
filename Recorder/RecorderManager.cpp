#include "RecorderManager.h"

#include "FrameSourceGStream.h"

#include "CommonStructs.h"
#include "rapidjson/document.h"
#include "rapidjson/writer.h"
#include "rapidjson/prettywriter.h"

#include "spdlog/spdlog.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <chrono>
#include <ctime>
#include <cstdlib> // for rand()
#include <vector>

// OpenSSL headers for decryption
#include <openssl/evp.h>

RecorderManager::RecorderManager() {}

RecorderManager::~RecorderManager() {}

inline std::string getTimesYMDhms() {
    auto now = std::chrono::system_clock::now();
    auto time_t_now = std::chrono::system_clock::to_time_t(now);
    std::tm tm_info;
    localtime_r(&time_t_now, &tm_info);
    std::ostringstream oss;
    oss << std::put_time(&tm_info, "%Y%m%d%H%M%S_");
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  now.time_since_epoch()) % 1000;
    oss << std::setfill('0') << std::setw(3) << ms.count();
    return oss.str();
}

void logger(const httplib::Request &req, const httplib::Response &res) {
    (void)req;
    (void)res;
}

// 解密 probe
GstPadProbeReturn decrypt_probe_callback(GstPad *pad, GstPadProbeInfo *info, gpointer user_data) {
    (void)pad;
    EVP_CIPHER_CTX *ctx = static_cast<EVP_CIPHER_CTX *>(user_data);
    GstPadProbeType type = GST_PAD_PROBE_INFO_TYPE(info);

    auto decrypt_inplace = [ctx](GstBuffer *buffer) {
        if (!buffer) return;
        GstMapInfo map;
        if (!gst_buffer_map(buffer, &map, GST_MAP_READWRITE)) {
            return;
        }
        if (map.size > 0) {
            int outlen = 0;
            EVP_DecryptUpdate(ctx, map.data, &outlen, map.data, map.size);
        }
        gst_buffer_unmap(buffer, &map);
    };

    if (type & GST_PAD_PROBE_TYPE_BUFFER_LIST) {
        GstBufferList *list = GST_PAD_PROBE_INFO_BUFFER_LIST(info);
        if (list) {
            list = gst_buffer_list_make_writable(list);
            if (list) {
                guint len = gst_buffer_list_length(list);
                for (guint i = 0; i < len; ++i)
                    decrypt_inplace(gst_buffer_list_get_writable(list, i));
                GST_PAD_PROBE_INFO_DATA(info) = list;
            }
        }
    } else if (type & GST_PAD_PROBE_TYPE_BUFFER) {
        GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
        buffer = gst_buffer_make_writable(buffer);
        if (!buffer) return GST_PAD_PROBE_OK;
        GST_PAD_PROBE_INFO_DATA(info) = buffer;
        decrypt_inplace(buffer);
    }
    return GST_PAD_PROBE_OK;
}

void RecorderManager::serviceListen() {
    server.set_logger(logger);

    server.Get("/debug", [&](const httplib::Request &, httplib::Response &res) {
        std::string html = R"(
        <!DOCTYPE html>
        <html>
        <head>
            <title>Live CV Stream</title>
            <style>
                body { background: #1a1a1a; color: #fff; font-family: sans-serif; text-align: center; }
                .container { margin-top: 20px; }
                img { border: 5px solid #333; box-shadow: 0 0 20px rgba(0,0,0,0.5); max-width: 90%; }
                .status { margin-top: 10px; color: #888; font-size: 0.9em; }
            </style>
        </head>
        <body>
            <div class="container">
                <h1>Real-time Monitor</h1>
                <img id="videoFeed" src="/snapshot" alt="Waiting for stream..." />
                <div class="status">Refreshing every 100ms</div>
            </div>
            <script>
                const img = document.getElementById('videoFeed');
                setInterval(() => {
                    img.src = '/snapshot?t=' + new Date().getTime();
                }, 100);
            </script>
        </body>
        </html>
        )";
        res.set_content(html, "text/html");
    })
    .Get("/snapshot", [&](const httplib::Request &, httplib::Response &res) {
        if (cvFrame.empty()) {
            res.status = 404;
            res.set_content("No Signal", "text/plain");
            return;
        }
        std::vector<uchar> buf;
        std::vector<int> params = {cv::IMWRITE_JPEG_QUALITY, 85};
        cv::imencode(".jpg", cvFrame, buf, params);
        res.set_header("Cache-Control", "no-cache");
        res.set_content(reinterpret_cast<const char*>(buf.data()), buf.size(), "image/jpeg");
    })
    .Get("/recordings", [&](const httplib::Request &, httplib::Response &res) {
        std::ostringstream html;
        html << "<!DOCTYPE html><html><head><meta charset='utf-8'>"
             << "<title>Recordings</title>"
             << "<style>"
             << "body { background:#1a1a1a; color:#fff; font-family:sans-serif; text-align:center; }"
             << "table { margin:20px auto; border-collapse:collapse; min-width:70%; }"
             << "th,td { border:1px solid #444; padding:8px 16px; }"
             << "th { background:#333; }"
             << "tr:hover { background:#2a2a2a; }"
             << "a { color:#4ea1ff; text-decoration:none; }"
             << "a:hover { text-decoration:underline; }"
             << "</style></head><body>"
             << "<h1>Recordings</h1>"
             << "<table><thead><tr>"
             << "<th>File</th><th>Size</th><th>Time</th><th>Playback</th>"
             << "</tr></thead><tbody>";

        try {
            struct RecItem { std::string name; uint64_t size; std::string mtime; };
            std::vector<RecItem> items;
            
            if (!std::filesystem::exists(HG::g_stConfigs.sSavePath)) {
                 html << "<tr><td colspan='4'>Save path does not exist</td></tr>";
            } else {
                for (auto &entry : std::filesystem::directory_iterator(HG::g_stConfigs.sSavePath)) {
                    if (!entry.is_regular_file()) continue;
                    if (entry.path().extension() != ".ts") continue;
                    
                    auto ftime = std::filesystem::last_write_time(entry);
                    auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                        ftime - std::filesystem::file_time_type::clock::now()
                        + std::chrono::system_clock::now());
                    
                    std::time_t t = std::chrono::system_clock::to_time_t(sctp);
                    char timebuf[64];
                    std::strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", std::localtime(&t));
                    items.push_back({entry.path().filename().string(), entry.file_size(), timebuf});
                }
            }
            
            std::sort(items.begin(), items.end(),
                      [](const RecItem &a, const RecItem &b) { return a.mtime > b.mtime; });
                      
            for (auto &item : items) {
                html << "<tr>"
                     << "<td>" << item.name << "</td>"
                     << "<td>" << (item.size / 1024.0 / 1024.0) << " MB</td>"
                     << "<td>" << item.mtime << "</td>"
                     // 指向 /playback，由它返回 HTML 页面
                     << "<td><a href='/playback?file=" << item.name << "'>▶ 回放</a></td>"
                     << "</tr>";
            }
        } catch (const std::exception &e) {
            html << "<tr><td colspan='4'>scan failed: " << e.what() << "</td></tr>";
        }
        html << "</tbody></table></body></html>";
        res.set_content(html.str(), "text/html");
    })
    .Get("/playback", [&](const httplib::Request &req, httplib::Response &res) {
        if (!req.has_param("file")) {
            res.status = 400; res.set_content("missing file", "text/plain"); return;
        }
        std::string filename = req.get_param_value("file");
        
        std::ostringstream html;
        html << R"HTML(<!DOCTYPE html>
<html lang="zh-CN">
<head>
    <meta charset="UTF-8">
    <title>视频回放 - )HTML" << filename << R"HTML("</title>
    <style>
        body { background: #121212; color: #fff; font-family: sans-serif; display: flex; flex-direction: column; align-items: center; padding: 20px; margin: 0; }
        .player-container { width: 100%; max-width: 960px; background: #000; border-radius: 8px; overflow: hidden; box-shadow: 0 4px 20px rgba(0,0,0,0.5); }
        video { width: 100%; display: block; background: #000; }
        .controls { background: #1e1e1e; padding: 15px; display: flex; align-items: center; gap: 15px; flex-wrap: wrap; }
        .speed-group { display: flex; gap: 8px; margin-left: auto; }
        .speed-btn {
            background: #333; color: #ccc; border: 1px solid #444; padding: 6px 12px;
            border-radius: 4px; cursor: pointer; font-size: 14px; transition: all 0.2s;
        }
        .speed-btn:hover { background: #444; color: #fff; }
        .speed-btn.active { background: #007bff; color: #fff; border-color: #007bff; }
        .back-link { color: #4ea1ff; text-decoration: none; margin-bottom: 20px; display: block; }
    </style>
</head>
<body>
    <a href="/recordings" class="back-link">← 返回录像列表</a>
    
    <div class="player-container">
        <video id="myVideo" controls>
            <source src="/playback_stream?file=)HTML" << filename << R"HTML(" type="video/mp4">
            您的浏览器不支持 HTML5 视频播放。
        </video>
        
        <div class="controls">
            <span>播放速度：</span>
            <div class="speed-group" id="speedGroup">
                <button class="speed-btn" data-speed="0.5">0.5x</button>
                <button class="speed-btn active" data-speed="1">1.0x</button>
                <button class="speed-btn" data-speed="1.5">1.5x</button>
                <button class="speed-btn" data-speed="2">2.0x</button>
                <button class="speed-btn" data-speed="4">4.0x</button>
                <button class="speed-btn" data-speed="8">8.0x</button>
            </div>
        </div>
    </div>

    <script>
        const video = document.getElementById('myVideo');
        const speedGroup = document.getElementById('speedGroup');
        const speedBtns = speedGroup.querySelectorAll('.speed-btn');

        speedBtns.forEach(btn => {
            btn.addEventListener('click', () => {
                const speed = parseFloat(btn.dataset.speed);
                // 核心：通过 JS 修改 HTML5 video 的 playbackRate 属性
                video.playbackRate = speed;
                
                // 更新 UI 状态
                speedBtns.forEach(b => b.classList.remove('active'));
                btn.classList.add('active');
            });
        });
    </script>
</body>
</html>)HTML";

        res.set_content(html.str(), "text/html");
    })
    .Get("/playback_stream", [&](const httplib::Request &req, httplib::Response &res) {
        if (!req.has_param("file")) {
            res.status = 400; res.set_content("missing file", "text/plain"); return;
        }
        std::string filename = req.get_param_value("file");
        if (filename.find("..") != std::string::npos || filename.find('/') != std::string::npos) {
            res.status = 400; res.set_content("invalid file", "text/plain"); return;
        }
        
        std::string fullPath = HG::g_stConfigs.sSavePath + "/" + filename;
        if (!std::filesystem::exists(fullPath)) {
            res.status = 404; res.set_content("not found", "text/plain"); return;
        }

        std::ostringstream tmp;
        tmp << "/tmp/playback_" << std::time(nullptr) << "_" << std::rand() << "_" << filename << ".mp4";
        std::string tmpPath = tmp.str();

        // 1x 极速转封装管道 (不重编码，速度极快)
        std::string pipeDesc =
            "filesrc name=src location=\"" + fullPath + "\" send-events=true ! "
            "queue max-size-buffers=1000 ! "
            "tsdemux ignore-pcr=true name=demux ! "
            "h264parse config-interval=1 ! "
            "video/x-h264,stream-format=avc,alignment=au ! "
            "mp4mux name=mux ! "
            "filesink location=\"" + tmpPath + "\" sync=false";

        spdlog::get("Recorder")->info("Starting 1x playback stream for: {}", filename);
        
        GstElement *pipe = gst_parse_launch(pipeDesc.c_str(), nullptr);
        if (!pipe) { res.status = 500; res.set_content("pipeline create failed", "text/plain"); return; }

        // Setup Decryption Context
        EVP_CIPHER_CTX *dec_ctx = EVP_CIPHER_CTX_new();
        unsigned char key[32], iv[16];
        memset(key, 0x42, sizeof(key)); memset(iv, 0x11, sizeof(iv));
        EVP_DecryptInit_ex(dec_ctx, EVP_aes_256_ctr(), NULL, key, iv);

        GstElement *src = gst_bin_get_by_name(GST_BIN(pipe), "src");
        if (src) {
            GstPad *srcpad = gst_element_get_static_pad(src, "src");
            if (srcpad) {
                gst_pad_add_probe(srcpad, (GstPadProbeType)(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST),
                    decrypt_probe_callback, dec_ctx, nullptr);
                gst_object_unref(srcpad);
            }
            gst_object_unref(src);
        }

        GstBus *bus = gst_element_get_bus(pipe);
        gst_element_set_state(pipe, GST_STATE_PLAYING);
        
        GstMessage *msg = gst_bus_timed_pop_filtered(bus, 120 * GST_SECOND,
            (GstMessageType)(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));

        bool ok = (msg && GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS);
        if (msg) gst_message_unref(msg);

        gst_element_set_state(pipe, GST_STATE_NULL);
        gst_object_unref(bus);
        gst_object_unref(pipe);
        EVP_CIPHER_CTX_free(dec_ctx);

        if (!ok) {
            if (std::filesystem::exists(tmpPath)) std::filesystem::remove(tmpPath);
            res.status = 500; res.set_content("transcode failed", "text/plain"); return;
        }

        std::ifstream ifs(tmpPath, std::ios::binary | std::ios::ate);
        if (!ifs) {
            std::filesystem::remove(tmpPath);
            res.status = 500; res.set_content("open tmp failed", "text/plain"); return;
        }
        
        std::streamsize size = ifs.tellg();
        ifs.seekg(0, std::ios::beg);
        
        std::vector<char> buffer(size);
        if (ifs.read(buffer.data(), size)) {
            res.set_content(buffer.data(), size, "video/mp4");
        } else {
            res.status = 500; res.set_content("read tmp failed", "text/plain");
        }
        
        ifs.close();
        try { std::filesystem::remove(tmpPath); } catch (...) {}
    });

    server.set_error_handler([](const httplib::Request &, httplib::Response &res) {
        const char *fmt = "<p>Error Status: <span style='color:red;'>%d</span></p>";
        char buf[BUFSIZ];
        snprintf(buf, sizeof(buf), fmt, res.status);
        res.set_content(buf, "text/html");
    });

    printf("Server Listening: [%lu]\n", nHTTPPort);
    server.listen("0.0.0.0", nHTTPPort);
}

int64_t subtractHours(int64_t tTimeMs, int nHours) {
    const auto nMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::hours(nHours)).count();
    return tTimeMs - static_cast<int64_t>(nMs);
}
int64_t subtractDays(int64_t tTimeMs, int nDays) {
    const auto nMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::days(nDays)).count();
    return tTimeMs - static_cast<int64_t>(nMs);
}

bool parseDigits(const std::string& sText, std::size_t nPos, std::size_t nDigits, int& nOut) {
    if (nPos + nDigits > sText.size()) {
        return false;
    }
    const char* pFirst = sText.data() + nPos;
    const char* pLast = pFirst + nDigits;
    const auto result = std::from_chars(pFirst, pLast, nOut);
    return result.ec == std::errc{} && result.ptr == pLast;
}

bool parseFolderName(const std::string& sFileName, std::tm &tDateTime, int& nMilliSec) {
    if (sFileName.empty()) return false;
    int nYear, nMon, nDay;
    if (!parseDigits(sFileName, 0, 4, nYear) || !parseDigits(sFileName, 4, 2, nMon) ||
        !parseDigits(sFileName, 6, 2, nDay)) {
        return false;
    }
    int nHour, nMin, nSecond;
    if (!parseDigits(sFileName, 9, 2, nHour) || !parseDigits(sFileName, 11, 2, nMin) ||
        !parseDigits(sFileName, 13, 2, nSecond) || !parseDigits(sFileName, 16, 3, nMilliSec)) {
        return false;
    }
    tDateTime.tm_year = nYear - 1900;
    tDateTime.tm_mon = nMon - 1;
    tDateTime.tm_mday = nDay;
    tDateTime.tm_hour = nHour;
    tDateTime.tm_min = nMin;
    tDateTime.tm_sec = nSecond;
    return true;
}

// compulate absolute time 
bool makeLocalMillis(std::tm tmValue, int nMilli, int64_t& tMsOut) {
    tmValue.tm_isdst = -1;
    const std::time_t tSec = std::mktime(&tmValue);
    if (tSec == static_cast<std::time_t>(-1)) {
        return false;
    }
    tMsOut = static_cast<int64_t>(tSec) * 1000 + nMilli;
    return true;
}

void RecorderManager::serviceCheckDel() {
    std::unique_lock lock(m_mutexExit);
    do {
        auto now = std::chrono::system_clock::now();
        std::time_t t = std::chrono::system_clock::to_time_t(now);
        spdlog::get("Recorder")->info("checkFileOutOfDate in {}", std::ctime(&t));
        try {
            if (!std::filesystem::exists(HG::g_stConfigs.sSavePath)) {
                spdlog::get("Recorder")->error("Date root folder {} not exist!", HG::g_stConfigs.sSavePath);
                return;
            }
            if (!std::filesystem::is_directory(HG::g_stConfigs.sSavePath)) return;

            int64_t nMsNow = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
            int64_t nMsDel = subtractHours(nMsNow, HG::g_stConfigs.nKeepDay);

            //　no recursive, check first stage date folder
            std::vector<std::filesystem::path> vFileOld; 
            std::filesystem::path sRootPath = std::filesystem::absolute(HG::g_stConfigs.sSavePath);
            for (const auto& entry : std::filesystem::directory_iterator(sRootPath)) {
                if (!entry.is_directory()) continue;
                
                std::tm tDateTime;
                int nMilliSec = 0;
                bool bTmp = false;
                if ( !parseFolderName(entry.path().filename().string(), tDateTime, nMilliSec) ) {
                    continue;
                }

                int64_t nMsFile;
                if ( !makeLocalMillis(tDateTime, nMilliSec, nMsFile) ) continue;
                // time revert ?
                if (nMsNow < nMsFile) {
                    spdlog::get("Recorder")->critical("Time revert ? current time stamp {} < file time stamp {}.", nMsNow, nMsFile);
                    continue;
                }
                // int nHourDuration = static_cast<int>(std::floor((nMsNow - nMsFile) / m_nMilliSecPerHour));
                if (nMsFile > nMsDel) continue;
                vFileOld.emplace_back( entry.path() );
            }

            for (const auto& path : vFileOld) {
                std::filesystem::remove_all(path);
            }
        } catch (std::exception& e) {
            spdlog::get("Recorder")->critical("!!! Exception when check file out of date. {} !!!", e.what());
        }
        spdlog::get("Recorder")->info("checkFileOutOfDate done.");

        m_cvExit.wait_for(lock, std::chrono::hours(24), [&](){
            return m_bExit;
        });
    } while (!m_bExit);
}

void RecorderManager::threadLoop(std::future<void> exitListener) {
    if (HG::g_stConfigs.sInput.empty()) return;

    if (!std::filesystem::exists(HG::g_stConfigs.sSavePath)) {
        printf("Save Path not exist, create [%s]\n", HG::g_stConfigs.sSavePath.c_str());
        std::filesystem::create_directories(HG::g_stConfigs.sSavePath);
    }
    printf("Save Recorders in [%s]\n", HG::g_stConfigs.sSavePath.c_str());

    m_thHTTPService = std::thread([&]() { serviceListen(); });
    m_thFileCheckService = std::thread([&]() { serviceCheckDel(); });

    std::shared_ptr<HG::FrameSourceGStream> pFrameSource = std::make_shared<HG::FrameSourceGStream>();
    pFrameSource->setTeeAddr(HG::g_stConfigs.sInput);
    pFrameSource->run();

    do {
        if (!pFrameSource->getFrame(cvFrame)) continue;
        printf("Got frame at %s\r", getTimesYMDhms().c_str());
    } while (exitListener.wait_for(std::chrono::milliseconds(m_nFrameInterval))
             == std::future_status::timeout);

    {
        std::unique_lock lock(m_mutexExit);
        m_bExit = true;
    }
    m_cvExit.notify_all();

    server.stop();
    m_thHTTPService.join();
    m_thFileCheckService.join();
}


