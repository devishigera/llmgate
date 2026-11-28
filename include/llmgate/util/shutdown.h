#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace llmgate {

// "SIGTERM", "SIGINT", ... or "signal_<number>" for anything else.
std::string signal_name(int signal_number);

// Waits for shutdown signals on its own thread.
//
// Why not a classic signal handler? Almost nothing is safe to do inside one
// (no locks, no logging, no allocation). Instead the guard BLOCKS the signals
// and a normal thread waits for them with sigwait(). When one arrives the
// callback runs as ordinary code, so it may log, take locks and stop servers.
//
// Rules:
//  * Create the guard BEFORE starting any other thread, because new threads
//    copy the blocked-signal mask of the thread that creates them.
//  * The signals stay blocked in the creating thread afterwards on purpose,
//    so a late signal can never kill the process by its default action.
//  * on_first runs for the first signal (start shutting down).
//    on_repeat (optional) runs for every later signal ("I said stop!").
class ShutdownGuard {
public:
    using Callback = std::function<void(int signal_number)>;

    ShutdownGuard(std::vector<int> signals, Callback on_first, Callback on_repeat = nullptr);
    ~ShutdownGuard();
    ShutdownGuard(const ShutdownGuard&) = delete;
    ShutdownGuard& operator=(const ShutdownGuard&) = delete;

    bool triggered() const { return triggered_.load(); }
    int signal_received() const { return first_signal_.load(); }

private:
    void run();

    std::vector<int> signals_;
    Callback on_first_;
    Callback on_repeat_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> triggered_{false};
    std::atomic<int> first_signal_{0};
    std::thread thread_;
};

// A stopwatch for the drain phase. start() begins counting; if cancel() (or the
// destructor) does not arrive within `limit`, on_expire runs once. In the real
// program on_expire logs the problem and exits, so a stuck request cannot keep
// the process alive forever.
class ShutdownDeadline {
public:
    ShutdownDeadline(std::chrono::milliseconds limit, std::function<void()> on_expire);
    ~ShutdownDeadline();
    ShutdownDeadline(const ShutdownDeadline&) = delete;
    ShutdownDeadline& operator=(const ShutdownDeadline&) = delete;

    void start();   // safe to call from any thread, more than once
    void cancel();  // safe to call from any thread, more than once
    bool expired() const { return expired_.load(); }

private:
    void run();

    std::chrono::milliseconds limit_;
    std::function<void()> on_expire_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool started_ = false;
    bool cancelled_ = false;
    std::atomic<bool> expired_{false};
    std::thread thread_;
};

}  // namespace llmgate
