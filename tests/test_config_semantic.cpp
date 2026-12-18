#include <gtest/gtest.h>

#include <nlohmann/json.hpp>
#include <string>

#include "llmgate/app/app.h"
#include "llmgate/config/config.h"
#include "llmgate/util/sha256.h"

using namespace llmgate;

namespace {

std::string with_semantic(const std::string& block) {
    return R"({"providers":[{"name":"m","type":"mock"}],)"
           R"("keys":[{"team":"t","key_sha256":")" +
           std::string(64, 'a') + R"("}])" +
           (block.empty() ? "" : R"(,"semantic_cache":)" + block) + "}";
}

bool fails_with(const std::string& block, const std::string& part) {
    try {
        load_config_from_string(with_semantic(block));
    } catch (const ConfigError& e) {
        return std::string(e.what()).find(part) != std::string::npos;
    }
    return false;
}

}  // namespace

TEST(ConfigSemantic, IsOffByDefault) {
    Config c = load_config_from_string(with_semantic(""));
    EXPECT_FALSE(c.semantic_cache.enabled);
    EXPECT_EQ(c.semantic_cache.embedder, "ollama");
    EXPECT_EQ(c.semantic_cache.model, "nomic-embed-text");
    EXPECT_DOUBLE_EQ(c.semantic_cache.threshold, 0.92);
    EXPECT_EQ(c.semantic_cache.capacity, 1000u);
    EXPECT_EQ(c.semantic_cache.ttl_seconds, 600);
    EXPECT_EQ(c.semantic_cache.timeout_ms, 10000);
    EXPECT_EQ(c.semantic_cache.index, "brute_force");
}

TEST(ConfigSemantic, ReadsEveryField) {
    Config c = load_config_from_string(with_semantic(
        R"({"enabled":true,"embedder":"ollama","url":"http://10.0.0.5:11434","model":"mxbai-embed-large",)"
        R"("timeout_ms":1500,"dimensions":128,"threshold":0.85,"index":"hnsw","capacity":50,"ttl_seconds":30})"));
    const SemanticCacheConfig& s = c.semantic_cache;
    EXPECT_TRUE(s.enabled);
    EXPECT_EQ(s.url, "http://10.0.0.5:11434");
    EXPECT_EQ(s.model, "mxbai-embed-large");
    EXPECT_EQ(s.timeout_ms, 1500);
    EXPECT_EQ(s.dimensions, 128);
    EXPECT_DOUBLE_EQ(s.threshold, 0.85);
    EXPECT_EQ(s.capacity, 50u);
    EXPECT_EQ(s.ttl_seconds, 30);
    EXPECT_EQ(s.index, "hnsw");
}

TEST(ConfigSemantic, AcceptsAWholeNumberThreshold) {
    Config c = load_config_from_string(with_semantic(R"({"enabled":true,"threshold":1})"));
    EXPECT_DOUBLE_EQ(c.semantic_cache.threshold, 1.0);
}

TEST(ConfigSemantic, RejectsBadValuesAndNamesTheField) {
    EXPECT_TRUE(fails_with(R"({"enabled":"yes"})", "semantic_cache.enabled"));
    EXPECT_TRUE(fails_with(R"({"embedder":"openai"})", "semantic_cache.embedder"));
    EXPECT_TRUE(fails_with(R"({"threshold":0})", "semantic_cache.threshold"));
    EXPECT_TRUE(fails_with(R"({"threshold":1.5})", "semantic_cache.threshold"));
    EXPECT_TRUE(fails_with(R"({"threshold":"high"})", "semantic_cache.threshold"));
    EXPECT_TRUE(fails_with(R"({"index":"annoy"})", "semantic_cache.index"));
    EXPECT_TRUE(fails_with(R"({"capacity":0})", "semantic_cache.capacity"));
    EXPECT_TRUE(fails_with(R"({"ttl_seconds":0})", "semantic_cache.ttl_seconds"));
    EXPECT_TRUE(fails_with(R"({"timeout_ms":0})", "semantic_cache.timeout_ms"));
    EXPECT_TRUE(fails_with(R"({"dimensions":4})", "semantic_cache.dimensions"));
    EXPECT_TRUE(fails_with(R"({"model":""})", "semantic_cache.model"));
    EXPECT_TRUE(fails_with(R"({"nonsense":1})", "semantic_cache"));
    EXPECT_TRUE(fails_with(R"([])", "semantic_cache must be an object"));
}

