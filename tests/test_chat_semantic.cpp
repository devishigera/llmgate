#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sstream>
#include <vector>

#include "llmgate/handlers/chat_handler.h"
#include "llmgate/metrics/gateway_metrics.h"
#include "llmgate/provider/router.h"
#include "llmgate/util/sha256.h"
#include "test_helpers.h"

using namespace llmgate;
using std::chrono::milliseconds;
using std::chrono::seconds;
using json = nlohmann::json;

namespace {

// Answers with the text it was asked, so a test can tell which question an answer belongs to.
class EchoProvider : public Provider {
public:
    ChatResponse chat(const ChatRequest& request, milliseconds) override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++calls_;
        ChatResponse r;
        r.model = request.model;
        r.provider = "echo";
        r.content = "answer to: " + request.messages.back().content;
        r.usage.prompt_tokens = 1;
        r.usage.completion_tokens = 1;
        return r;
    }
    std::string name() const override { return "echo"; }
    std::size_t calls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return calls_;
    }

private:
    mutable std::mutex mutex_;
    std::size_t calls_ = 0;
};

// Two questions are "the same" for this embedder when the test gave them the same direction.
// Unknown text gets its own direction (so it matches nothing). Remembers what it was asked.
class TableEmbedder : public semantic::Embedder {
public:
    std::map<std::string, semantic::Embedding> table;
    mutable std::mutex mutex;
    mutable std::vector<std::string> asked;
    std::atomic<bool> failing{false};

    semantic::Embedding embed(const std::string& text) const override {
        {
            std::lock_guard<std::mutex> lock(mutex);
            asked.push_back(text);
        }
        if (failing) throw semantic::EmbedError("model is down");
        auto it = table.find(text);
        if (it != table.end()) return it->second;
        // an unknown text: a direction that depends on its length, far from the table's
        const float a = 1.0F + static_cast<float>(text.size() % 7);
        return {0.0F, 0.0F, a, 1.0F};
    }
    std::size_t dimensions() const override { return 4; }
    std::string name() const override { return "table"; }

    std::size_t asked_count() const {
        std::lock_guard<std::mutex> lock(mutex);
        return asked.size();
    }
    std::string last_asked() const {
        std::lock_guard<std::mutex> lock(mutex);
        return asked.back();
    }
};

struct Collector : StreamWriter {
    std::string data;
    bool write(const std::string& d) override {
        data += d;
        return true;
    }
};

RetryPolicy single_attempt() {
    RetryPolicy p;
    p.max_attempts = 1;
    return p;
}

KeyConfig make_key(const std::string& team, const std::string& secret) {
    KeyConfig k;
    k.team = team;
    k.key_sha256 = sha256_hex(secret);
    k.rate_limit.burst = 100;
    k.rate_limit.per_second = 100;
    return k;
}

constexpr const char* kCapital = "What is the capital of France?";
constexpr const char* kCapitalAgain = "which city is the capital of france";
constexpr const char* kBread = "How do I bake bread?";

struct Env {
    FakeClock clock;
    KeyStore keys{{make_key("team-a", "lg_live_a"), make_key("team-b", "lg_live_b")}};
    RateLimiter limiter{clock.fn()};
    ChatCache cache{100, seconds(60), clock.fn()};
    EchoProvider provider;
    CircuitBreaker breaker{3, milliseconds(1000), 1, clock.fn()};
    ProviderRouter router{single_attempt(), [](milliseconds) {}, clock.fn()};
    GatewayMetrics metrics{clock.fn()};
    std::ostringstream log_out;
    Logger logger{log_out, LogLevel::Debug};
    ChatHandler handler{keys, limiter, cache, router, nullptr, &metrics, &logger};
    TableEmbedder* embedder = nullptr;  // owned by `semantic`
    std::unique_ptr<SemanticCache> semantic;

