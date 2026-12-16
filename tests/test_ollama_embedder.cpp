#include <gtest/gtest.h>

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <nlohmann/json.hpp>
#include <thread>
#include <vector>

#include "llmgate/semantic/ollama_embedder.h"

using namespace llmgate::semantic;
using json = nlohmann::json;

namespace {

// A tiny fake Ollama that answers POST /api/embed the way a test tells it to.
class FakeEmbedServer {
public:
    int status = 200;
    std::string reply_body = R"({"model":"nomic-embed-text","embeddings":[[0.5,0.25,-1,0]],"total_duration":123})";
    int delay_ms = 0;

    FakeEmbedServer() {
        server_.Post("/api/embed", [this](const httplib::Request& req, httplib::Response& res) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                last_body_ = req.body;
                ++calls_;
            }
            if (delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            res.status = status;
            res.set_content(reply_body, "application/json");
        });
        port_ = server_.bind_to_any_port("127.0.0.1");
        EXPECT_GT(port_, 0);
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }
    ~FakeEmbedServer() {
        server_.stop();
        if (thread_.joinable()) thread_.join();
    }
    FakeEmbedServer(const FakeEmbedServer&) = delete;
    FakeEmbedServer& operator=(const FakeEmbedServer&) = delete;

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }
    int calls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return calls_;
    }
    std::string last_body() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_body_;
    }

private:
    httplib::Server server_;
    std::thread thread_;
    int port_ = 0;
    mutable std::mutex mutex_;
    std::string last_body_;
    int calls_ = 0;
};

OllamaEmbedder make(const FakeEmbedServer& fake, int timeout_ms = 2000) {
    OllamaEmbedderOptions o;
    o.url = fake.url();
    o.model = "nomic-embed-text";
    o.timeout_ms = timeout_ms;
    return OllamaEmbedder(o);
}

// Runs embed() and returns the error it threw (nullptr-like: transient is checked by the caller).
struct Failure {
    bool threw = false;
    bool transient = false;
    std::string message;
};

Failure failure_of(const OllamaEmbedder& e, const std::string& text = "hello") {
    Failure f;
    try {
        e.embed(text);
    } catch (const EmbedError& err) {
        f.threw = true;
        f.transient = err.transient();
        f.message = err.what();
    }
    return f;
}

bool mentions(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

}  // namespace

TEST(OllamaEmbedder, ReturnsTheVectorAndLearnsTheSize) {
    FakeEmbedServer fake;
    OllamaEmbedder e = make(fake);
    EXPECT_EQ(e.dimensions(), 0u);  // not known before the first answer
    Embedding v = e.embed("What is the capital of France?");
    EXPECT_EQ(v, (Embedding{0.5F, 0.25F, -1.0F, 0.0F}));
    EXPECT_EQ(e.dimensions(), 4u);
    EXPECT_EQ(e.name(), "ollama:nomic-embed-text");
}

TEST(OllamaEmbedder, SendsTheModelAndTheText) {
    FakeEmbedServer fake;
    make(fake).embed("hello \"quoted\"\nworld");
    json sent = json::parse(fake.last_body());
    EXPECT_EQ(sent["model"], "nomic-embed-text");
    EXPECT_EQ(sent["input"], "hello \"quoted\"\nworld");
}

TEST(OllamaEmbedder, AcceptsWholeNumbersAndIgnoresExtraFields) {
    FakeEmbedServer fake;
    fake.reply_body = R"({"embeddings":[[1,0,2]],"extra":{"a":1}})";
    EXPECT_EQ(make(fake).embed("x"), (Embedding{1, 0, 2}));
}

TEST(OllamaEmbedder, OnlyTheFirstVectorIsUsed) {
    FakeEmbedServer fake;
    fake.reply_body = R"({"embeddings":[[1,2],[3,4]]})";
    EXPECT_EQ(make(fake).embed("x"), (Embedding{1, 2}));
}

TEST(OllamaEmbedder, BlankTextMakesNoCallAndGivesAnEmptyVector) {
    FakeEmbedServer fake;
    OllamaEmbedder e = make(fake);
    for (const char* text : {"", "   ", "\n\t "}) EXPECT_TRUE(e.embed(text).empty()) << text;
    EXPECT_EQ(fake.calls(), 0);
}

