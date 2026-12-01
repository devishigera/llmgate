// Streaming (Server-Sent Events) from the provider up to the handler, plus the
// cpp-httplib server end to end. The epoll server's streaming tests are in
// test_epoll_server.cpp.
#include <gtest/gtest.h>
#include <httplib.h>

#include <atomic>
#include <chrono>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "fake_ollama.h"
#include "llmgate/app/app.h"
#include "llmgate/budget/budget_tracker.h"
#include "llmgate/handlers/chat_handler.h"
#include "llmgate/provider/mock.h"
#include "llmgate/provider/ollama.h"
#include "llmgate/provider/router.h"
#include "llmgate/server/httplib_adapter.h"
#include "llmgate/util/sha256.h"
#include "test_helpers.h"

using namespace llmgate;
using std::chrono::milliseconds;
using std::chrono::seconds;
using json = nlohmann::json;

namespace {

// ---- helpers ----------------------------------------------------------------

// Collects what a handler streams. Can pretend the client leaves after N writes.
struct Collector : StreamWriter {
    std::vector<std::string> writes;
    int leave_after = -1;  // the (leave_after+1)th write fails; -1 = never
    bool write(const std::string& data) override {
        if (leave_after >= 0 && static_cast<int>(writes.size()) >= leave_after) return false;
        writes.push_back(data);
        return true;
    }
    std::string all() const {
        std::string out;
        for (const auto& w : writes) out += w;
        return out;
    }
};

struct SseEvent {
    std::string event;
    json data;
};

// Parses "event: x\ndata: {...}\n\n" blocks; comment lines (": ...") are skipped.
std::vector<SseEvent> parse_sse(const std::string& text) {
    std::vector<SseEvent> events;
    std::istringstream in(text);
    std::string line;
    SseEvent current;
    bool has_data = false;
    while (std::getline(in, line)) {
        if (line.empty()) {
            if (has_data) events.push_back(current);
            current = SseEvent{};
            has_data = false;
        } else if (line[0] == ':') {
            continue;
        } else if (line.rfind("event: ", 0) == 0) {
            current.event = line.substr(7);
        } else if (line.rfind("data: ", 0) == 0) {
            current.data = json::parse(line.substr(6));
            has_data = true;
        }
    }
    return events;
}

std::string joined_deltas(const std::vector<SseEvent>& events) {
    std::string out;
    for (const auto& e : events) {
        if (e.event == "delta") out += e.data["content"].get<std::string>();
    }
    return out;
}

int count_events(const std::vector<SseEvent>& events, const std::string& name) {
    int n = 0;
    for (const auto& e : events) n += e.event == name;
    return n;
}

const char* kStreamBody =
    R"({"model":"m","messages":[{"role":"user","content":"hello"}],"stream":true})";

KeyConfig make_key(const std::string& raw) {
    KeyConfig k;
    k.team = "team-a";
    k.key_sha256 = sha256_hex(raw);
    k.rate_limit.burst = 100;
    k.rate_limit.per_second = 100;
    return k;
}

HttpRequest chat_request(const std::string& body = kStreamBody, const std::string& auth = "Bearer lg_live_a") {
    HttpRequest r;
    r.method = "POST";
    r.path = "/v1/chat";
    r.body = body;
    if (!auth.empty()) r.headers["authorization"] = auth;
    return r;
}

RetryPolicy attempts(int n) {
    RetryPolicy p;
    p.max_attempts = n;
    return p;
}

// Everything a handler needs, with a mock provider, budgets, metrics and a log.
struct Env {
    FakeClock clock;
    KeyStore keys;
    RateLimiter limiter{clock.fn()};
    ChatCache cache{100, seconds(60), clock.fn()};
    BudgetTracker budget;
    GatewayMetrics metrics;
    std::ostringstream log_out;
    Logger logger{log_out, LogLevel::Info};
    MockProvider provider;
    CircuitBreaker breaker{3, milliseconds(1000), 1, clock.fn()};
    ProviderRouter router;
    ChatHandler handler;

    explicit Env(MockOptions opts = {})
        : keys({make_key("lg_live_a")}),
          provider(opts),
          router(attempts(1), [](milliseconds) {}, clock.fn()),
          handler(keys, limiter, cache, router, &budget, &metrics, &logger) {
        router.add_ref(provider, breaker, 1, milliseconds(1000));
    }

    // Runs the request and the whole stream; returns the events.
    std::vector<SseEvent> stream(const std::string& body = kStreamBody, Collector* out = nullptr) {
        Collector local;
        Collector& c = out != nullptr ? *out : local;
        HttpResponse r = handler.handle(chat_request(body));
        EXPECT_TRUE(static_cast<bool>(r.stream));
        if (r.stream) r.stream(c);
        return parse_sse(c.all());
    }

