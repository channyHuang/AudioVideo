#include "FrameSourceGStream.h"

// spdlog
#include "spdlog/spdlog.h"
#include <spdlog/fmt/bin_to_hex.h>

#include <filesystem>
#include <fstream>
#include <vector>
#include <mutex>
#include <iomanip>
#include <sstream>
#include <chrono>
#include <atomic>

#include "CommonStructs.h"

namespace HG {

// ---------------------------------------------------------------------------
// 录制文件状态
// ---------------------------------------------------------------------------
namespace {
struct RecorderFileState {
    std::ofstream file;
    std::chrono::steady_clock::time_point startTime;
    std::chrono::seconds fileDuration{600};
    std::mutex mutex;
};
RecorderFileState g_recFileState;

// 时间戳重置状态
struct TimestampState {
    GstClockTime next_pts = 0;
    GstClockTime frame_duration = GST_SECOND / 25;   // 25fps
    std::atomic<int> log_count{0};
};
}  // namespace

// ---------------------------------------------------------------------------
// 时间戳修复：强制 PTS/DTS 从 0 开始单调递增，DTS = PTS
// ---------------------------------------------------------------------------
static void timestamp_fix_one(TimestampState *st, GstBuffer *buf) {
    if (!buf) return;
    GstClockTime orig_pts = GST_BUFFER_PTS(buf);
    GstClockTime orig_dts = GST_BUFFER_DTS(buf);

    GstClockTime pts = st->next_pts;
    st->next_pts += st->frame_duration;

    GST_BUFFER_PTS(buf) = pts;
    GST_BUFFER_DTS(buf) = pts;
    GST_BUFFER_DURATION(buf) = st->frame_duration;

    int idx = st->log_count.fetch_add(1);
    if (idx < 3) {
        printf("timestamp_fix: orig PTS=%" GST_TIME_FORMAT " DTS=%" GST_TIME_FORMAT
               " -> new PTS=%" GST_TIME_FORMAT "\n",
               GST_TIME_ARGS(orig_pts), GST_TIME_ARGS(orig_dts), GST_TIME_ARGS(pts));
    }
}

static GstPadProbeReturn timestamp_fix_probe(GstPad *pad, GstPadProbeInfo *info,
                                             gpointer user_data) {
    (void)pad;
    auto *st = static_cast<TimestampState *>(user_data);
    GstPadProbeType type = GST_PAD_PROBE_INFO_TYPE(info);

    // ★ 关键：同时处理 BUFFER_LIST 和 BUFFER
    if (type & GST_PAD_PROBE_TYPE_BUFFER_LIST) {
        GstBufferList *list = GST_PAD_PROBE_INFO_BUFFER_LIST(info);
        if (list) {
            list = gst_buffer_list_make_writable(list);
            if (list) {
                guint n = gst_buffer_list_length(list);
                for (guint i = 0; i < n; ++i) {
                    GstBuffer *b = gst_buffer_list_get_writable(list, i);
                    if (b) {
                        b = gst_buffer_make_writable(b);
                        timestamp_fix_one(st, b);
                    }
                }
                GST_PAD_PROBE_INFO_DATA(info) = list;
            }
        }
    } else if (type & GST_PAD_PROBE_TYPE_BUFFER) {
        GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
        if (buf) {
            buf = gst_buffer_make_writable(buf);
            if (buf) {
                GST_PAD_PROBE_INFO_DATA(info) = buf;
                timestamp_fix_one(st, buf);
            }
        }
    }
    return GST_PAD_PROBE_OK;
}

static void ts_state_destroy(gpointer p) {
    delete static_cast<TimestampState *>(p);
}

// ---------------------------------------------------------------------------
// 录制：加密 + 按时间切文件（每文件独立 CTR）
// ---------------------------------------------------------------------------
static GstFlowReturn on_ts_sample_callback(GstAppSink *sink, gpointer user_data) {
    (void)user_data;

    GstSample *sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_OK;

    std::lock_guard<std::mutex> lock(g_recFileState.mutex);

    // 1. 切文件 + 重置 CTR（同一 sample 只执行一次）
    auto ensure_file = [&]() -> bool {
        auto now = std::chrono::steady_clock::now();
        bool needNewFile = !g_recFileState.file.is_open() ||
                           (now - g_recFileState.startTime) >= g_recFileState.fileDuration;
        if (!needNewFile) return true;

        if (g_recFileState.file.is_open()) g_recFileState.file.close();

        auto sys_now = std::chrono::system_clock::now();
        auto tt = std::chrono::system_clock::to_time_t(sys_now);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      sys_now.time_since_epoch()) % 1000;
        struct tm tm_info;
        localtime_r(&tt, &tm_info);
        char name_buf[64];
        strftime(name_buf, sizeof(name_buf), "%Y%m%d_%H%M%S", &tm_info);
        std::ostringstream path;
        path << HG::g_stConfigs.sSavePath << "/" << name_buf << "_"
             << std::setfill('0') << std::setw(3) << ms.count() << ".ts";

        g_recFileState.file.open(path.str(), std::ios::binary | std::ios::trunc);
        if (!g_recFileState.file.is_open()) {
            spdlog::get("Recorder")->error("rec: open file failed: {}", path.str());
            return false;
        }

        // ★ 每个新文件重置 CTR，与 /playback 对称
        EVP_EncryptInit_ex(g_encrypt_ctx.cipher_ctx, EVP_aes_256_ctr(), NULL,
                           g_encrypt_ctx.key, g_encrypt_ctx.iv);

        g_recFileState.startTime = now;
        spdlog::get("Recorder")->debug("New recording file: {}", path.str());
        return true;
    };

