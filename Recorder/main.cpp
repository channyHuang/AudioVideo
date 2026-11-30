#include <iostream>

#include <spdlog/spdlog.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include "spdlog/async.h"

#include "ini.h"
#include "CommonStructs.h"
#include "RecorderManager.h"

int callback_setting(void* pUser, const char* section, const char* name, const char* value) {
    HG::StConfig* pConfigs = (HG::StConfig*)pUser;

    #define MATCH(s, n) strcmp(section, s) == 0 && strcmp(name, n) == 0

    if (MATCH("FileSystem", "sSavePath")) {
        pConfigs->sSavePath = std::string(value);
    } else if (MATCH("FileSystem", "nKeepDay")) {
        pConfigs->nKeepDay = atoi(value);
    } else if (MATCH("Network", "sInput")) {
        pConfigs->sInput = std::string(value);
    } else if (MATCH("Network", "nHTTPPort")) {
        pConfigs->nHTTPPort = atoi(value);
    } else {
        return 0;
    }

    return 0;
}

int parseSettings(const std::string& sSettingFile) {
    int res = ini_parse(sSettingFile.c_str(), callback_setting, &HG::g_stConfigs);
    return res;
}

int main() {
    printf("Start Recorder\n");
    parseSettings("./config_recorder.ini");
    
    try {
        // spdlog, 1024*1024*10 = 10485760
        spdlog::init_thread_pool(8192, 1);
        auto HGLog = spdlog::rotating_logger_mt<spdlog::async_factory>("Recorder", "./recorder.log", 10485760, 3);
        HGLog->set_level((spdlog::level::level_enum)(HG::g_stConfigs.nDebugLevel));
        spdlog::flush_every(std::chrono::seconds(1));
    } catch (const spdlog::spdlog_ex& e) {
        fprintf(stderr, "spdlog error: %s\n", e.what());
    }

    RecorderManager::getInstance().join();
    
    printf("End Recorder\n");

    return 0;
}
