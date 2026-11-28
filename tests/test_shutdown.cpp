#include <gtest/gtest.h>
#include <httplib.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <thread>

#include "llmgate/server/httplib_adapter.h"
#include "llmgate/util/shutdown.h"

using namespace llmgate;
using namespace std::chrono_literals;

namespace {

// Polls `done` for up to `limit`; true if it became true in time.
bool wait_until(const std::function<bool()>& done, std::chrono::milliseconds limit = 3000ms) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < end) {
        if (done()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return done();
}

// Sends a signal to this process. The guard has it blocked, so only the
// guard's waiter thread can receive it.
void send_signal(int s) { kill(getpid(), s); }

}  // namespace

// ======================= signal names =======================

TEST(SignalName, KnownAndUnknown) {
    EXPECT_EQ(signal_name(SIGTERM), "SIGTERM");
    EXPECT_EQ(signal_name(SIGINT), "SIGINT");
    EXPECT_EQ(signal_name(SIGUSR1), "SIGUSR1");
    EXPECT_EQ(signal_name(60), "signal_60");
}

// ======================= ShutdownGuard =======================

TEST(ShutdownGuard, CallbackRunsWhenSignalArrives) {
    std::atomic<int> got{0};
    ShutdownGuard guard({SIGUSR1}, [&](int s) { got = s; });
    EXPECT_FALSE(guard.triggered());
    send_signal(SIGUSR1);
    ASSERT_TRUE(wait_until([&] { return got.load() != 0; }));
    EXPECT_EQ(got.load(), SIGUSR1);
    EXPECT_TRUE(guard.triggered());
    EXPECT_EQ(guard.signal_received(), SIGUSR1);
}

TEST(ShutdownGuard, NothingHappensWithoutASignal) {
    std::atomic<int> calls{0};
    {
        ShutdownGuard guard({SIGUSR1}, [&](int) { ++calls; });
        std::this_thread::sleep_for(50ms);
        EXPECT_FALSE(guard.triggered());
        EXPECT_EQ(guard.signal_received(), 0);
    }  // destroying must not hang and must not call the callback
    EXPECT_EQ(calls.load(), 0);
}

TEST(ShutdownGuard, FirstCallbackRunsOnceAndLaterSignalsGoToOnRepeat) {
    std::atomic<int> first{0}, repeat{0};
    ShutdownGuard guard({SIGUSR1, SIGUSR2}, [&](int) { ++first; }, [&](int) { ++repeat; });
    send_signal(SIGUSR1);
    ASSERT_TRUE(wait_until([&] { return first.load() == 1; }));
    send_signal(SIGUSR2);
    ASSERT_TRUE(wait_until([&] { return repeat.load() == 1; }));
    send_signal(SIGUSR1);
    ASSERT_TRUE(wait_until([&] { return repeat.load() == 2; }));
    EXPECT_EQ(first.load(), 1);
}

TEST(ShutdownGuard, RepeatedSignalsWithoutOnRepeatAreIgnored) {
    std::atomic<int> first{0};
    ShutdownGuard guard({SIGUSR1}, [&](int) { ++first; });
    send_signal(SIGUSR1);
    ASSERT_TRUE(wait_until([&] { return first.load() == 1; }));
    send_signal(SIGUSR1);
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(first.load(), 1);
}

TEST(ShutdownGuard, CanBeCreatedAndDestroyedManyTimes) {
    for (int i = 0; i < 30; ++i) {
        std::atomic<int> got{0};
        ShutdownGuard guard({SIGUSR1}, [&](int) { ++got; });
        if (i % 2 == 0) {
            send_signal(SIGUSR1);
            ASSERT_TRUE(wait_until([&] { return got.load() == 1; }));
        }
    }
}

TEST(ShutdownGuard, DestroyingWhileTheCallbackIsRunningWaitsForIt) {
    std::atomic<bool> in_callback{false}, finished{false};
    {
        ShutdownGuard guard({SIGUSR1}, [&](int) {
            in_callback = true;
            std::this_thread::sleep_for(150ms);
            finished = true;
        });
        send_signal(SIGUSR1);
        ASSERT_TRUE(wait_until([&] { return in_callback.load(); }));
    }  // the destructor has to wait for the callback to end
    EXPECT_TRUE(finished.load());
}

// ======================= ShutdownDeadline =======================

TEST(ShutdownDeadline, ExpiresIfNotCancelled) {
    std::atomic<int> expired{0};
    ShutdownDeadline deadline(50ms, [&] { ++expired; });
    deadline.start();
    ASSERT_TRUE(wait_until([&] { return expired.load() == 1; }));
    EXPECT_TRUE(deadline.expired());
}

TEST(ShutdownDeadline, CancelBeforeTheLimitMeansNoExpiry) {
    std::atomic<int> expired{0};
    ShutdownDeadline deadline(300ms, [&] { ++expired; });
    deadline.start();
    deadline.cancel();
    std::this_thread::sleep_for(400ms);
    EXPECT_EQ(expired.load(), 0);
    EXPECT_FALSE(deadline.expired());
}

TEST(ShutdownDeadline, NeverStartedNeverExpires) {
    std::atomic<int> expired{0};
    {
        ShutdownDeadline deadline(20ms, [&] { ++expired; });
        std::this_thread::sleep_for(80ms);
    }
    EXPECT_EQ(expired.load(), 0);
}

TEST(ShutdownDeadline, CancelIsPromptAndRepeatable) {
    ShutdownDeadline deadline(std::chrono::hours(1), [] {});
    deadline.start();
    const auto t0 = std::chrono::steady_clock::now();
    deadline.cancel();
    deadline.cancel();
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 1s);
}

