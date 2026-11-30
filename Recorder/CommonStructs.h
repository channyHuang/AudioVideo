#pragma once

#include <string>

namespace HG {

struct StConfig {
    // filesystem
    std::string sSavePath = "./recorder";
    size_t nKeepDay = 3;
    size_t nDebugLevel = 0;
    size_t nHTTPPort = 8080;
    // std::string sInput = "rtsp://admin:@192.168.1.155/channel=1&stream=1";
    std::string sInput = "rtsp://admin:@192.168.1.155";
};
inline StConfig g_stConfigs;

}
