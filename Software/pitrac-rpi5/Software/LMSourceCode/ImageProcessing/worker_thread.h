/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * Clean-room C++17 thread and timed-callback utilities for pitrac_lm,
 * preserving the GsThread and TimedCallbackThread interfaces used by gs_fsm.cpp.
 */

#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace golf_sim {

class GsThread {
public:
    explicit GsThread(const std::string& thread_name);
    virtual ~GsThread();

    GsThread(const GsThread&) = delete;
    GsThread& operator=(const GsThread&) = delete;

    virtual bool CreateThread();
    virtual void ExitThread();

    std::thread::id GetThreadId() const;
    static std::thread::id GetCurrentThreadId();

    virtual void Process();

protected:
    std::unique_ptr<std::thread> m_thread_;
    std::string thread_name_;
};

class TimedCallbackThread : public GsThread {
public:
    TimedCallbackThread(const std::string& thread_name,
                        long wait_time_ms,
                        void (*callback_function)(),
                        bool repeat_timer = false);
    ~TimedCallbackThread() override;

    bool CreateThread() override;
    void ExitThread() override;
    void Process() override;

private:
    long wait_time_ms_ = 0;
    void (*callback_function_)() = nullptr;
    bool repeat_timer_ = false;

    std::mutex state_mutex_;
    std::condition_variable wake_cv_;
    bool stop_requested_ = false;
};

}  // namespace golf_sim