TEST(ShutdownDeadline, StartAfterCancelDoesNothing) {
    std::atomic<int> expired{0};
    ShutdownDeadline deadline(20ms, [&] { ++expired; });
    deadline.cancel();
    deadline.start();
    std::this_thread::sleep_for(80ms);
    EXPECT_EQ(expired.load(), 0);
}

TEST(ShutdownDeadline, StartingTwiceExpiresOnlyOnce) {
    std::atomic<int> expired{0};
    ShutdownDeadline deadline(30ms, [&] { ++expired; });
    deadline.start();
    deadline.start();
    ASSERT_TRUE(wait_until([&] { return expired.load() >= 1; }));
    std::this_thread::sleep_for(80ms);
    EXPECT_EQ(expired.load(), 1);
}

// ======================= shutting down a real server =======================

namespace {

// A little server: GET /slow takes `slow_ms`, GET /fast answers at once.
struct ServerFixture {
    Router router;
    httplib::Server server;
    int port = 0;
    std::thread serving;
    std::atomic<bool> listening_returned{false};

    explicit ServerFixture(int slow_ms) {
        router.add("GET", "/slow", [slow_ms](const HttpRequest&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(slow_ms));
            return json_response(200, "{\"slow\":true}");
        });
        router.add("GET", "/fast", [](const HttpRequest&) { return json_response(200, "{\"fast\":true}"); });
        install_router(server, router, 1 << 20);
        port = server.bind_to_any_port("127.0.0.1");
    }
    void start() {
        serving = std::thread([this] {
            server.listen_after_bind();
            listening_returned = true;
        });
    }
    ~ServerFixture() {
        server.stop();
        if (serving.joinable()) serving.join();
    }
};

}  // namespace

TEST(GracefulShutdown, ARunningRequestFinishesAfterTheStopSignal) {
    ServerFixture f(/*slow_ms=*/500);
    ShutdownGuard guard({SIGUSR1}, [&](int) { stop_server_when_running(f.server); });
    f.start();
    ASSERT_TRUE(wait_until([&] { return f.server.is_running(); }));

    std::atomic<int> status{0};
    std::string body;
    std::thread client([&] {
        httplib::Client c("127.0.0.1", f.port);
        c.set_read_timeout(5, 0);
        auto r = c.Get("/slow");
        status = r ? r->status : -1;
        if (r) body = r->body;
    });
    std::this_thread::sleep_for(150ms);  // the request is now being handled
    send_signal(SIGUSR1);

    client.join();
    EXPECT_EQ(status.load(), 200);  // it was NOT cut off
    EXPECT_EQ(body, "{\"slow\":true}");
    ASSERT_TRUE(wait_until([&] { return f.listening_returned.load(); }));
}

TEST(GracefulShutdown, NewConnectionsAreRefusedAfterTheStop) {
    ServerFixture f(0);
    ShutdownGuard guard({SIGUSR1}, [&](int) { stop_server_when_running(f.server); });
    f.start();
    ASSERT_TRUE(wait_until([&] { return f.server.is_running(); }));
    {
        httplib::Client c("127.0.0.1", f.port);
        auto r = c.Get("/fast");
        ASSERT_TRUE(r);
        EXPECT_EQ(r->status, 200);
    }
    send_signal(SIGUSR1);
    ASSERT_TRUE(wait_until([&] { return f.listening_returned.load(); }));

    httplib::Client late("127.0.0.1", f.port);
    late.set_connection_timeout(1, 0);
    EXPECT_FALSE(late.Get("/fast"));  // nobody is listening any more
}

TEST(GracefulShutdown, ASignalBeforeListeningStillStopsTheServer) {
    ServerFixture f(0);
    ShutdownGuard guard({SIGUSR1}, [&](int) { stop_server_when_running(f.server, 5000ms); });
    send_signal(SIGUSR1);                       // arrives while the server is not listening yet
    std::this_thread::sleep_for(100ms);
    f.start();
    EXPECT_TRUE(wait_until([&] { return f.listening_returned.load(); }));
}

TEST(GracefulShutdown, AStuckRequestTriggersTheDeadline) {
    ServerFixture f(/*slow_ms=*/1200);
    std::atomic<bool> forced{false};
    ShutdownDeadline deadline(200ms, [&] { forced = true; });
    ShutdownGuard guard({SIGUSR1}, [&](int) {
        deadline.start();
        stop_server_when_running(f.server);
    });
    f.start();
    ASSERT_TRUE(wait_until([&] { return f.server.is_running(); }));

    std::thread client([&] {
        httplib::Client c("127.0.0.1", f.port);
        c.set_read_timeout(5, 0);
        c.Get("/slow");
    });
    std::this_thread::sleep_for(100ms);
    send_signal(SIGUSR1);
    EXPECT_TRUE(wait_until([&] { return forced.load(); }, 1000ms));  // 200 ms limit passed first
    client.join();
    deadline.cancel();
}

TEST(GracefulShutdown, AFastDrainBeatsTheDeadline) {
    ServerFixture f(/*slow_ms=*/100);
    std::atomic<bool> forced{false};
    ShutdownDeadline deadline(2000ms, [&] { forced = true; });
    ShutdownGuard guard({SIGUSR1}, [&](int) {
        deadline.start();
        stop_server_when_running(f.server);
    });
    f.start();
    ASSERT_TRUE(wait_until([&] { return f.server.is_running(); }));
    std::thread client([&] {
        httplib::Client c("127.0.0.1", f.port);
        c.Get("/slow");
    });
    std::this_thread::sleep_for(30ms);
    send_signal(SIGUSR1);
    client.join();
    ASSERT_TRUE(wait_until([&] { return f.listening_returned.load(); }));
    deadline.cancel();
    EXPECT_FALSE(forced.load());
}
