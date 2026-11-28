#include "llmgate/util/shutdown.h"

#include <pthread.h>
#include <signal.h>

#include <utility>

namespace llmgate {

std::string signal_name(int signal_number) {
    switch (signal_number) {
        case SIGINT: return "SIGINT";
        case SIGTERM: return "SIGTERM";
        case SIGHUP: return "SIGHUP";
        case SIGUSR1: return "SIGUSR1";
        case SIGUSR2: return "SIGUSR2";
        default: return "signal_" + std::to_string(signal_number);
    }
}

ShutdownGuard::ShutdownGuard(std::vector<int> signals, Callback on_first, Callback on_repeat)
    : signals_(std::move(signals)), on_first_(std::move(on_first)), on_repeat_(std::move(on_repeat)) {
    sigset_t set;
    sigemptyset(&set);
    for (int s : signals_) sigaddset(&set, s);
    // Block in this thread (the waiter thread below inherits the block).
    pthread_sigmask(SIG_BLOCK, &set, nullptr);
    thread_ = std::thread([this] { run(); });
}

ShutdownGuard::~ShutdownGuard() {
    stopping_ = true;
    if (!signals_.empty()) {
        // Wake the waiter: a signal aimed at that exact thread is consumed by its sigwait.
        pthread_kill(thread_.native_handle(), signals_.front());
    }
    if (thread_.joinable()) thread_.join();
}

void ShutdownGuard::run() {
    sigset_t set;
    sigemptyset(&set);
    for (int s : signals_) sigaddset(&set, s);

    int count = 0;
    while (true) {
        int received = 0;
        if (sigwait(&set, &received) != 0) continue;
        if (stopping_) return;
        if (count++ == 0) {
            first_signal_ = received;
            triggered_ = true;
            if (on_first_) on_first_(received);
        } else if (on_repeat_) {
            on_repeat_(received);
        }
    }
}

ShutdownDeadline::ShutdownDeadline(std::chrono::milliseconds limit, std::function<void()> on_expire)
    : limit_(limit), on_expire_(std::move(on_expire)) {}

ShutdownDeadline::~ShutdownDeadline() { cancel(); }

void ShutdownDeadline::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_ || cancelled_) return;
    started_ = true;
    thread_ = std::thread([this] { run(); });
}

void ShutdownDeadline::cancel() {
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled_ = true;
        to_join = std::move(thread_);
    }
    cv_.notify_all();
    if (to_join.joinable()) to_join.join();
}

void ShutdownDeadline::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    const bool cancelled = cv_.wait_for(lock, limit_, [this] { return cancelled_; });
    if (cancelled) return;
    expired_ = true;
    lock.unlock();
    if (on_expire_) on_expire_();
}

}  // namespace llmgate