    long long used() const { return budget.used_today(sha256_hex("lg_live_a")); }
};

}  // namespace

// ======================= provider: mock =======================

TEST(MockStreaming, SendsTheReplyInWordPieces) {
    MockProvider mock;
    std::vector<std::string> pieces;
    ChatRequest request{"m", {{"user", "hi"}}};
    ChatResponse r = mock.chat_stream(request, milliseconds(100), [&](const std::string& t) {
        pieces.push_back(t);
        return true;
    });
    EXPECT_EQ(pieces, (std::vector<std::string>{"This ", "is ", "a ", "mock ", "reply."}));
    EXPECT_EQ(r.content, "This is a mock reply.");
    EXPECT_GT(r.usage.completion_tokens, 0);
}

TEST(MockStreaming, StopsWhenTheSinkSaysSo) {
    MockProvider mock;
    int seen = 0;
    ChatRequest request{"m", {{"user", "hi"}}};
    EXPECT_THROW(mock.chat_stream(request, milliseconds(100),
                                  [&](const std::string&) { return ++seen < 2; }),
                 StreamCancelled);
    EXPECT_EQ(seen, 2);
    EXPECT_EQ(mock.cancelled_streams(), 1);
}

TEST(MockStreaming, CanFailAfterSomePieces) {
    MockOptions o;
    o.fail_after_chunks = 2;
    MockProvider mock(o);
    int seen = 0;
    ChatRequest request{"m", {{"user", "hi"}}};
    try {
        mock.chat_stream(request, milliseconds(100), [&](const std::string&) { ++seen; return true; });
        FAIL() << "expected a ProviderError";
    } catch (const ProviderError& e) {
        EXPECT_TRUE(e.transient());
    }
    EXPECT_EQ(seen, 2);
}

TEST(MockStreaming, UsualFailuresHappenBeforeTheFirstPiece) {
    MockOptions o;
    o.fail_next_n = 1;
    MockProvider mock(o);
    int seen = 0;
    ChatRequest request{"m", {{"user", "hi"}}};
    EXPECT_THROW(mock.chat_stream(request, milliseconds(100), [&](const std::string&) { ++seen; return true; }),
                 ProviderError);
    EXPECT_EQ(seen, 0);
}

namespace {
// A provider that only knows chat(): the default chat_stream() must still work.
class PlainProvider : public Provider {
public:
    ChatResponse chat(const ChatRequest& r, milliseconds) override {
        ChatResponse out;
        out.model = r.model;
        out.provider = "plain";
        out.content = "whole answer";
        out.usage = {3, 2};
        return out;
    }
    std::string name() const override { return "plain"; }
};
}  // namespace

TEST(ProviderDefaults, ChatStreamSendsTheWholeAnswerAsOnePiece) {
    PlainProvider p;
    std::vector<std::string> pieces;
    ChatResponse r = p.chat_stream(ChatRequest{"m", {{"user", "x"}}}, milliseconds(10),
                                   [&](const std::string& t) { pieces.push_back(t); return true; });
    EXPECT_EQ(pieces, std::vector<std::string>{"whole answer"});
    EXPECT_EQ(r.content, "whole answer");
}

TEST(ProviderDefaults, ChatStreamHonoursACancellingSink) {
    PlainProvider p;
    EXPECT_THROW(p.chat_stream(ChatRequest{"m", {{"user", "x"}}}, milliseconds(10),
                               [](const std::string&) { return false; }),
                 StreamCancelled);
}

// ======================= provider: Ollama =======================

namespace {
const char* kTok1 = R"({"model":"fake","message":{"role":"assistant","content":"Hel"},"done":false})";
const char* kTok2 = R"({"model":"fake","message":{"role":"assistant","content":"lo "},"done":false})";
const char* kTok3 = R"({"model":"fake","message":{"role":"assistant","content":"world"},"done":false})";
const char* kLast = R"({"model":"fake","message":{"role":"assistant","content":""},"done":true,"prompt_eval_count":11,"eval_count":3})";

OllamaProvider ollama_for(const FakeOllama& fake) {
    OllamaOptions o;
    o.url = fake.url();
    return OllamaProvider(o);
}

struct Pieces {
    std::vector<std::string> got;
    DeltaSink sink() {
        return [this](const std::string& t) { got.push_back(t); return true; };
    }
};
}  // namespace

