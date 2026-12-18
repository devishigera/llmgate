#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "llmgate/cache/semantic_cache.h"

using namespace llmgate;
using namespace llmgate::semantic;
using std::chrono::seconds;

namespace {

// A vector in 2-D at the given angle: two of them have cosine similarity cos(angle difference).
Embedding at(double angle) {
    return {static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle))};
}

ChatResponse answer(const std::string& text) {
    ChatResponse r;
    r.model = "m";
    r.provider = "p";
    r.content = text;
    r.usage.prompt_tokens = 1;
    r.usage.completion_tokens = 2;
    return r;
}

// Gives the vector a test chose for each text; can be told to fail. Counts its calls.
class ScriptedEmbedder : public Embedder {
public:
    std::map<std::string, Embedding> table;
    mutable std::atomic<int> calls{0};
    std::atomic<bool> failing{false};

    Embedding embed(const std::string& text) const override {
        ++calls;
        if (failing) throw EmbedError("model is down");
        auto it = table.find(text);
        return it == table.end() ? Embedding{} : it->second;
    }
    std::size_t dimensions() const override { return 2; }
    std::string name() const override { return "scripted"; }
};

struct Fixture {
    ScriptedEmbedder* embedder = nullptr;  // owned by the cache
    TimePoint now{};
    std::unique_ptr<SemanticCache> cache;

    explicit Fixture(SemanticCacheOptions options = {}) {
        auto e = std::make_unique<ScriptedEmbedder>();
        embedder = e.get();
        cache = std::make_unique<SemanticCache>(std::move(e), options, [this] { return now; });
    }
    void advance(seconds s) { now += s; }
};

SemanticCacheOptions options(float threshold = 0.9F, std::size_t capacity = 100, int ttl_s = 600) {
    SemanticCacheOptions o;
    o.threshold = threshold;
    o.capacity = capacity;
    o.ttl = seconds(ttl_s);
    o.error_cooldown = seconds(30);
    return o;
}

}  // namespace

TEST(SemanticCache, EmptyCacheFindsNothing) {
    Fixture f(options());
    EXPECT_FALSE(f.cache->find("s", at(0)).has_value());
    EXPECT_EQ(f.cache->size(), 0u);
}

TEST(SemanticCache, FindsTheAnswerForTheSameQuestion) {
    Fixture f(options());
    f.cache->put("s", at(0), answer("Paris"));
    auto hit = f.cache->find("s", at(0));
    ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(hit->content, "Paris");
    EXPECT_EQ(hit->usage.total(), 3);
}

TEST(SemanticCache, SimilarEnoughHitsAndTooFarMisses) {
    Fixture f(options(0.9F));
    f.cache->put("s", at(0), answer("Paris"));
    EXPECT_TRUE(f.cache->find("s", at(0.2)).has_value());   // cos 0.2  = 0.980
    EXPECT_TRUE(f.cache->find("s", at(-0.4)).has_value());  // cos 0.4  = 0.921
    EXPECT_FALSE(f.cache->find("s", at(0.5)).has_value());  // cos 0.5  = 0.878
    EXPECT_FALSE(f.cache->find("s", at(1.5)).has_value());
}

TEST(SemanticCache, ThresholdOfOneNeedsAnIdenticalDirection) {
    Fixture f(options(1.0F));
    f.cache->put("s", at(0.3), answer("a"));
    EXPECT_TRUE(f.cache->find("s", {2 * std::cos(0.3F), 2 * std::sin(0.3F)}).has_value());
    EXPECT_FALSE(f.cache->find("s", at(0.31)).has_value());
}

TEST(SemanticCache, AnswersAreNeverSharedAcrossScopes) {
    Fixture f(options());
    f.cache->put("team-a", at(0), answer("secret of a"));
    EXPECT_FALSE(f.cache->find("team-b", at(0)).has_value());
    EXPECT_TRUE(f.cache->find("team-a", at(0)).has_value());
}

TEST(SemanticCache, ABusyScopeCannotHideAQuietOne) {
    Fixture f(options());
    for (int i = 0; i < 50; ++i) f.cache->put("busy", at(0.001 * i), answer("busy"));
    f.cache->put("quiet", at(0.1), answer("quiet"));
    auto hit = f.cache->find("quiet", at(0));
    ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(hit->content, "quiet");
}

TEST(SemanticCache, TheBestMatchWins) {
    Fixture f(options(0.8F));
    f.cache->put("s", at(0.5), answer("far"));
    f.cache->put("s", at(0.05), answer("near"));
    EXPECT_EQ(f.cache->find("s", at(0))->content, "near");
}

