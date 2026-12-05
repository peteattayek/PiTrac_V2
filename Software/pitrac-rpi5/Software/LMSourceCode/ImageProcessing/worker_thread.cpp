/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 PiTrac contributors
 *
 * Clean-room C++17 implementation of GsThread and TimedCallbackThread.
 */

#include "worker_thread.h"

#include <algorithm>
#include <chrono>

#include "gs_globals.h"
#include "logging_tools.h"

namespace golf_sim {

GsThread::GsThread(const std::string& thread_name)
    : m_thread_(nullptr), thread_name_(thread_name) {}

GsThread::~GsThread() {
    ExitThread();
}

bool GsThread::CreateThread() {
    if (!m_thread_) {
        m_thread_ = std::make_unique<std::thread>(&GsThread::Process, this);
    }
    return m_thread_ != nullptr;
}

std::thread::id GsThread::GetThreadId() const {
    if (!m_thread_) {
        GS_LOG_MSG(error, "GsThread::GetThreadId called with null thread");
        return std::thread::id{};
    }
    return m_thread_->get_id();
}

std::thread::id GsThread::GetCurrentThreadId() {
    return std::this_thread::get_id();
}

void GsThread::ExitThread() {
    if (!m_thread_) {
        return;
    }
    GS_LOG_TRACE_MSG(trace, "GsThread::ExitThread joining worker thread.");
    if (m_thread_->joinable()) {
        m_thread_->join();
    }
    m_thread_.reset();
    GS_LOG_TRACE_MSG(trace, "GsThread::ExitThread completed.");
}

void GsThread::Process() {}

TimedCallbackThread::TimedCallbackThread(const std::string& thread_name,
                                         long wait_time_ms,
                                         void (*callback_function)(),
                                         bool repeat_timer)
    : GsThread(thread_name),
      wait_time_ms_(std::max(0L, wait_time_ms)),
      callback_function_(callback_function),
      repeat_timer_(repeat_timer) {}

TimedCallbackThread::~TimedCallbackThread() {
    ExitThread();
}

bool TimedCallbackThread::CreateThread() {
    if (!m_thread_) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        stop_requested_ = false;
    }
    return GsThread::CreateThread();
}

void TimedCallbackThread::ExitThread() {
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        stop_requested_ = true;
    }
    wake_cv_.notify_all();
    GsThread::ExitThread();
}

void TimedCallbackThread::Process() {
    GS_LOG_TRACE_MSG(trace, "TimedCallbackThread::Process() started.");

    constexpr auto kPollSlice = std::chrono::milliseconds(250);

    for (;;) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_time_ms_);

        bool cancelled = false;
        {
            std::unique_lock<std::mutex> lock(state_mutex_);
            while (!stop_requested_ && GolfSimGlobals::golf_sim_running_) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    break;
                }
                const auto step = std::min(
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now),
                    kPollSlice);
                wake_cv_.wait_for(lock, step > std::chrono::milliseconds(0) ? step : std::chrono::milliseconds(1),
                                  [this]() { return stop_requested_ || !GolfSimGlobals::golf_sim_running_; });
            }
            cancelled = stop_requested_ || !GolfSimGlobals::golf_sim_running_;
        }

        if (cancelled) {
            break;
        }

        if (callback_function_ != nullptr) {
            callback_function_();
        }

        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!repeat_timer_ || stop_requested_ || !GolfSimGlobals::golf_sim_running_) {
            break;
        }
    }

    GS_LOG_TRACE_MSG(trace, "TimedCallbackThread::Process() exiting.");
}

}  // namespace golf_sim
