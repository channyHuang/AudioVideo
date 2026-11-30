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
                     << "<td><a href='/playback?file=" << item.name << "'>▶ 回放</a></td>"
                     << "</tr>";
            }
        } catch (const std::exception &e) {
            html << "<tr><td colspan='4'>scan failed: " << e.what() << "</td></tr>";
        }
        html << "</tbody></table>"
             << "<p><a href='/debug'>← 返回实时监控</a></p>"
             << "</body></html>";
        res.set_content(html.str(), "text/html");
    })
    .Get("/playback", [&](const httplib::Request &req, httplib::Response &res) {
        if (!req.has_param("file")) {
            res.status = 400; res.set_content("missing file", "text/plain");
            return;
        }
        std::string filename = req.get_param_value("file");
        if (filename.find("..") != std::string::npos || filename.find('/') != std::string::npos) {
            res.status = 400; res.set_content("invalid file", "text/plain"); return;
        }
        
        std::string fullPath = HG::g_stConfigs.sSavePath + "/" + filename;
        if (!std::filesystem::exists(fullPath)) {
            res.status = 404; res.set_content("not found", "text/plain"); return;
        }
        
        uintmax_t fileSize = std::filesystem::file_size(fullPath);
        if (fileSize < 1024) { 
            res.status = 400; res.set_content("file too small", "text/plain"); return;
        }

        std::ostringstream tmp;
        tmp << "/tmp/playback_" << std::time(nullptr) << "_"
            << std::rand() << "_" << filename << ".mp4";
        std::string tmpPath = tmp.str();

        std::string pipeDesc =
            "filesrc name=src location=\"" + fullPath + "\" send-events=true ! "
            "queue max-size-buffers=1000 ! " // Buffer some data to help demuxer parse headers
            "tsdemux ignore-pcr=true name=demux ! "
            "h264parse config-interval=1 ! "
            "video/x-h264,stream-format=avc,alignment=au ! "
            "mp4mux name=mux ! "
            "filesink location=\"" + tmpPath + "\" sync=false";

        spdlog::get("Recorder")->info("Starting playback pipeline for: {}", filename);
        
        GstElement *pipe = gst_parse_launch(pipeDesc.c_str(), nullptr);
        if (!pipe) {
            spdlog::get("Recorder")->error("Failed to create playback pipeline");
            res.status = 500; res.set_content("pipeline create failed", "text/plain"); return;
        }

        // Setup Decryption Context
        EVP_CIPHER_CTX *dec_ctx = EVP_CIPHER_CTX_new();
        unsigned char key[32], iv[16];
        memset(key, 0x42, sizeof(key));
        memset(iv,  0x11, sizeof(iv));
        EVP_DecryptInit_ex(dec_ctx, EVP_aes_256_ctr(), NULL, key, iv);

        // Attach Probe to filesrc src pad
        GstElement *src = gst_bin_get_by_name(GST_BIN(pipe), "src");
        if (src) {
            GstPad *srcpad = gst_element_get_static_pad(src, "src");
            if (srcpad) {
                gst_pad_add_probe(srcpad,
                    (GstPadProbeType)(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST),
                    decrypt_probe_callback, dec_ctx, nullptr);
                gst_object_unref(srcpad);
            }
            gst_object_unref(src);
        } else {
            spdlog::get("Recorder")->error("Could not find 'src' element in pipeline");
            EVP_CIPHER_CTX_free(dec_ctx);
            gst_object_unref(pipe);
            res.status = 500; res.set_content("internal error", "text/plain");
            return;
        }

        // Run Pipeline
        GstBus *bus = gst_element_get_bus(pipe);
        gst_element_set_state(pipe, GST_STATE_PLAYING);
        
        // Increase timeout to 120s
        GstClockTime timeout = 120 * GST_SECOND; 
        GstMessage *msg = gst_bus_timed_pop_filtered(bus, timeout,
            (GstMessageType)(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));

        bool ok = false;
        std::string errorMsg = "";
        
        if (msg) {
            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS) {
                ok = true;
                spdlog::get("Recorder")->info("Playback transcoding completed successfully");
            } else {
                GError *err = nullptr; gchar *dbg = nullptr;
                gst_message_parse_error(msg, &err, &dbg);
                errorMsg = err ? err->message : "Unknown";
                spdlog::get("Recorder")->error("Playback transcode error: {} | Debug: {}",
                    errorMsg, dbg ? dbg : "None");
                if (err) g_error_free(err);
                g_free(dbg);
            }
            gst_message_unref(msg);
        } else {
            errorMsg = "Timeout";
            spdlog::get("Recorder")->error("Playback transcode timeout ({}s)", timeout / GST_SECOND);
        }

        // Cleanup GStreamer
        gst_element_set_state(pipe, GST_STATE_NULL);
        gst_object_unref(bus);
        gst_object_unref(pipe);
        EVP_CIPHER_CTX_free(dec_ctx);

        if (!ok) {
            if (std::filesystem::exists(tmpPath)) {
                std::filesystem::remove(tmpPath);
            }
            res.status = 500; 
            res.set_content("transcode failed: " + errorMsg, "text/plain");
            return;
        }

        if (!std::filesystem::exists(tmpPath) || std::filesystem::file_size(tmpPath) == 0) {
             spdlog::get("Recorder")->error("Temp file missing or empty: {}", tmpPath);
             if (std::filesystem::exists(tmpPath)) std::filesystem::remove(tmpPath);
             res.status = 500; res.set_content("output file invalid", "text/plain");
             return;
        }

        // Read and Serve
        std::ifstream ifs(tmpPath, std::ios::binary | std::ios::ate);
        if (!ifs) {
            std::filesystem::remove(tmpPath);
            res.status = 500; res.set_content("open tmp failed", "text/plain");
            return;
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
        
        try {
            std::filesystem::remove(tmpPath);
        } catch (...) {}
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

void RecorderManager::threadLoop(std::future<void> exitListener) {
    if (HG::g_stConfigs.sInput.empty()) return;

    if (!std::filesystem::exists(HG::g_stConfigs.sSavePath)) {
        printf("Save Path not exist, create [%s]\n", HG::g_stConfigs.sSavePath.c_str());
        std::filesystem::create_directories(HG::g_stConfigs.sSavePath);
    }
    printf("Save Recorders in [%s]\n", HG::g_stConfigs.sSavePath.c_str());

    m_thHTTPService = std::thread([&]() { serviceListen(); });

    std::shared_ptr<HG::FrameSourceGStream> pFrameSource = std::make_shared<HG::FrameSourceGStream>();
    pFrameSource->setTeeAddr(HG::g_stConfigs.sInput);
    pFrameSource->run();

    do {
        if (!pFrameSource->getFrame(cvFrame)) continue;
        printf("Got frame at %s\r", getTimesYMDhms().c_str());
    } while (exitListener.wait_for(std::chrono::milliseconds(m_nFrameInterval))
             == std::future_status::timeout);

    server.stop();
    m_thHTTPService.join();
}
