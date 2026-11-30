#pragma once

#include <thread>
#include <opencv2/opencv.hpp>

#include "httplib.h"

#include "stopthread.h"


class RecorderManager : public StopThread {
public:
    static RecorderManager& getInstance() {
        static RecorderManager m_pInstance;
        return m_pInstance;
    }

    RecorderManager();
    virtual ~RecorderManager();

private:
    virtual void threadLoop(std::future<void> exitListener);

    void serviceListen();
    void serviceCheckDel();

private:
    size_t m_nFrameInterval = 200;
    std::thread m_thHTTPService, m_thFileCheckService;
    httplib::Server server;
    size_t nHTTPPort = 8080;

    cv::Mat cvFrame;

    bool m_bExit = false;
    std::mutex m_mutexExit;
    std::condition_variable m_cvExit;
};
