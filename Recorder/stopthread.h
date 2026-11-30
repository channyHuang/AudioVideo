#pragma once
#include <chrono>
#include <mutex>
#include <future>
#include <thread>

class StopThread {
public:
    StopThread() {}
    ~StopThread() {}

    virtual void run() {
        mThread = std::thread([this]() {
            this->threadLoop(this->mExitSignal.get_future());
        });
        // mThread.detach();
    }

    virtual void join() {
        mThread = std::thread([this]() {
            this->threadLoop(this->mExitSignal.get_future());
        });
        mThread.join();
    }

    virtual void stop() {
        try {
            mExitSignal.set_value();
            if (mThread.joinable()) mThread.join();
        } catch (const std::future_error& e) {}
    }

private:
    std::thread mThread;
    std::promise<void> mExitSignal;

    virtual void threadLoop(std::future<void> exitListener) {
        do {
            // do something here
        } while (exitListener.wait_for(std::chrono::seconds(60)) == std::future_status::timeout);
    }
};