TEST(OllamaStreaming, GivesEachPieceThenTheTotals) {
    FakeOllama fake;
    fake.stream_lines = {kTok1, kTok2, kTok3, kLast};
    OllamaProvider p = ollama_for(fake);
    Pieces pieces;
    ChatResponse r = p.chat_stream(ChatRequest{"m", {{"user", "hi"}}}, milliseconds(2000), pieces.sink());
    EXPECT_EQ(pieces.got, (std::vector<std::string>{"Hel", "lo ", "world"}));
    EXPECT_EQ(r.content, "Hello world");
    EXPECT_EQ(r.usage.prompt_tokens, 11);
    EXPECT_EQ(r.usage.completion_tokens, 3);
    EXPECT_EQ(r.provider, "ollama");
    EXPECT_EQ(r.model, "fake");
}

TEST(OllamaStreaming, AsksOllamaToStream) {
    FakeOllama fake;
    fake.stream_lines = {kTok1, kLast};
    OllamaProvider p = ollama_for(fake);
    Pieces pieces;
    p.chat_stream(ChatRequest{"m", {{"user", "hi"}}}, milliseconds(2000), pieces.sink());
    EXPECT_NE(fake.last_body().find("\"stream\":true"), std::string::npos);
}

TEST(OllamaStreaming, ALastLineWithoutANewlineIsStillUsed) {
    FakeOllama fake;
    fake.stream_lines = {kTok1, kLast};
    fake.stream_final_newline = false;
    OllamaProvider p = ollama_for(fake);
    Pieces pieces;
    ChatResponse r = p.chat_stream(ChatRequest{"m", {{"user", "hi"}}}, milliseconds(2000), pieces.sink());
    EXPECT_EQ(r.content, "Hel");
    EXPECT_EQ(r.usage.completion_tokens, 3);
}

TEST(OllamaStreaming, PiecesArriveWhileTheModelIsStillWriting) {
    FakeOllama fake;
    fake.stream_lines = {kTok1, kTok2, kTok3, kLast};
    fake.stream_delay_ms = 150;
    OllamaProvider p = ollama_for(fake);
    const auto begin = std::chrono::steady_clock::now();
    std::chrono::milliseconds first_piece_at{-1};
    p.chat_stream(ChatRequest{"m", {{"user", "hi"}}}, milliseconds(3000), [&](const std::string&) {
        if (first_piece_at.count() < 0) {
            first_piece_at = std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - begin);
        }
        return true;
    });
    const auto total = std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - begin);
    EXPECT_LT(first_piece_at.count(), 400);  // not held back until the end
    EXPECT_GT(total.count(), 500);
}

TEST(OllamaStreaming, MissingCountsAreEstimated) {
    FakeOllama fake;
    fake.stream_lines = {kTok1, R"({"model":"fake","done":true})"};
    OllamaProvider p = ollama_for(fake);
    Pieces pieces;
    ChatResponse r = p.chat_stream(ChatRequest{"m", {{"user", "twelve chars"}}}, milliseconds(2000), pieces.sink());
    EXPECT_GT(r.usage.prompt_tokens, 0);
    EXPECT_GT(r.usage.completion_tokens, 0);
}

TEST(OllamaStreaming, ACancellingSinkStopsTheDownload) {
    FakeOllama fake;
    fake.stream_lines = {kTok1, kTok2, kTok3, kLast};
    fake.stream_delay_ms = 100;
    OllamaProvider p = ollama_for(fake);
    EXPECT_THROW(p.chat_stream(ChatRequest{"m", {{"user", "hi"}}}, milliseconds(2000),
                               [](const std::string&) { return false; }),
                 StreamCancelled);
    for (int i = 0; i < 100 && fake.client_left() == 0; ++i) std::this_thread::sleep_for(milliseconds(20));
    EXPECT_EQ(fake.client_left(), 1);  // Ollama noticed we hung up (so it can stop generating)
}

TEST(OllamaStreaming, HttpErrorsKeepTheirMeaning) {
    FakeOllama fake;
    fake.stream_lines = {kTok1, kLast};
    OllamaProvider p = ollama_for(fake);
    Pieces pieces;

    fake.status = 404;
    fake.reply_body = R"({"error":"model 'x' not found"})";
    try {
        p.chat_stream(ChatRequest{"x", {{"user", "hi"}}}, milliseconds(2000), pieces.sink());
        FAIL();
    } catch (const ProviderError& e) {
        EXPECT_FALSE(e.transient());
        EXPECT_NE(std::string(e.what()).find("not found"), std::string::npos);
    }

    fake.status = 503;
    fake.reply_body = "busy";
    try {
        p.chat_stream(ChatRequest{"x", {{"user", "hi"}}}, milliseconds(2000), pieces.sink());
        FAIL();
    } catch (const ProviderError& e) {
        EXPECT_TRUE(e.transient());
    }
    EXPECT_TRUE(pieces.got.empty());
}