TEST(SemanticCache, AnswersExpire) {
    Fixture f(options(0.9F, 100, 600));
    f.cache->put("s", at(0), answer("a"));
    f.advance(seconds(599));
    EXPECT_TRUE(f.cache->find("s", at(0)).has_value());
    f.advance(seconds(1));
    EXPECT_FALSE(f.cache->find("s", at(0)).has_value());
    EXPECT_EQ(f.cache->size(), 0u);  // removed when found expired
}

TEST(SemanticCache, ExpiredAnswersAreDroppedWhenSomethingIsStored) {
    Fixture f(options(0.9F, 100, 600));
    f.cache->put("s", at(0), answer("old"));
    f.cache->put("s", at(1.5), answer("old2"));
    f.advance(seconds(700));
    f.cache->put("s", at(3), answer("new"));
    EXPECT_EQ(f.cache->size(), 1u);
}

TEST(SemanticCache, AnExpiredNeighbourDoesNotHideALiveOne) {
    Fixture f(options(0.8F, 100, 600));
    f.cache->put("s", at(0), answer("expired-but-closest"));
    f.advance(seconds(400));
    f.cache->put("s", at(0.3), answer("alive"));
    f.advance(seconds(300));  // the first is now 700 s old, the second 300 s
    auto hit = f.cache->find("s", at(0));
    ASSERT_TRUE(hit.has_value());
    EXPECT_EQ(hit->content, "alive");
}

TEST(SemanticCache, TheOldestAnswerIsEvictedWhenFull) {
    Fixture f(options(0.9F, 3));
    f.cache->put("s", at(0), answer("1"));
    f.cache->put("s", at(1), answer("2"));
    f.cache->put("s", at(2), answer("3"));
    f.cache->put("s", at(3), answer("4"));
    EXPECT_EQ(f.cache->size(), 3u);
    EXPECT_FALSE(f.cache->find("s", at(0)).has_value());
    EXPECT_TRUE(f.cache->find("s", at(1)).has_value());
    EXPECT_TRUE(f.cache->find("s", at(3)).has_value());
}

TEST(SemanticCache, CapacityCountsAllScopesTogether) {
    Fixture f(options(0.9F, 2));
    f.cache->put("a", at(0), answer("a"));
    f.cache->put("b", at(0), answer("b"));
    f.cache->put("c", at(0), answer("c"));
    EXPECT_EQ(f.cache->size(), 2u);
    EXPECT_FALSE(f.cache->find("a", at(0)).has_value());
    EXPECT_TRUE(f.cache->find("c", at(0)).has_value());
}

TEST(SemanticCache, StoringTheSameQuestionReplacesItsAnswer) {
    Fixture f(options(0.9F, 2));
    f.cache->put("s", at(0), answer("old"));
    f.cache->put("s", at(1), answer("other"));
    f.cache->put("s", at(0), answer("new"));  // full, but a replacement must not evict "other"
    EXPECT_EQ(f.cache->size(), 2u);
    EXPECT_EQ(f.cache->find("s", at(0))->content, "new");
    EXPECT_TRUE(f.cache->find("s", at(1)).has_value());
}

TEST(SemanticCache, ReplacingTheOnlyAnswerOfAScopeWorks) {
    Fixture f(options());
    f.cache->put("s", at(0), answer("old"));
    f.cache->put("s", at(0), answer("new"));
    EXPECT_EQ(f.cache->size(), 1u);
    EXPECT_EQ(f.cache->find("s", at(0))->content, "new");
}

TEST(SemanticCache, EvictingTheOnlyAnswerOfAScopeWhileStoringInItWorks) {
    Fixture f(options(0.9F, 1));
    f.cache->put("s", at(0), answer("one"));
    f.cache->put("s", at(2), answer("two"));
    EXPECT_EQ(f.cache->size(), 1u);
    EXPECT_FALSE(f.cache->find("s", at(0)).has_value());
    EXPECT_EQ(f.cache->find("s", at(2))->content, "two");
}

TEST(SemanticCache, IgnoresUnusableVectors) {
    Fixture f(options());
    const float nan = std::numeric_limits<float>::quiet_NaN();
    f.cache->put("s", {}, answer("x"));
    f.cache->put("s", {0, 0}, answer("x"));
    f.cache->put("s", {nan, 1}, answer("x"));
    EXPECT_EQ(f.cache->size(), 0u);
    f.cache->put("s", at(0), answer("a"));
    EXPECT_FALSE(f.cache->find("s", {}).has_value());
    EXPECT_FALSE(f.cache->find("s", {0, 0}).has_value());
    EXPECT_FALSE(f.cache->find("s", {nan, 1}).has_value());
}