TEST(ConfigSemantic, AnOllamaEmbedderNeedsAnHttpUrlOnlyWhenOn) {
    EXPECT_TRUE(fails_with(R"({"enabled":true,"url":"https://x"})", "http://"));
    EXPECT_TRUE(fails_with(R"({"enabled":true,"url":"localhost:11434"})", "http://"));
    EXPECT_NO_THROW(load_config_from_string(with_semantic(R"({"enabled":false,"url":"https://x"})")));
    EXPECT_NO_THROW(load_config_from_string(
        with_semantic(R"({"enabled":true,"embedder":"hashing","url":"https://ignored"})")));
}

TEST(ConfigSemantic, TheStartupSummaryMentionsItOnlyWhenOnAndNeverTheUrl) {
    Config off = load_config_from_string(with_semantic(""));
    EXPECT_EQ(describe(off).find("semantic"), std::string::npos);
    Config on = load_config_from_string(with_semantic(R"({"enabled":true,"url":"http://secret-host:1"})"));
    const std::string text = describe(on);
    EXPECT_NE(text.find("config: semantic_cache embedder=ollama model=nomic-embed-text threshold=0.92"),
              std::string::npos)
        << text;
    EXPECT_EQ(text.find("secret-host"), std::string::npos);
    Config hashing = load_config_from_string(with_semantic(R"({"enabled":true,"embedder":"hashing"})"));
    EXPECT_NE(describe(hashing).find("semantic_cache embedder=hashing threshold"), std::string::npos);
}

// ---- the setting really reaches the running gateway (through App) -------------------

namespace {

Config app_config(const SemanticCacheConfig& semantic) {
    Config c;
    ProviderConfig p;
    p.name = "mock";
    p.type = "mock";
    c.providers.push_back(p);
    KeyConfig k;
    k.team = "t";
    k.key_sha256 = sha256_hex("lg_live_testkey");
    c.keys.push_back(k);
    c.semantic_cache = semantic;
    return c;
}

HttpResponse send_chat(App& app, const std::string& text) {
    HttpRequest r;
    r.method = "POST";
    r.path = "/v1/chat";
    r.headers["authorization"] = "Bearer lg_live_testkey";
    r.body = nlohmann::json{{"model", "m"},
                            {"messages", nlohmann::json::array({{{"role", "user"}, {"content", text}}})}}
                 .dump();
    return app.router().dispatch(r);
}

bool cached(const HttpResponse& r) { return nlohmann::json::parse(r.body)["cached"].get<bool>(); }

}  // namespace

TEST(AppSemantic, OffByDefaultSoAParaphraseIsNotCached) {
    App app(app_config({}));
    send_chat(app, "What is the capital of France?");
    EXPECT_FALSE(cached(send_chat(app, "what is the capital of france")));
}

TEST(AppSemantic, TheHashingEmbedderMatchesTheSameWordsWorkedDifferently) {
    SemanticCacheConfig s;
    s.enabled = true;
    s.embedder = "hashing";
    s.threshold = 0.8;
    App app(app_config(s));
    EXPECT_FALSE(cached(send_chat(app, "What is the capital of France?")));
    EXPECT_TRUE(cached(send_chat(app, "what is the CAPITAL of france")));
    EXPECT_FALSE(cached(send_chat(app, "How do I bake sourdough bread?")));
    bool noted = false;
    for (const auto& n : app.notes()) noted = noted || n.find("semantic cache on (hashing-256)") == 0;
    EXPECT_TRUE(noted);
}

TEST(AppSemantic, TheHnswIndexWorksThroughTheGateway) {
    SemanticCacheConfig s;
    s.enabled = true;
    s.embedder = "hashing";
    s.threshold = 0.8;
    s.index = "hnsw";
    App app(app_config(s));
    EXPECT_FALSE(cached(send_chat(app, "What is the capital of France?")));
    EXPECT_TRUE(cached(send_chat(app, "what is the CAPITAL of france")));
    EXPECT_FALSE(cached(send_chat(app, "How do I bake sourdough bread?")));
}

TEST(AppSemantic, AnUnreachableOllamaDoesNotBreakChat) {
    SemanticCacheConfig s;
    s.enabled = true;
    s.embedder = "ollama";
    s.url = "http://127.0.0.1:1";  // nothing listens here
    s.timeout_ms = 500;
    App app(app_config(s));
    HttpResponse r = send_chat(app, "What is the capital of France?");
    EXPECT_EQ(r.status, 200);
    EXPECT_FALSE(cached(r));
    EXPECT_NE(app.metrics().render().find("llmgate_semantic_cache_total{result=\"error\"} 1"),
              std::string::npos);
}