TEST(OllamaStreaming, AStreamThatEndsEarlyIsATransientFailure) {
    FakeOllama fake;
    fake.stream_lines = {kTok1, kTok2};  // no "done" line
    OllamaProvider p = ollama_for(fake);
    Pieces pieces;
    try {
        p.chat_stream(ChatRequest{"m", {{"user", "hi"}}}, milliseconds(2000), pieces.sink());
        FAIL();
    } catch (const ProviderError& e) {
        EXPECT_TRUE(e.transient());
        EXPECT_NE(std::string(e.what()).find("complete"), std::string::npos);
    }
    EXPECT_EQ(pieces.got.size(), 2u);  // what arrived was still passed on
}

TEST(OllamaStreaming, GarbageInTheStreamIsAPermanentFailure) {
    FakeOllama fake;
    fake.stream_lines = {kTok1, "this is not json", kLast};
    OllamaProvider p = ollama_for(fake);
    Pieces pieces;
    try {
        p.chat_stream(ChatRequest{"m", {{"user", "hi"}}}, milliseconds(2000), pieces.sink());
        FAIL();
    } catch (const ProviderError& e) {
        EXPECT_FALSE(e.transient());
    }
}

TEST(OllamaStreaming, AnErrorLineInTheStreamIsAFailure) {
    FakeOllama fake;
    fake.stream_lines = {kTok1, R"({"error":"the model crashed"})"};
    OllamaProvider p = ollama_for(fake);
    Pieces pieces;
    try {
        p.chat_stream(ChatRequest{"m", {{"user", "hi"}}}, milliseconds(2000), pieces.sink());
        FAIL();
    } catch (const ProviderError& e) {
        EXPECT_NE(std::string(e.what()).find("model crashed"), std::string::npos);
    }
}

TEST(OllamaStreaming, CannotConnectIsTransientAndNotATimeout) {
    OllamaOptions o;
    o.url = "http://127.0.0.1:1";  // nothing listens here
    OllamaProvider p(o);
    Pieces pieces;
    try {
        p.chat_stream(ChatRequest{"m", {{"user", "hi"}}}, milliseconds(1000), pieces.sink());
        FAIL();
    } catch (const ProviderError& e) {
        EXPECT_TRUE(e.transient());
        EXPECT_FALSE(e.timeout());
    }
}

TEST(OllamaStreaming, SilenceLongerThanTheTimeoutIsATimeout) {
    FakeOllama fake;
    fake.stream_lines = {kTok1, kLast};
    fake.stream_delay_ms = 1200;  // longer than the allowed wait for a piece
    OllamaProvider p = ollama_for(fake);
    Pieces pieces;
    try {
        p.chat_stream(ChatRequest{"m", {{"user", "hi"}}}, milliseconds(300), pieces.sink());
        FAIL();
    } catch (const ProviderError& e) {
        EXPECT_TRUE(e.timeout());
    }
}

TEST(OllamaStreaming, ALongAnswerIsNotCutOffByTheTimeoutAsLongAsPiecesKeepComing) {
    FakeOllama fake;
    fake.stream_lines = {kTok1, kTok2, kTok3, kTok1, kTok2, kTok3, kLast};
    fake.stream_delay_ms = 120;  // 7 lines = 840 ms in all, but never 300 ms of silence
    OllamaProvider p = ollama_for(fake);
    Pieces pieces;
    ChatResponse r = p.chat_stream(ChatRequest{"m", {{"user", "hi"}}}, milliseconds(300), pieces.sink());
    EXPECT_EQ(pieces.got.size(), 6u);
}

// ======================= router =======================

namespace {
struct RouterEnv {
    FakeClock clock;
    MockProvider primary;
    MockProvider secondary;
    CircuitBreaker primary_breaker{3, milliseconds(1000), 1, clock.fn()};
    CircuitBreaker secondary_breaker{3, milliseconds(1000), 1, clock.fn()};
    ProviderRouter router;

    explicit RouterEnv(MockOptions a = {}, MockOptions b = {}, int max_attempts = 1)
        : primary([&] { a.name = "primary"; return a; }()),
          secondary([&] { b.name = "secondary"; b.canned_reply = "from the second provider"; return b; }()),
          router(attempts(max_attempts), [](milliseconds) {}, clock.fn()) {
        router.add_ref(primary, primary_breaker, 1, milliseconds(1000));
        router.add_ref(secondary, secondary_breaker, 2, milliseconds(1000));
    }
};
ChatRequest req() { return ChatRequest{"m", {{"user", "hi"}}}; }
}  // namespace