TEST(SemanticCache, AVectorOfAnotherSizeIsIgnored) {
    Fixture f(options());
    f.cache->put("s", at(0), answer("a"));  // sets the size to 2
    f.cache->put("s", {1, 0, 0}, answer("b"));
    EXPECT_EQ(f.cache->size(), 1u);
    EXPECT_FALSE(f.cache->find("s", {1, 0, 0}).has_value());
}

TEST(SemanticCache, EmbedGivesTheVectorForText) {
    Fixture f(options());
    f.embedder->table["hello"] = {3, 4};
    auto v = f.cache->embed("hello");
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(*v, (Embedding{3, 4}));
}

TEST(SemanticCache, EmbedOfBlankTextDoesNotCallTheModel) {
    Fixture f(options());
    EXPECT_FALSE(f.cache->embed("").has_value());
    EXPECT_FALSE(f.cache->embed("  \n").has_value());
    EXPECT_EQ(f.embedder->calls, 0);
}

TEST(SemanticCache, AnUnusableVectorIsNotAFailure) {
    Fixture f(options());  // "unknown" is not in the table: the embedder gives an empty vector
    EXPECT_FALSE(f.cache->embed("unknown").has_value());
    f.embedder->table["zero"] = {0, 0};
    EXPECT_FALSE(f.cache->embed("zero").has_value());
    f.embedder->table["ok"] = {1, 0};
    EXPECT_TRUE(f.cache->embed("ok").has_value());  // no cooldown was started
    EXPECT_EQ(f.cache->stats().embed_errors, 0u);
}

TEST(SemanticCache, AFailingModelIsLeftAloneForTheCooldown) {
    Fixture f(options());
    f.embedder->table["q"] = {1, 0};
    f.embedder->failing = true;
    EXPECT_FALSE(f.cache->embed("q").has_value());
    EXPECT_EQ(f.embedder->calls, 1);

    f.embedder->failing = false;  // it is back, but we do not know yet
    f.advance(seconds(29));
    EXPECT_FALSE(f.cache->embed("q").has_value());
    EXPECT_EQ(f.embedder->calls, 1);  // not even called

    f.advance(seconds(1));
    EXPECT_TRUE(f.cache->embed("q").has_value());
    EXPECT_EQ(f.embedder->calls, 2);

    SemanticCacheStats s = f.cache->stats();
    EXPECT_EQ(s.embed_errors, 1u);
    EXPECT_EQ(s.embed_skipped, 1u);
}

TEST(SemanticCache, EmbedReportsWhyTheModelFailedButOnlyWhenItDid) {
    Fixture f(options());
    f.embedder->table["q"] = {1, 0};
    std::string problem = "leftover";
    EXPECT_TRUE(f.cache->embed("q", &problem).has_value());
    EXPECT_TRUE(problem.empty());  // cleared on success

    f.embedder->failing = true;
    f.advance(seconds(1));
    EXPECT_FALSE(f.cache->embed("q", &problem).has_value());
    EXPECT_EQ(problem, "model is down");

    EXPECT_FALSE(f.cache->embed("q", &problem).has_value());  // the cooldown: not a new failure
    EXPECT_TRUE(problem.empty());
    EXPECT_FALSE(f.cache->embed("   ", &problem).has_value());  // blank text: not a failure either
    EXPECT_TRUE(problem.empty());
}

TEST(SemanticCache, ACooldownStartsAgainIfTheModelStillFails) {
    Fixture f(options());
    f.embedder->failing = true;
    f.cache->embed("q");
    f.advance(seconds(31));
    f.cache->embed("q");  // tried again, failed again
    EXPECT_EQ(f.embedder->calls, 2);
    f.advance(seconds(10));
    f.cache->embed("q");
    EXPECT_EQ(f.embedder->calls, 2);  // in cooldown again
    EXPECT_EQ(f.cache->stats().embed_errors, 2u);
}

TEST(SemanticCache, CountsHitsAndMisses) {
    Fixture f(options());
    f.cache->put("s", at(0), answer("a"));
    f.cache->find("s", at(0));
    f.cache->find("s", at(0));
    f.cache->find("s", at(1.5));
    f.cache->find("other", at(0));
    SemanticCacheStats s = f.cache->stats();
    EXPECT_EQ(s.hits, 2u);
    EXPECT_EQ(s.misses, 2u);
}

