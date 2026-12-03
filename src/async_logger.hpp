#pragma once
#include <string>
#include <thread>
#include <fstream>
#include <iostream>
#include <atomic>
#include "spsc_queue.hpp"

// Background file writer. Producer (one thread) calls log(); a dedicated thread
// drains the queue and writes/flushes the file.
//
// Behaviour you should know about (and not over-claim):
//  * log() copies the string into a std::string slot -> it allocates for long lines.
//  * If the 4096-slot queue is full, log() SPINS (yield) until space frees up.
//    It therefore applies back-pressure; it does not "never block".
//  * The consumer busy-polls with yield(), so it burns a core while running.
//  * Exactly ONE thread may call log(), and writeHeader() must be called before
//    the first log().
//
// FIXES: destructor now joins (a joinable std::thread destructor used to call
// std::terminate if stop() was forgotten); stop() is idempotent; a failed
// fopen (e.g. missing data/ directory) is reported instead of silently losing data.
class AsyncLogger {
public:
    explicit AsyncLogger(const std::string& filename)
        : out_(filename), stop_(false) {
        if (!out_.is_open())
            std::cerr << "[AsyncLogger] cannot open '" << filename
                      << "' - log lines will be discarded (does the directory exist?)\n";
        thread_ = std::thread([this] { loggerLoop(); });
    }
    ~AsyncLogger() { stop(); }

    AsyncLogger(const AsyncLogger&)            = delete;
    AsyncLogger& operator=(const AsyncLogger&) = delete;

    bool ok() const { return out_.is_open(); }

    void log(const std::string& line) {
        if (stop_.load(std::memory_order_acquire)) return;   // consumer gone: avoid spinning forever
        while (!queue_.push(line)) std::this_thread::yield();
    }

    void writeHeader(const std::string& header) {
        out_ << header;
        out_.flush();
    }

    // Drains remaining items, then joins. Safe to call more than once.
    void stop() {
        stop_.store(true, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
    }

private:
    void loggerLoop() {
        while (true) {
            bool wrote = false;
            while (auto item = queue_.pop()) {
                out_ << *item;
                wrote = true;
            }
            if (wrote) out_.flush();

            if (stop_.load(std::memory_order_acquire) && queue_.empty()) break;
            std::this_thread::yield();
        }
        out_.flush();
    }

    SPSCQueue<std::string, 4096> queue_;
    std::ofstream     out_;
    std::atomic<bool> stop_;
    std::thread       thread_;
};