TEST(OllamaEmbedder, ModelNotPulledIsPermanentAndSaysWhy) {
    FakeEmbedServer fake;
    fake.status = 404;
    fake.reply_body = R"({"error":"model \"nomic-embed-text\" not found, try pulling it first"})";
    Failure f = failure_of(make(fake));
    ASSERT_TRUE(f.threw);
    EXPECT_FALSE(f.transient);
    EXPECT_TRUE(mentions(f.message, "HTTP 404"));
    EXPECT_TRUE(mentions(f.message, "try pulling it first"));
}

TEST(OllamaEmbedder, ServerErrorsAreTransient) {
    for (int status : {500, 503, 408, 429}) {
        FakeEmbedServer fake;
        fake.status = status;
        fake.reply_body = "{}";
        Failure f = failure_of(make(fake));
        ASSERT_TRUE(f.threw) << status;
        EXPECT_TRUE(f.transient) << status;
    }
}

TEST(OllamaEmbedder, OtherClientErrorsArePermanent) {
    FakeEmbedServer fake;
    fake.status = 400;
    fake.reply_body = R"({"error":"bad input"})";
    Failure f = failure_of(make(fake));
    ASSERT_TRUE(f.threw);
    EXPECT_FALSE(f.transient);
}

TEST(OllamaEmbedder, UnusableAnswersArePermanentErrors) {
    const char* bad[] = {
        "not json",
        "[]",
        "{}",
        R"({"embeddings":[]})",
        R"({"embeddings":"x"})",
        R"({"embeddings":[5]})",
        R"({"embeddings":[[]]})",
        R"({"embeddings":[["a","b"]]})",
        R"({"embeddings":[[1,null]]})",
        R"({"error":"out of memory"})",
    };
    for (const char* body : bad) {
        FakeEmbedServer fake;
        fake.reply_body = body;
        Failure f = failure_of(make(fake));
        EXPECT_TRUE(f.threw) << body;
        EXPECT_FALSE(f.transient) << body;
    }
}

TEST(OllamaEmbedder, ASizeChangeIsAnError) {
    FakeEmbedServer fake;
    OllamaEmbedder e = make(fake);
    EXPECT_EQ(e.embed("a").size(), 4u);
    fake.reply_body = R"({"embeddings":[[1,2,3]]})";
    Failure f = failure_of(e, "b");
    ASSERT_TRUE(f.threw);
    EXPECT_FALSE(f.transient);
    EXPECT_TRUE(mentions(f.message, "size changed from 4 to 3"));
    EXPECT_EQ(e.dimensions(), 4u);  // unchanged
}

TEST(OllamaEmbedder, UnreachableServerIsTransient) {
    OllamaEmbedderOptions o;
    o.url = "http://127.0.0.1:1";  // nothing listens here
    o.timeout_ms = 2000;
    Failure f = failure_of(OllamaEmbedder(o));
    ASSERT_TRUE(f.threw);
    EXPECT_TRUE(f.transient);
    EXPECT_TRUE(mentions(f.message, "cannot reach"));
}

TEST(OllamaEmbedder, SlowServerTimesOut) {
    FakeEmbedServer fake;
    fake.delay_ms = 400;
    Failure f = failure_of(make(fake, /*timeout_ms=*/100));
    ASSERT_TRUE(f.threw);
    EXPECT_TRUE(f.transient);
    EXPECT_TRUE(mentions(f.message, "timed out after 100 ms"));
}

TEST(OllamaEmbedder, RejectsBadOptions) {
    OllamaEmbedderOptions o;
    o.url = "https://localhost:11434";
    EXPECT_THROW(OllamaEmbedder{o}, std::invalid_argument);
    o.url = "localhost:11434";
    EXPECT_THROW(OllamaEmbedder{o}, std::invalid_argument);
    o.url = "http://localhost:11434";
    o.timeout_ms = 0;
    EXPECT_THROW(OllamaEmbedder{o}, std::invalid_argument);
    o.timeout_ms = 100;
    o.model = "";
    EXPECT_THROW(OllamaEmbedder{o}, std::invalid_argument);
}

TEST(OllamaEmbedder, SafeToCallFromSeveralThreads) {
    FakeEmbedServer fake;
    OllamaEmbedder e = make(fake);
    std::atomic<int> good{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 10; ++i) {
                if (e.embed("text " + std::to_string(i)).size() == 4u) ++good;
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(good.load(), 40);
    EXPECT_EQ(e.dimensions(), 4u);
}
