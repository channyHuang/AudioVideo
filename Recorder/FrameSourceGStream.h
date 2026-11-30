#pragma once

#include <chrono>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <queue>
#include <sstream>
#include <thread>
#include <unordered_set>
#include <atomic>

// gstreamer
#include <gst/gst.h>
#include <gst/app/gstappsink.h>

#include <opencv2/opencv.hpp>

#include <openssl/evp.h>

#include "stopthread.h"

namespace HG {

struct EncryptContext {
    EVP_CIPHER_CTX *cipher_ctx;
    unsigned char iv[16];
    unsigned char key[32]; 
};
struct DecryptContext {
    EVP_CIPHER_CTX *cipher_ctx;
    unsigned char iv[16];
    unsigned char key[32]; 
};
inline EncryptContext g_encrypt_ctx;
inline DecryptContext g_decrypt_ctx;
inline std::atomic<bool> g_reset_cipher{false};

class FrameSourceGStream : public StopThread {
public:
    FrameSourceGStream();
    FrameSourceGStream(const std::string& sInputSource, bool bIsRtsp = true);
    virtual ~FrameSourceGStream();

    virtual bool getFrame(cv::Mat& cvFrame);
    void putFrame(cv::Mat& cvFrame);

    void setFrameInterval(size_t nFrameInterval = 20) { m_nFrameInterval = nFrameInterval; }

    void setAddr(const std::string& sInput);
    void setTeeAddr(const std::string& sInput = "rtsp://admin:@192.168.1.155");
private:
    virtual void threadLoop(std::future<void> exitListener);

    void init_encryption_context();


private:
    std::string sAddr;
    std::ostringstream sStream;
    int nWidth = 0, nHeight = 0;

    // stream
    const size_t m_nMaxQuLen = 2;
    size_t m_nFrameInterval = 200;
    std::mutex m_mutexFrame;
    std::queue<cv::Mat> m_quFrame;

    std::string sPath = "./";

    GMainLoop* pMainLoop = nullptr;
};

} // end of namespace