    explicit Env(bool with_semantic = true, float threshold = 0.9F) {
        router.add_ref(provider, breaker, 1, milliseconds(1000));
        auto e = std::make_unique<TableEmbedder>();
        embedder = e.get();
        // kCapital and kCapitalAgain mean the same; kBread is something else.
        embedder->table[kCapital] = {1, 0, 0, 0};
        embedder->table[kCapitalAgain] = {0.99F, 0.1F, 0, 0};
        embedder->table[kBread] = {0, 1, 0, 0};
        SemanticCacheOptions o;
        o.threshold = threshold;
        semantic = std::make_unique<SemanticCache>(std::move(e), o, clock.fn());
        if (with_semantic) handler.set_semantic_cache(semantic.get());
    }

    HttpResponse send_json(const json& messages, const std::string& key = "lg_live_a",
                           const std::string& model = "m", int max_tokens = 64, bool stream = false) {
        json body = {{"model", model}, {"messages", messages}, {"max_tokens", max_tokens}};
        if (stream) body["stream"] = true;
        HttpRequest r;
        r.method = "POST";
        r.path = "/v1/chat";
        r.body = body.dump();
        r.headers["authorization"] = "Bearer " + key;
        return handler.handle(r);
    }

    HttpResponse ask(const std::string& text, const std::string& key = "lg_live_a") {
        return send_json(json::array({{{"role", "user"}, {"content", text}}}), key);
    }

    json last_log() const {
        const std::string all = log_out.str();
        const std::size_t end = all.find_last_of('\n', all.size() - 2);
        return json::parse(all.substr(end == std::string::npos ? 0 : end + 1));
    }
};

bool cached(const HttpResponse& r) { return json::parse(r.body)["cached"].get<bool>(); }
std::string content(const HttpResponse& r) { return json::parse(r.body)["content"]; }

}  // namespace

TEST(ChatSemantic, AParaphraseIsAnsweredFromTheCache) {
    Env env;
    HttpResponse first = env.ask(kCapital);
    ASSERT_EQ(first.status, 200);
    EXPECT_FALSE(cached(first));

    HttpResponse second = env.ask(kCapitalAgain);
    ASSERT_EQ(second.status, 200);
    EXPECT_TRUE(cached(second));
    EXPECT_EQ(content(second), std::string("answer to: ") + kCapital);  // the earlier answer
    EXPECT_EQ(env.provider.calls(), 1u);
}

TEST(ChatSemantic, ADifferentQuestionStillGoesToTheProvider) {
    Env env;
    env.ask(kCapital);
    HttpResponse r = env.ask(kBread);
    EXPECT_FALSE(cached(r));
    EXPECT_EQ(content(r), std::string("answer to: ") + kBread);
    EXPECT_EQ(env.provider.calls(), 2u);
}

TEST(ChatSemantic, NothingChangesWhenItIsNotEnabled) {
    Env env(/*with_semantic=*/false);
    env.ask(kCapital);
    EXPECT_FALSE(cached(env.ask(kCapitalAgain)));
    EXPECT_EQ(env.provider.calls(), 2u);
    EXPECT_EQ(env.embedder->asked_count(), 0u);
}

TEST(ChatSemantic, TheExactCacheStillWorksFirst) {
    Env env;
    env.ask(kCapital);
    const std::size_t asked = env.embedder->asked_count();
    EXPECT_TRUE(cached(env.ask(kCapital)));
    EXPECT_EQ(env.embedder->asked_count(), asked);  // an identical request needs no embedding
}

TEST(ChatSemantic, TeamsNeverSeeEachOthersAnswers) {
    Env env;
    env.ask(kCapital, "lg_live_a");
    HttpResponse r = env.ask(kCapitalAgain, "lg_live_b");
    EXPECT_FALSE(cached(r));
    EXPECT_EQ(env.provider.calls(), 2u);
    EXPECT_TRUE(cached(env.ask(kCapitalAgain, "lg_live_a")));
}