TEST(RouterStreaming, StreamsFromTheBestProvider) {
    RouterEnv env;
    std::string text;
    ChatResponse r = env.router.chat_stream(req(), [&](const std::string& t) { text += t; return true; });
    EXPECT_EQ(text, "This is a mock reply.");
    EXPECT_EQ(r.provider, "primary");
    EXPECT_EQ(env.secondary.calls(), 0);
}

TEST(RouterStreaming, FailsOverWhenTheFirstProviderFailsBeforeAnyText) {
    MockOptions failing;
    failing.fail_next_n = 1;
    RouterEnv env(failing);
    std::string text;
    ChatResponse r = env.router.chat_stream(req(), [&](const std::string& t) { text += t; return true; });
    EXPECT_EQ(text, "from the second provider");
    EXPECT_EQ(r.provider, "secondary");
    EXPECT_EQ(env.router.failover_count(), 1);
}

TEST(RouterStreaming, RetriesBeforeAnyText) {
    MockOptions failing;
    failing.fail_next_n = 1;
    RouterEnv env(failing, {}, /*max_attempts=*/2);
    std::string text;
    ChatResponse r = env.router.chat_stream(req(), [&](const std::string& t) { text += t; return true; });
    EXPECT_EQ(r.provider, "primary");
    EXPECT_EQ(text, "This is a mock reply.");
    EXPECT_EQ(env.primary.calls(), 2);
}

TEST(RouterStreaming, AFailureAfterTheFirstPieceEndsTheStreamWithoutFailoverOrRetry) {
    MockOptions breaks;
    breaks.fail_after_chunks = 2;
    RouterEnv env(breaks, {}, /*max_attempts=*/3);
    std::string text;
    try {
        env.router.chat_stream(req(), [&](const std::string& t) { text += t; return true; });
        FAIL() << "expected StreamInterrupted";
    } catch (const StreamInterrupted& e) {
        EXPECT_FALSE(e.timeout());
    }
    EXPECT_EQ(text, "This is ");        // only what had been sent, nothing repeated
    EXPECT_EQ(env.primary.calls(), 1);   // no retry
    EXPECT_EQ(env.secondary.calls(), 0); // no failover
}

TEST(RouterStreaming, AMidStreamFailureCountsAgainstTheBreaker) {
    MockOptions breaks;
    breaks.fail_after_chunks = 1;
    RouterEnv env(breaks);
    for (int i = 0; i < 3; ++i) {
        EXPECT_THROW(env.router.chat_stream(req(), [](const std::string&) { return true; }), StreamInterrupted);
    }
    EXPECT_EQ(env.primary_breaker.state(), BreakerState::Open);
}

TEST(RouterStreaming, ACancelledStreamIsNotAProviderFailure) {
    RouterEnv env;
    for (int i = 0; i < 6; ++i) {  // more than the breaker's threshold of 3
        EXPECT_THROW(env.router.chat_stream(req(), [](const std::string&) { return false; }), StreamCancelled);
    }
    EXPECT_EQ(env.primary_breaker.state(), BreakerState::Closed);
    EXPECT_EQ(env.router.failover_count(), 0);
    EXPECT_EQ(env.secondary.calls(), 0);
}

TEST(RouterStreaming, NoProviderAvailableWhenEveryBreakerIsOpen) {
    MockOptions failing;
    failing.fail_rate = 1.0;
    RouterEnv env(failing, failing);
    for (int i = 0; i < 3; ++i) {
        EXPECT_THROW(env.router.chat_stream(req(), [](const std::string&) { return true; }), ProviderError);
    }
    EXPECT_THROW(env.router.chat_stream(req(), [](const std::string&) { return true; }), NoProviderAvailable);
}

// ======================= handler =======================

TEST(ChatStreaming, AnswersWithServerSentEvents) {
    Env env;
    HttpResponse r = env.handler.handle(chat_request());
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.headers.at("content-type"), "text/event-stream");
    EXPECT_EQ(r.headers.at("cache-control"), "no-cache");
    EXPECT_FALSE(r.headers.at("x-request-id").empty());
    ASSERT_TRUE(static_cast<bool>(r.stream));
}