TEST(SemanticCache, WorksWithTheHashingEmbedderEndToEnd) {
    SemanticCache cache(std::make_unique<HashingEmbedder>(), options(0.8F));
    auto q = cache.embed("What is the capital of France?");
    ASSERT_TRUE(q.has_value());
    cache.put("s", *q, answer("Paris"));

    auto same = cache.embed("what is the capital of france");
    ASSERT_TRUE(same.has_value());
    EXPECT_TRUE(cache.find("s", *same).has_value());

    auto other = cache.embed("How do I bake sourdough bread?");
    ASSERT_TRUE(other.has_value());
    EXPECT_FALSE(cache.find("s", *other).has_value());
    EXPECT_EQ(cache.embedder_name(), "hashing-256");
}

TEST(SemanticCache, RejectsBadSettings) {
    auto make = [](SemanticCacheOptions o, bool null_embedder = false) {
        std::unique_ptr<Embedder> e;
        if (!null_embedder) e = std::make_unique<HashingEmbedder>();
        return SemanticCache(std::move(e), o);
    };
    EXPECT_THROW(make(options(), true), std::invalid_argument);
    EXPECT_THROW(make(options(0.0F)), std::invalid_argument);
    EXPECT_THROW(make(options(1.01F)), std::invalid_argument);
    EXPECT_THROW(make(options(-0.5F)), std::invalid_argument);
    EXPECT_THROW(make(options(0.9F, 0)), std::invalid_argument);
    EXPECT_THROW(make(options(0.9F, 10, 0)), std::invalid_argument);
    SemanticCacheOptions o = options();
    o.error_cooldown = seconds(0);
    EXPECT_THROW(make(o), std::invalid_argument);
    EXPECT_NO_THROW(make(options(1.0F)));
}

TEST(SemanticCache, SafeToUseFromSeveralThreads) {
    SemanticCacheOptions o = options(0.95F, 50, 600);
    SemanticCache cache(std::make_unique<HashingEmbedder>(), o);
    std::atomic<int> hits{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 100; ++i) {
                const std::string text = "question number " + std::to_string((i + t) % 20) + " please";
                auto v = cache.embed(text);
                if (!v) continue;
                if (cache.find("s", *v)) ++hits;
                else cache.put("s", *v, answer(text));
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_GT(hits.load(), 0);
    EXPECT_LE(cache.size(), 50u);
}

// ---- the same cache on top of the HNSW index ---------------------------------------------------

namespace {
SemanticCacheOptions hnsw_options(float threshold = 0.9F, std::size_t capacity = 100, int ttl_s = 600) {
    SemanticCacheOptions o = options(threshold, capacity, ttl_s);
    o.index = SemanticIndexKind::Hnsw;
    return o;
}
}  // namespace

TEST(SemanticCacheHnsw, FindsSimilarAndRejectsFarQuestions) {
    Fixture f(hnsw_options(0.9F));
    f.cache->put("s", at(0), answer("Paris"));
    EXPECT_EQ(f.cache->find("s", at(0.2))->content, "Paris");
    EXPECT_FALSE(f.cache->find("s", at(0.5)).has_value());
    EXPECT_FALSE(f.cache->find("other", at(0)).has_value());
}

TEST(SemanticCacheHnsw, ExpiryEvictionAndReplacementStillWork) {
    Fixture f(hnsw_options(0.9F, 3, 600));
    f.cache->put("s", at(0), answer("1"));
    f.cache->put("s", at(1), answer("2"));
    f.cache->put("s", at(2), answer("3"));
    f.cache->put("s", at(3), answer("4"));  // evicts the oldest
    EXPECT_EQ(f.cache->size(), 3u);
    EXPECT_FALSE(f.cache->find("s", at(0)).has_value());
    EXPECT_TRUE(f.cache->find("s", at(1)).has_value());

    f.cache->put("s", at(3), answer("4 again"));  // replaces, does not add
    EXPECT_EQ(f.cache->size(), 3u);
    EXPECT_EQ(f.cache->find("s", at(3))->content, "4 again");

    f.advance(seconds(601));
    EXPECT_FALSE(f.cache->find("s", at(1)).has_value());
    f.cache->put("s", at(2), answer("fresh"));
    EXPECT_EQ(f.cache->size(), 1u);
}

TEST(SemanticCacheHnsw, ManyAnswersAreEachFoundByTheirOwnQuestion) {
    Fixture f(hnsw_options(0.999F, 1000, 600));
    for (int i = 0; i < 300; ++i) f.cache->put("s", at(i * 1.1), answer("a" + std::to_string(i)));
    int found = 0;
    for (int i = 0; i < 300; ++i) {
        auto hit = f.cache->find("s", at(i * 1.1));
        if (hit && hit->content == "a" + std::to_string(i)) ++found;
    }
    EXPECT_GE(found, 297);
}