TEST(ChatSemantic, ModelAndMaxTokensMustMatch) {
    Env env;
    auto q = [](const char* t) { return json::array({{{"role", "user"}, {"content", t}}}); };
    env.send_json(q(kCapital), "lg_live_a", "m", 64);
    EXPECT_FALSE(cached(env.send_json(q(kCapitalAgain), "lg_live_a", "other-model", 64)));
    EXPECT_FALSE(cached(env.send_json(q(kCapitalAgain), "lg_live_a", "m", 128)));
    EXPECT_TRUE(cached(env.send_json(q(kCapitalAgain), "lg_live_a", "m", 64)));
}

TEST(ChatSemantic, ASystemMessageIsPartOfTheScope) {
    Env env;
    auto q = [](const char* sys, const char* t) {
        return json::array({{{"role", "system"}, {"content", sys}}, {{"role", "user"}, {"content", t}}});
    };
    env.send_json(q("Answer in French.", kCapital));
    EXPECT_TRUE(cached(env.send_json(q("Answer in French.", kCapitalAgain))));
    EXPECT_FALSE(cached(env.send_json(q("Answer like a pirate.", kCapitalAgain))));
    // a question without any system message is another scope too
    EXPECT_FALSE(cached(env.ask(kCapitalAgain)));
}

TEST(ChatSemantic, ConversationsAreLeftToTheExactCache) {
    Env env;
    json chat = json::array({{{"role", "user"}, {"content", kCapital}},
                             {{"role", "assistant"}, {"content", "Paris"}},
                             {{"role", "user"}, {"content", "and of Spain?"}}});
    EXPECT_FALSE(cached(env.send_json(chat)));
    EXPECT_EQ(env.embedder->asked_count(), 0u);  // not even looked at
    EXPECT_TRUE(cached(env.send_json(chat)));    // the exact cache still serves an identical chat
    EXPECT_EQ(env.provider.calls(), 1u);
}

TEST(ChatSemantic, AssistantFirstOrSystemOnlyShapesAreSkipped) {
    Env env;
    EXPECT_EQ(env.send_json(json::array({{{"role", "system"}, {"content", "x"}}})).status, 200);
    EXPECT_EQ(env.send_json(json::array({{{"role", "assistant"}, {"content", kCapital}}})).status, 200);
    EXPECT_EQ(env.embedder->asked_count(), 0u);
}

TEST(ChatSemantic, PersonalDataIsRedactedBeforeItIsEmbedded) {
    Env env;
    SafetyConfig s;
    s.pii = "redact";
    env.handler.set_safety(s);
    env.ask("Write to jane@example.com about the capital");
    EXPECT_EQ(env.embedder->last_asked(), "Write to [EMAIL] about the capital");
}

TEST(ChatSemantic, AFailingEmbedderNeverFailsTheRequest) {
    Env env;
    env.embedder->failing = true;
    HttpResponse r = env.ask(kCapital);
    ASSERT_EQ(r.status, 200);
    EXPECT_FALSE(cached(r));
    EXPECT_EQ(env.provider.calls(), 1u);
    EXPECT_FALSE(cached(env.ask(kCapitalAgain)));  // nothing stored, nothing found
    EXPECT_EQ(env.provider.calls(), 2u);
    // the cooldown means the model was only asked once
    EXPECT_EQ(env.embedder->asked_count(), 1u);
}

TEST(ChatSemantic, ItRecoversWhenTheEmbedderComesBack) {
    Env env;
    env.embedder->failing = true;
    env.ask(kCapital);
    env.embedder->failing = false;
    env.clock.advance_ms(31000);
    // The same question with one more space: another exact-cache key, but the same vector.
    env.embedder->table[std::string(kCapital) + " "] = {1, 0, 0, 0};
    env.ask(std::string(kCapital) + " ");  // embedded again and stored
    env.ask(kCapitalAgain);
    EXPECT_EQ(env.provider.calls(), 2u);   // the second question was a hit
}