TEST(ChatStreaming, SendsDeltasAndThenDone) {
    Env env;
    Collector c;
    auto events = env.stream(kStreamBody, &c);
    EXPECT_EQ(c.writes.front().substr(0, 1), ":");  // the opening comment goes first
    EXPECT_EQ(joined_deltas(events), "This is a mock reply.");
    EXPECT_EQ(count_events(events, "delta"), 5);
    ASSERT_EQ(count_events(events, "done"), 1);
    const SseEvent& done = events.back();
    EXPECT_EQ(done.event, "done");
    EXPECT_EQ(done.data["provider"], "mock");
    EXPECT_EQ(done.data["cached"], false);
    EXPECT_GT(done.data["usage"]["total_tokens"].get<int>(), 0);
    EXPECT_EQ(count_events(events, "error"), 0);
}

TEST(ChatStreaming, EveryPieceIsOneWrite) {
    Env env;
    Collector c;
    env.stream(kStreamBody, &c);
    EXPECT_EQ(c.writes.size(), 1u + 5u + 1u);  // comment, 5 deltas, done
}

TEST(ChatStreaming, ASecondIdenticalRequestIsReplayedFromTheCache) {
    Env env;
    env.stream();
    auto events = env.stream();
    EXPECT_EQ(env.provider.calls(), 1);
    EXPECT_EQ(joined_deltas(events), "This is a mock reply.");
    EXPECT_EQ(count_events(events, "delta"), 1);  // replayed as one piece
    EXPECT_EQ(events.back().data["cached"], true);
}

TEST(ChatStreaming, StreamAndPlainRequestsShareTheCache) {
    Env env;
    env.stream();
    HttpResponse plain = env.handler.handle(chat_request(R"({"model":"m","messages":[{"role":"user","content":"hello"}]})"));
    EXPECT_EQ(json::parse(plain.body)["cached"], true);
    EXPECT_EQ(env.provider.calls(), 1);
}

TEST(ChatStreaming, ErrorsBeforeTheStreamStartAreOrdinaryResponses) {
    Env env;
    HttpResponse no_key = env.handler.handle(chat_request(kStreamBody, ""));
    EXPECT_EQ(no_key.status, 401);
    EXPECT_FALSE(static_cast<bool>(no_key.stream));

    HttpResponse bad = env.handler.handle(chat_request(R"({"model":"m","stream":true})"));
    EXPECT_EQ(bad.status, 400);
    EXPECT_FALSE(static_cast<bool>(bad.stream));

    HttpResponse bad_flag = env.handler.handle(chat_request(R"({"model":"m","messages":[{"role":"user","content":"x"}],"stream":"yes"})"));
    EXPECT_EQ(bad_flag.status, 400);
}

TEST(ChatStreaming, RateLimitStillApplies) {
    Env env;
    env.keys = KeyStore({[] {
        KeyConfig k = make_key("lg_live_a");
        k.rate_limit.burst = 1;
        k.rate_limit.per_second = 0.001;
        return k;
    }()});
    EXPECT_EQ(env.handler.handle(chat_request()).status, 200);
    HttpResponse second = env.handler.handle(chat_request());
    EXPECT_EQ(second.status, 429);
    EXPECT_FALSE(second.headers.at("retry-after").empty());
    EXPECT_FALSE(static_cast<bool>(second.stream));
}

TEST(ChatStreaming, AProviderFailureBeforeAnyTextIsAnErrorEvent) {
    MockOptions failing;
    failing.fail_next_n = 1;
    Env env(failing);
    auto events = env.stream();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].event, "error");
    EXPECT_EQ(events[0].data["error"]["code"], "provider_error");
    EXPECT_EQ(count_events(events, "done"), 0);
}

TEST(ChatStreaming, ATimeoutIsAProviderTimeoutEvent) {
    // A provider that is slower than its allowed time:
    MockOptions o;
    o.latency_ms = 200;
    FakeClock clock;
    MockProvider provider(o);
    CircuitBreaker breaker(3, milliseconds(1000), 1, clock.fn());
    ProviderRouter router(attempts(1), [](milliseconds) {}, clock.fn());
    router.add_ref(provider, breaker, 1, milliseconds(20));
    KeyStore keys({make_key("lg_live_a")});
    RateLimiter limiter(clock.fn());
    ChatCache cache(10, seconds(60), clock.fn());
    ChatHandler handler(keys, limiter, cache, router);
    Collector c;
    HttpResponse r = handler.handle(chat_request());
    r.stream(c);
    auto events = parse_sse(c.all());
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].data["error"]["code"], "provider_timeout");
}

TEST(ChatStreaming, NoProviderAvailableIsAnErrorEvent) {
    MockOptions failing;
    failing.fail_rate = 1.0;
    Env env(failing);
    for (int i = 0; i < 3; ++i) env.stream();  // trips the breaker
    auto events = env.stream();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].data["error"]["code"], "provider_unavailable");
}