    // 2. 加密 + 写单个 buffer
    auto write_encrypted = [&](GstBuffer *b) {
        GstMapInfo map;
        if (!gst_buffer_map(b, &map, GST_MAP_READ)) {
            spdlog::get("Recorder")->error("rec: map failed size={}",
                                           (size_t)gst_buffer_get_size(b));
            return;
        }
        std::vector<unsigned char> enc(map.size + EVP_MAX_BLOCK_LENGTH);
        int outlen = 0;
        if (!EVP_EncryptUpdate(g_encrypt_ctx.cipher_ctx, enc.data(), &outlen,
                               map.data, (int)map.size)) {
            spdlog::get("Recorder")->error("rec: EVP_EncryptUpdate failed");
            gst_buffer_unmap(b, &map);
            return;
        }
        g_recFileState.file.write(reinterpret_cast<const char *>(enc.data()), outlen);
        if (!g_recFileState.file) {
            spdlog::get("Recorder")->error("rec: file write failed");
        }
        gst_buffer_unmap(b, &map);
    };

    // 3. 优先 buffer list
    GstBufferList *blist = gst_sample_get_buffer_list(sample);
    if (blist && gst_buffer_list_length(blist) > 0) {
        if (ensure_file()) {
            guint n = gst_buffer_list_length(blist);
            for (guint i = 0; i < n; ++i)
                write_encrypted(gst_buffer_list_get(blist, i));
        }
    } else {
        GstBuffer *buf = gst_sample_get_buffer(sample);
        if (buf && ensure_file()) {
            write_encrypted(buf);
        } else if (!buf) {
            spdlog::get("Recorder")->error("rec: sample has neither buffer nor buffer list");
        }
    }

    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

// ---------------------------------------------------------------------------
// 构造
// ---------------------------------------------------------------------------
FrameSourceGStream::FrameSourceGStream() {
    gst_init(nullptr, nullptr);
    sAddr =
        "rtspsrc location=rtsp://admin:@192.168.1.155 latency=200 ! "
        "rtph264depay ! h264parse ! avdec_h264 ! videoconvert ! "
        "video/x-raw,format=BGR ! "
        "appsink name=sink max-buffers=1 drop=true sync=false";
    pMainLoop = g_main_loop_new(NULL, FALSE);
}

FrameSourceGStream::FrameSourceGStream(const std::string& sInputSource, bool bIsRtsp) {
    gst_init(nullptr, nullptr);
    if (bIsRtsp) {
        sStream << "rtspsrc location=" << sInputSource
                << " latency=200 ! rtph264depay ! h264parse ! avdec_h264 ! "
                << "videoconvert ! video/x-raw,format=BGR ! "
                << "appsink name=sink max-buffers=1 drop=true sync=false";
    } else {
        sStream << "filesrc location=" << sInputSource
                << " ! qtdemux ! h264parse ! avdec_h264 ! videoconvert ! "
                << "video/x-raw,format=BGR ! "
                << "appsink name=sink max-buffers=1 drop=true sync=false";
    }
    sAddr = sStream.str();
    pMainLoop = g_main_loop_new(NULL, FALSE);
}

FrameSourceGStream::~FrameSourceGStream() {
    if (pMainLoop) {
        g_main_loop_quit(pMainLoop);
        g_main_loop_unref(pMainLoop);
        pMainLoop = nullptr;
    }
}

void FrameSourceGStream::setAddr(const std::string& sInput) {
    sAddr = sInput;
}

void FrameSourceGStream::setTeeAddr(const std::string& sInput) {
    sAddr = "rtspsrc location=" + sInput + " latency=200 ! "
        "rtph264depay ! h264parse ! avdec_h264 ! " // 先解码
        "tee name=t ! "
        // preview
        "queue max-size-buffers=2 leaky=downstream ! "
        "videoconvert ! video/x-raw,format=BGR ! "
        "appsink name=sink max-buffers=2 drop=true sync=false async=false "
        // recorder
        "t. ! queue max-size-buffers=2 leaky=no ! "
        "videoscale ! video/x-raw,width=640,height=360 ! " // 1920x1080
        "videoconvert ! video/x-raw,format=I420 ! "       // 
        "x264enc bitrate=500 speed-preset=ultrafast tune=zerolatency ! " // bitrate 500kbps
        "mpegtsmux name=mux ! "
        "appsink name=ts_sink sync=false max-buffers=16 drop=false";

    printf("sAddr = [%s]\n", sAddr.c_str());
}

void FrameSourceGStream::init_encryption_context() {
    memset(g_encrypt_ctx.key, 0x42, sizeof(g_encrypt_ctx.key));
    memset(g_encrypt_ctx.iv, 0x11, sizeof(g_encrypt_ctx.iv));
    g_encrypt_ctx.cipher_ctx = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(g_encrypt_ctx.cipher_ctx, EVP_aes_256_ctr(), NULL,
                       g_encrypt_ctx.key, g_encrypt_ctx.iv);
}

bool FrameSourceGStream::getFrame(cv::Mat& cvFrame) {
    std::unique_lock<std::mutex> locker(m_mutexFrame);
    if (m_quFrame.empty()) return false;
    cvFrame = m_quFrame.front();
    m_quFrame.pop();
    return true;
}

void FrameSourceGStream::putFrame(cv::Mat& cvFrame) {}

// ---------------------------------------------------------------------------
// 主循环
// ---------------------------------------------------------------------------
void FrameSourceGStream::threadLoop(std::future<void> exitListener) {
    if (sAddr.empty()) {
        printf("stream input empty!\n");
        return;
    }

    init_encryption_context();

    // 1. 创建管道
    GstElement *pPipeline = gst_parse_launch(sAddr.c_str(), nullptr);
    if (!pPipeline) {
        spdlog::get("Recorder")->error("Failed to create pipeline: {}", sAddr);
        EVP_CIPHER_CTX_free(g_encrypt_ctx.cipher_ctx);
        g_encrypt_ctx.cipher_ctx = nullptr;
        return;
    }

    // ★ 注意：由于录制分支现在是从解码后的 Raw Video 分叉，而不是从 H.264 Parse 分叉，
    // 原来的 timestamp_fix_probe (挂在 h264parse0:src) 可能不再适用于录制分支的时间戳修复，
    // 或者需要挂在新的位置。
    // 但 x264enc 和 mpegtsmux 通常会自己处理时间戳。
    // 如果仍然需要修复录制流的 PTS，我们需要找到录制分支中 encoder 之前的 pad。
    // 为了简化，这里暂时移除针对 h264parse0 的 probe，因为管道结构已变。
    // 如果录制出现时间戳问题，可以在 videoscale 或 x264enc 的 sink pad 上加 probe。
    
    // 如果必须保留时间戳修复逻辑，且希望作用于录制流：
    // 由于现在录制流是 Raw Video，时间戳由 avdec_h264 产生，通常是正确的。
    // 之前的 probe 是为了修复 RTSP 丢包导致的 PTS 不连续。
    // 在这里，我们假设 avdec_h264 输出的 PTS 是连续的。如果不连续，x264enc 可能会报错或卡顿。
    // 如果需要，可以在 avdec_h264 的 src pad 上加 probe，但这会影响预览分支。
    // 鉴于 tee 在 avdec_h264 之后，两个分支共享同一个时间戳源。
    
    // 3. bus 监听
    GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(pPipeline));
    gst_bus_add_watch(bus, [](GstBus *, GstMessage *msg, gpointer) -> gboolean {
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
            GError *err = nullptr;
            gchar *debug = nullptr;
            gst_message_parse_error(msg, &err, &debug);
            spdlog::get("Recorder")->error("GStreamer Error: {} | Debug: {}",
                                           err->message, debug ? debug : "none");
            g_error_free(err);
            g_free(debug);
        }
        return TRUE;
    }, nullptr);
    gst_object_unref(bus);

    // 4. 预览 appsink
    GstElement *appsink = gst_bin_get_by_name(GST_BIN(pPipeline), "sink");
    if (!appsink) {
        spdlog::get("Recorder")->error("appsink not found");
        gst_object_unref(pPipeline);
        EVP_CIPHER_CTX_free(g_encrypt_ctx.cipher_ctx);
        g_encrypt_ctx.cipher_ctx = nullptr;
        return;
    }

    // 5. 录制 appsink
    GstElement *ts_sink = gst_bin_get_by_name(GST_BIN(pPipeline), "ts_sink");
    if (!ts_sink) {
        spdlog::get("Recorder")->error("ts_sink not found");
        gst_object_unref(appsink);
        gst_object_unref(pPipeline);
        EVP_CIPHER_CTX_free(g_encrypt_ctx.cipher_ctx);
        g_encrypt_ctx.cipher_ctx = nullptr;
        return;
    }
    g_object_set(ts_sink, "emit-signals", TRUE, nullptr);
    g_signal_connect(ts_sink, "new-sample", G_CALLBACK(on_ts_sample_callback), nullptr);
    gst_object_unref(ts_sink);

    // 6. 启动
    gst_element_set_state(pPipeline, GST_STATE_PLAYING);

    std::thread glibThread([this]() {
        g_main_loop_run(pMainLoop);
    });

    // 7. 预览帧循环
    printf("Start Stream Loop\n");
    do {
        GstSample *sample = gst_app_sink_pull_sample(GST_APP_SINK(appsink));
        if (!sample) {
            printf("Sample is nullptr\n");
            continue;
        }

        if (nWidth == 0 || nHeight == 0) {
            bool bNeedUncap = false;
            GstCaps *caps = gst_sample_get_caps(sample);
            if (!caps) {
                caps = gst_app_sink_get_caps(GST_APP_SINK(appsink));
                bNeedUncap = true;
            }
            if (caps) {
                GstStructure *structure = gst_caps_get_structure(caps, 0);
                gst_structure_get_int(structure, "width", &nWidth);
                gst_structure_get_int(structure, "height", &nHeight);
                if (bNeedUncap) gst_caps_unref(caps);
                spdlog::get("Recorder")->debug("Video size: {} x {}", nWidth, nHeight);
                printf("Video size %d %d !\n", nWidth, nHeight);
            }
        }

        if (nWidth > 0 && nHeight > 0) {
            GstBuffer *buffer = gst_sample_get_buffer(sample);
            GstMapInfo map;
            if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) {
                gst_sample_unref(sample);
                continue;
            }
            cv::Mat frame(cv::Size(nWidth, nHeight), CV_8UC3, map.data, cv::Mat::AUTO_STEP);
            {
                std::unique_lock<std::mutex> locker(m_mutexFrame);
                while (m_quFrame.size() > m_nMaxQuLen) m_quFrame.pop();
                m_quFrame.push(frame.clone());
            }
            gst_buffer_unmap(buffer, &map);
        }
        gst_sample_unref(sample);

    } while (exitListener.wait_for(std::chrono::milliseconds(m_nFrameInterval))
             == std::future_status::timeout);

    // 8. 清理
    gst_element_set_state(pPipeline, GST_STATE_NULL);

    if (pMainLoop) g_main_loop_quit(pMainLoop);
    if (glibThread.joinable()) glibThread.join();

    {
        std::lock_guard<std::mutex> lock(g_recFileState.mutex);
        if (g_recFileState.file.is_open()) g_recFileState.file.close();
    }

    gst_object_unref(appsink);
    gst_object_unref(pPipeline);

    EVP_CIPHER_CTX_free(g_encrypt_ctx.cipher_ctx);
    g_encrypt_ctx.cipher_ctx = nullptr;
}

}  // namespace HG 