TEST(ChatSemantic, ALogLineSaysWhenTheAnswerWasSemantic) {
    Env env;
    env.ask(kCapital);
    EXPECT_FALSE(env.last_log().contains("semantic_hit"));
    env.ask(kCapitalAgain);
    json log = env.last_log();
    EXPECT_EQ(log["semantic_hit"], true);
    EXPECT_EQ(log["cache_hit"], true);
    EXPECT_EQ(log["provider"], "echo");
    EXPECT_EQ(env.log_out.str().find(kCapital), std::string::npos);  // never the prompt
}

TEST(ChatSemantic, MetricsCountHitsMissesAndSkips) {
    Env env;
    env.ask(kCapital);       // miss
    env.ask(kCapitalAgain);  // hit
    env.ask(kBread);         // miss
    env.embedder->failing = true;
    env.ask("something new and different");  // error
    env.ask("another new question");         // skipped: the embedder is resting
    const std::string page = env.metrics.render();
    EXPECT_NE(page.find("llmgate_semantic_cache_total{result=\"hit\"} 1\n"), std::string::npos) << page;
    EXPECT_NE(page.find("llmgate_semantic_cache_total{result=\"miss\"} 2\n"), std::string::npos) << page;
    EXPECT_NE(page.find("llmgate_semantic_cache_total{result=\"error\"} 1\n"), std::string::npos) << page;
    EXPECT_NE(page.find("llmgate_semantic_cache_total{result=\"skipped\"} 1\n"), std::string::npos) << page;
    EXPECT_NE(page.find("llmgate_cache_hits_total 1\n"), std::string::npos) << page;
    EXPECT_NE(page.find("llmgate_cache_misses_total 4\n"), std::string::npos) << page;
}

TEST(ChatSemantic, AStreamedRequestGetsAParaphraseReplayed) {
    Env env;
    env.ask(kCapital);
    HttpResponse r = env.send_json(json::array({{{"role", "user"}, {"content", kCapitalAgain}}}),
                                   "lg_live_a", "m", 64, /*stream=*/true);
    ASSERT_EQ(r.status, 200);
    ASSERT_TRUE(static_cast<bool>(r.stream));
    Collector w;
    r.stream(w);
    EXPECT_NE(w.data.find(std::string("answer to: ") + kCapital), std::string::npos) << w.data;
    EXPECT_NE(w.data.find("\"cached\":true"), std::string::npos) << w.data;
    EXPECT_EQ(env.provider.calls(), 1u);
}

TEST(ChatSemantic, AStreamedAnswerIsRememberedToo) {
    Env env;
    HttpResponse r = env.send_json(json::array({{{"role", "user"}, {"content", kCapital}}}), "lg_live_a",
                                   "m", 64, /*stream=*/true);
    ASSERT_TRUE(static_cast<bool>(r.stream));
    Collector w;
    r.stream(w);
    EXPECT_TRUE(cached(env.ask(kCapitalAgain)));
    EXPECT_EQ(env.provider.calls(), 1u);
}

TEST(ChatSemantic, ARefusedRequestNeverReachesTheEmbedder) {
    Env env;
    SafetyConfig s;
    s.pii = "block";
    env.handler.set_safety(s);
    EXPECT_EQ(env.ask("mail jane@example.com").status, 400);
    EXPECT_EQ(env.embedder->asked_count(), 0u);
}

TEST(ChatSemantic, AFailedEmbeddingIsLoggedOnceWithItsReasonButNeverTheQuestion) {
    Env env;
    env.embedder->failing = true;
    env.ask("a question nobody should see in the log");
    env.ask("a second question");  // during the rest: nothing new to say
    const std::string log = env.log_out.str();
    const std::size_t first = log.find("semantic_embed_failed");
    ASSERT_NE(first, std::string::npos) << log;
    EXPECT_EQ(log.find("semantic_embed_failed", first + 1), std::string::npos) << log;
    EXPECT_NE(log.find("model is down"), std::string::npos) << log;
    EXPECT_EQ(log.find("nobody should see"), std::string::npos) << log;
}