TEST(ChatStreaming, AFailureMidAnswerEndsWithAnErrorEventAndIsNotCached) {
    MockOptions breaks;
    breaks.fail_after_chunks = 2;
    Env env(breaks);
    auto events = env.stream();
    EXPECT_EQ(count_events(events, "delta"), 2);
    EXPECT_EQ(joined_deltas(events), "This is ");
    EXPECT_EQ(events.back().event, "error");
    EXPECT_EQ(events.back().data["error"]["code"], "provider_error");
    EXPECT_EQ(count_events(events, "done"), 0);

    env.provider.set_fail_after_chunks(-1);
    auto again = env.stream();  // not served from the cache: the first answer was incomplete
    EXPECT_EQ(again.back().event, "done");
    EXPECT_EQ(again.back().data["cached"], false);
}

TEST(ChatStreaming, ErrorEventsNeverLeakProviderDetails) {
    class Leaky : public Provider {
    public:
        ChatResponse chat(const ChatRequest&, milliseconds) override {
            throw ProviderError("secret internal address 10.1.2.3", true);
        }
        std::string name() const override { return "leaky"; }
    };
    FakeClock clock;
    Leaky leaky;
    CircuitBreaker breaker(3, milliseconds(1000), 1, clock.fn());
    ProviderRouter router(attempts(1), [](milliseconds) {}, clock.fn());
    router.add_ref(leaky, breaker, 1, milliseconds(100));
    KeyStore keys({make_key("lg_live_a")});
    RateLimiter limiter(clock.fn());
    ChatCache cache(10, seconds(60), clock.fn());
    ChatHandler handler(keys, limiter, cache, router);
    Collector c;
    handler.handle(chat_request()).stream(c);
    EXPECT_EQ(c.all().find("10.1.2.3"), std::string::npos);
    EXPECT_EQ(c.all().find("secret"), std::string::npos);
}

TEST(ChatStreaming, ADisconnectingClientCancelsTheProviderCall) {
    Env env;
    Collector c;
    c.leave_after = 3;  // the comment and two pieces get through, then the client is gone
    HttpResponse r = env.handler.handle(chat_request());
    r.stream(c);
    EXPECT_EQ(env.provider.cancelled_streams(), 1);
    EXPECT_EQ(c.all().find("event: done"), std::string::npos);
    EXPECT_EQ(env.breaker.state(), BreakerState::Closed);  // not the provider's fault
    // Nothing was cached from the unfinished answer.
    env.stream();
    EXPECT_EQ(env.provider.calls(), 2);
}

TEST(ChatStreaming, AClientThatIsGoneBeforeTheFirstWriteCostsNothing) {
    Env env;
    Collector c;
    c.leave_after = 0;
    env.handler.handle(chat_request()).stream(c);
    EXPECT_EQ(env.provider.calls(), 0);
    EXPECT_EQ(env.used(), 0);
}

TEST(ChatStreaming, TokensAreCountedWhenTheStreamCompletes) {
    Env env;
    auto events = env.stream();
    EXPECT_EQ(env.used(), events.back().data["usage"]["total_tokens"].get<long long>());
    EXPECT_GT(env.used(), 0);
}

TEST(ChatStreaming, TokensAreStillCountedForAStreamThatWasCutOff) {
    Env env;
    Collector c;
    c.leave_after = 3;
    env.handler.handle(chat_request()).stream(c);
    EXPECT_GT(env.used(), 0);  // the model did produce text for this client
}

TEST(ChatStreaming, ACacheHitCostsNoTokens) {
    Env env;
    env.stream();
    const long long after_first = env.used();
    env.stream();
    EXPECT_EQ(env.used(), after_first);
}

TEST(ChatStreaming, MetricsRecordHowStreamsEnd) {
    Env env;
    env.stream();                       // complete
    Collector c;
    c.leave_after = 2;
    env.handler.handle(chat_request(R"({"model":"m","messages":[{"role":"user","content":"other"}],"stream":true})")).stream(c);  // cancelled
    env.provider.set_fail_next(1);
    env.stream(R"({"model":"m","messages":[{"role":"user","content":"third"}],"stream":true})");  // error
    const std::string text = env.metrics.render();
    EXPECT_NE(text.find("llmgate_streams_total{outcome=\"complete\"} 1"), std::string::npos) << text;
    EXPECT_NE(text.find("llmgate_streams_total{outcome=\"cancelled\"} 1"), std::string::npos);
    EXPECT_NE(text.find("llmgate_streams_total{outcome=\"error\"} 1"), std::string::npos);
    EXPECT_NE(text.find("llmgate_requests_total{status=\"200\"} 1"), std::string::npos);
    EXPECT_NE(text.find("llmgate_requests_total{status=\"499\"} 1"), std::string::npos);
    EXPECT_NE(text.find("llmgate_requests_total{status=\"502\"} 1"), std::string::npos);
    EXPECT_NE(text.find("llmgate_stream_first_token_seconds_count 2"), std::string::npos);
}

TEST(ChatStreaming, TheLogLineIsWrittenWhenTheStreamEnds) {
    Env env;
    HttpResponse r = env.handler.handle(chat_request());
    EXPECT_TRUE(env.log_out.str().empty());  // nothing yet: the answer is still to come
    Collector c;
    r.stream(c);
    const json line = json::parse(env.log_out.str().substr(0, env.log_out.str().find('\n')));
    EXPECT_EQ(line["msg"], "request");
    EXPECT_EQ(line["stream"], true);
    EXPECT_EQ(line["outcome"], "complete");
    EXPECT_EQ(line["status"], 200);
    EXPECT_EQ(line["pieces"], 5);
    EXPECT_EQ(line["provider"], "mock");
    EXPECT_EQ(line["team"], "team-a");
    EXPECT_FALSE(line["first_token_ms"].is_null());
    EXPECT_EQ(line["request_id"], r.headers.at("x-request-id"));
    // never the prompt, never the answer, never the key
    EXPECT_EQ(env.log_out.str().find("hello"), std::string::npos);
    EXPECT_EQ(env.log_out.str().find("mock reply"), std::string::npos);
    EXPECT_EQ(env.log_out.str().find("lg_live"), std::string::npos);
}

TEST(ChatStreaming, ACancelledStreamIsLoggedAs499) {
    Env env;
    Collector c;
    c.leave_after = 2;
    env.handler.handle(chat_request()).stream(c);
    const json line = json::parse(env.log_out.str().substr(0, env.log_out.str().find('\n')));
    EXPECT_EQ(line["outcome"], "cancelled");
    EXPECT_EQ(line["status"], 499);
}

// ======================= the httplib server, end to end =======================

namespace {
Config gateway_config() {
    Config c;
    KeyConfig k = make_key("lg_live_a");
    k.rate_limit.burst = 1000;
    k.rate_limit.per_second = 1000;
    c.keys.push_back(k);
    ProviderConfig p;
    p.name = "mock";
    p.type = "mock";
    c.providers.push_back(p);
    return c;
}
}  // namespace

TEST(HttplibStreaming, ServesAnSseStreamToARealClient) {
    App app(gateway_config());
    HttplibServer server(app.router(), 1 << 20);
    ASSERT_TRUE(server.bind("127.0.0.1", 0));
    std::thread serving([&] { server.run(); });

    httplib::Client client("127.0.0.1", server.port());
    httplib::Headers headers = {{"Authorization", "Bearer lg_live_a"}};
    std::string received;
    httplib::Request req;
    req.method = "POST";
    req.path = "/v1/chat";
    req.headers = headers;
    req.set_header("Content-Type", "application/json");
    req.body = kStreamBody;
    int status = 0;
    std::string content_type;
    req.response_handler = [&](const httplib::Response& r) {
        status = r.status;
        content_type = r.get_header_value("Content-Type");
        return true;
    };
    req.content_receiver = [&](const char* d, size_t n, uint64_t, uint64_t) {
        received.append(d, n);
        return true;
    };
    auto result = client.send(req);
    ASSERT_TRUE(result);
    EXPECT_EQ(status, 200);
    EXPECT_EQ(content_type, "text/event-stream");
    auto events = parse_sse(received);
    EXPECT_EQ(joined_deltas(events), "This is a mock reply.");
    EXPECT_EQ(events.back().event, "done");

    // The same connection still works for an ordinary request afterwards.
    auto health = client.Get("/health");
    ASSERT_TRUE(health);
    EXPECT_EQ(health->status, 200);

    server.stop();
    serving.join();
}

TEST(HttplibStreaming, ErrorsBeforeTheStreamHaveTheirOwnStatus) {
    App app(gateway_config());
    HttplibServer server(app.router(), 1 << 20);
    ASSERT_TRUE(server.bind("127.0.0.1", 0));
    std::thread serving([&] { server.run(); });
    httplib::Client client("127.0.0.1", server.port());
    auto r = client.Post("/v1/chat", kStreamBody, "application/json");  // no key
    ASSERT_TRUE(r);
    EXPECT_EQ(r->status, 401);
    EXPECT_EQ(r->get_header_value("Content-Type"), "application/json");
    server.stop();
    serving.join();
}
