#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <random>
#include <set>
#include <thread>
#include <vector>

#include "llmgate/semantic/hnsw_index.h"

using namespace llmgate::semantic;

namespace {

Embedding angle(double degrees) {
    const double r = degrees * 3.14159265358979323846 / 180.0;
    return {static_cast<float>(std::cos(r)), static_cast<float>(std::sin(r))};
}

// Vectors in `dims` dimensions that look like text embeddings: grouped into clusters and spread over a
// few directions only (random points in a small hidden space, mapped up by a fixed matrix, plus a
// little noise). The matrix and cluster centres are the same for every call, so data and queries
// made with different `seed`s belong together. (Pure noise in many dimensions makes all vectors
// nearly equally far apart, which no approximate index can search well.)
std::vector<Embedding> clustered(std::size_t count, std::size_t dims, unsigned seed, std::size_t clusters = 20) {
    constexpr std::size_t hidden = 12;
    std::mt19937 fixed(99);
    std::normal_distribution<float> normal(0.0F, 1.0F);
    std::vector<Embedding> spread(hidden, Embedding(dims));
    for (auto& row : spread) {
        for (auto& x : row) x = normal(fixed);
    }
    std::vector<Embedding> centers(clusters, Embedding(hidden));
    for (auto& c : centers) {
        for (auto& x : c) x = 2.0F * normal(fixed);
    }

    std::mt19937 rng(seed);
    std::vector<Embedding> out(count, Embedding(dims, 0.0F));
    for (std::size_t i = 0; i < count; ++i) {
        const Embedding& c = centers[i % clusters];
        for (std::size_t h = 0; h < hidden; ++h) {
            const float z = c[h] + normal(rng);
            for (std::size_t d = 0; d < dims; ++d) out[i][d] += z * spread[h][d];
        }
        for (std::size_t d = 0; d < dims; ++d) out[i][d] += 0.1F * normal(rng);
    }
    return out;
}

// The fraction of the true top-k (from brute force) that `index` also returned.
double recall(const VectorIndex& index, const VectorIndex& truth, const std::vector<Embedding>& queries,
              std::size_t k) {
    std::size_t found = 0;
    std::size_t wanted = 0;
    for (const auto& q : queries) {
        std::set<std::uint64_t> want;
        for (const auto& h : truth.search(q, k)) want.insert(h.id);
        for (const auto& h : index.search(q, k)) found += want.count(h.id);
        wanted += want.size();
    }
    return wanted == 0 ? 1.0 : static_cast<double>(found) / static_cast<double>(wanted);
}

}  // namespace

// ---- the same behaviour as BruteForceIndex on small inputs ---------------------------------

TEST(HnswIndex, FindsTheNearestFirst) {
    HnswIndex index(2);
    index.add(1, angle(0));
    index.add(2, angle(30));
    index.add(3, angle(90));
    index.add(4, angle(180));
    auto hits = index.search(angle(10), 4);
    ASSERT_EQ(hits.size(), 4u);
    EXPECT_EQ(hits[0].id, 1u);
    EXPECT_EQ(hits[1].id, 2u);
    EXPECT_EQ(hits[2].id, 3u);
    EXPECT_EQ(hits[3].id, 4u);
    EXPECT_NEAR(hits[0].score, std::cos(10 * 3.14159265358979 / 180), 1e-5);
}

TEST(HnswIndex, ReturnsAtMostKHits) {
    HnswIndex index(2);
    for (int i = 0; i < 10; ++i) index.add(static_cast<std::uint64_t>(i), angle(i * 10));
    EXPECT_EQ(index.search(angle(0), 3).size(), 3u);
    EXPECT_EQ(index.search(angle(0), 100).size(), 10u);
    EXPECT_TRUE(index.search(angle(0), 0).empty());
}

TEST(HnswIndex, EmptyIndexFindsNothing) {
    HnswIndex index(2);
    EXPECT_TRUE(index.search(angle(0), 5).empty());
    EXPECT_EQ(index.size(), 0u);
}

TEST(HnswIndex, VectorLengthDoesNotMatter) {
    HnswIndex index(2);
    index.add(1, {100, 0});
    auto hits = index.search({0.001F, 0}, 1);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_NEAR(hits[0].score, 1.0F, 1e-6);
}

TEST(HnswIndex, RejectsBadVectorsAndQueries) {
    HnswIndex index(3);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    EXPECT_THROW(index.add(1, {1, 0}), std::invalid_argument);
    EXPECT_THROW(index.add(1, {0, 0, 0}), std::invalid_argument);
    EXPECT_THROW(index.add(1, {1, nan, 0}), std::invalid_argument);
    EXPECT_EQ(index.size(), 0u);
    index.add(1, {1, 0, 0});
    EXPECT_THROW(index.search({1, 0}, 1), std::invalid_argument);
    EXPECT_TRUE(index.search({0, 0, 0}, 1).empty());
}

TEST(HnswIndex, AddingAnIdAgainReplacesIt) {
    HnswIndex index(2);
    index.add(7, angle(0));
    index.add(8, angle(90));
    index.add(7, angle(180));
    EXPECT_EQ(index.size(), 2u);
    auto hits = index.search(angle(180), 1);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].id, 7u);
    EXPECT_NEAR(hits[0].score, 1.0F, 1e-5);
    // the old position of 7 is gone
    for (const auto& h : index.search(angle(0), 5)) {
        if (h.id == 7) EXPECT_NEAR(h.score, -1.0F, 1e-5);
    }
}

TEST(HnswIndex, RemoveWorks) {
    HnswIndex index(2);
    index.add(1, angle(0));
    index.add(2, angle(10));
    EXPECT_TRUE(index.remove(1));
    EXPECT_FALSE(index.remove(1));
    EXPECT_FALSE(index.remove(99));
    EXPECT_EQ(index.size(), 1u);
    auto hits = index.search(angle(0), 5);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].id, 2u);
}

TEST(HnswIndex, RemovingEverythingEmptiesItAndItCanBeUsedAgain) {
    HnswIndex index(2);
    for (int i = 0; i < 20; ++i) index.add(static_cast<std::uint64_t>(i), angle(i * 7));
    for (int i = 0; i < 20; ++i) EXPECT_TRUE(index.remove(static_cast<std::uint64_t>(i)));
    EXPECT_EQ(index.size(), 0u);
    EXPECT_EQ(index.leftovers(), 0u);
    EXPECT_TRUE(index.search(angle(0), 3).empty());
    index.add(100, angle(45));
    auto hits = index.search(angle(40), 3);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].id, 100u);
}

TEST(HnswIndex, IdenticalVectorsAreAllReturnedWithTheSmallerIdsFirst) {
    HnswIndex index(4);
    for (std::uint64_t id = 1; id <= 30; ++id) index.add(id, {1, 2, 3, 4});
    auto hits = index.search({1, 2, 3, 4}, 10);
    ASSERT_EQ(hits.size(), 10u);
    std::set<std::uint64_t> ids;
    for (const auto& h : hits) ids.insert(h.id);
    EXPECT_EQ(ids.size(), 10u);  // no id twice
    for (std::size_t i = 1; i < hits.size(); ++i) EXPECT_LT(hits[i - 1].id, hits[i].id);
}

// ---- agreement with the exact answer --------------------------------------------------------

TEST(HnswIndex, ASmallIndexGivesTheExactAnswer) {
    auto vectors = clustered(40, 16, 1);
    HnswIndex hnsw(16);
    BruteForceIndex exact(16);
    for (std::size_t i = 0; i < vectors.size(); ++i) {
        hnsw.add(i, vectors[i]);
        exact.add(i, vectors[i]);
    }
    for (const auto& q : clustered(30, 16, 2)) {
        auto a = hnsw.search(q, 5);
        auto b = exact.search(q, 5);
        ASSERT_EQ(a.size(), b.size());
        for (std::size_t i = 0; i < a.size(); ++i) EXPECT_EQ(a[i].id, b[i].id);
    }
}

TEST(HnswIndex, FindsMostOfTheTrueNeighboursInALargerIndex) {
    const std::size_t dims = 32;
    auto vectors = clustered(3000, dims, 3);
    HnswIndex hnsw(dims);
    BruteForceIndex exact(dims);
    for (std::size_t i = 0; i < vectors.size(); ++i) {
        hnsw.add(i, vectors[i]);
        exact.add(i, vectors[i]);
    }
    auto queries = clustered(100, dims, 4);
    EXPECT_GE(recall(hnsw, exact, queries, 10), 0.95);
    // and the single best match, which is what the semantic cache uses
    EXPECT_GE(recall(hnsw, exact, queries, 1), 0.95);
}

TEST(HnswIndex, LookingAtMoreCandidatesNeverFindsLess) {
    const std::size_t dims = 32;
    auto vectors = clustered(2000, dims, 5);
    BruteForceIndex exact(dims);
    HnswOptions narrow;
    narrow.ef_search = 10;
    HnswOptions wide;
    wide.ef_search = 200;
    HnswIndex a(dims, narrow);
    HnswIndex b(dims, wide);
    for (std::size_t i = 0; i < vectors.size(); ++i) {
        a.add(i, vectors[i]);
        b.add(i, vectors[i]);
        exact.add(i, vectors[i]);
    }
    auto queries = clustered(100, dims, 6);
    EXPECT_GE(recall(b, exact, queries, 10), recall(a, exact, queries, 10));
    EXPECT_GE(recall(b, exact, queries, 10), 0.98);
}

TEST(HnswIndex, TheSameSeedAndInputGiveTheSameAnswers) {
    auto vectors = clustered(500, 16, 7);
    HnswIndex a(16);
    HnswIndex b(16);
    for (std::size_t i = 0; i < vectors.size(); ++i) {
        a.add(i, vectors[i]);
        b.add(i, vectors[i]);
    }
    for (const auto& q : clustered(20, 16, 8)) {
        auto x = a.search(q, 5);
        auto y = b.search(q, 5);
        ASSERT_EQ(x.size(), y.size());
        for (std::size_t i = 0; i < x.size(); ++i) EXPECT_EQ(x[i].id, y[i].id);
    }
}

// ---- removal ---------------------------------------------------------------------------------

TEST(HnswIndex, RemovedVectorsAreNeverReturnedAndTheRestStillFound) {
    const std::size_t dims = 32;
    auto vectors = clustered(1500, dims, 9);
    HnswIndex hnsw(dims);
    BruteForceIndex exact(dims);
    for (std::size_t i = 0; i < vectors.size(); ++i) {
        hnsw.add(i, vectors[i]);
        exact.add(i, vectors[i]);
    }
    std::set<std::uint64_t> removed;
    for (std::uint64_t id = 0; id < 1500; ++id) {
        if (id % 3 != 0) {  // remove two thirds
            EXPECT_TRUE(hnsw.remove(id));
            EXPECT_TRUE(exact.remove(id));
            removed.insert(id);
        }
    }
    EXPECT_EQ(hnsw.size(), 500u);
    auto queries = clustered(80, dims, 10);
    for (const auto& q : queries) {
        for (const auto& h : hnsw.search(q, 10)) EXPECT_EQ(removed.count(h.id), 0u);
    }
    EXPECT_GE(recall(hnsw, exact, queries, 10), 0.93);
}

TEST(HnswIndex, ChurnKeepsTheLeftoversInCheck) {
    // Like the cache: a window of 200 live vectors while thousands pass through.
    const std::size_t dims = 16;
    auto vectors = clustered(4000, dims, 11);
    HnswIndex hnsw(dims);
    BruteForceIndex exact(dims);
    for (std::size_t i = 0; i < vectors.size(); ++i) {
        hnsw.add(i, vectors[i]);
        exact.add(i, vectors[i]);
        if (i >= 200) {
            hnsw.remove(i - 200);
            exact.remove(i - 200);
        }
        ASSERT_LE(hnsw.leftovers(), hnsw.size() + 32) << "at " << i;
    }
    EXPECT_EQ(hnsw.size(), 200u);
    EXPECT_GE(recall(hnsw, exact, clustered(60, dims, 12), 5), 0.93);
}

// ---- settings and threads -------------------------------------------------------------------

TEST(HnswIndex, RejectsBadSettings) {
    EXPECT_THROW(HnswIndex(0), std::invalid_argument);
    HnswOptions o;
    o.m = 1;
    EXPECT_THROW(HnswIndex(4, o), std::invalid_argument);
    o.m = 65;
    EXPECT_THROW(HnswIndex(4, o), std::invalid_argument);
    o.m = 16;
    o.ef_construction = 8;
    EXPECT_THROW(HnswIndex(4, o), std::invalid_argument);
    o.ef_construction = 100;
    o.ef_search = 0;
    EXPECT_THROW(HnswIndex(4, o), std::invalid_argument);
    o.ef_search = 1;
    EXPECT_NO_THROW(HnswIndex(4, o));
}

TEST(HnswIndex, WorksThroughTheVectorIndexInterface) {
    std::unique_ptr<VectorIndex> index = std::make_unique<HnswIndex>(2);
    index->add(1, angle(0));
    EXPECT_EQ(index->search(angle(5), 1).front().id, 1u);
    EXPECT_TRUE(index->remove(1));
}

TEST(HnswIndex, SafeToUseFromSeveralThreads) {
    const std::size_t dims = 16;
    auto vectors = clustered(800, dims, 13);
    HnswIndex index(dims);
    std::atomic<int> answered{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 2; ++t) {  // two writers on separate id ranges
        threads.emplace_back([&, t] {
            for (std::size_t i = 0; i < 400; ++i) {
                const auto id = static_cast<std::uint64_t>(t) * 1000 + i;
                index.add(id, vectors[static_cast<std::size_t>(t) * 400 + i]);
                if (i % 5 == 4) index.remove(id - 2);
            }
        });
    }
    for (int t = 0; t < 3; ++t) {  // three readers
        threads.emplace_back([&, t] {
            for (std::size_t i = 0; i < 300; ++i) {
                auto hits = index.search(vectors[(i * 7 + static_cast<std::size_t>(t)) % vectors.size()], 5);
                for (std::size_t j = 1; j < hits.size(); ++j) EXPECT_GE(hits[j - 1].score, hits[j].score);
                ++answered;
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(answered.load(), 900);
    EXPECT_GT(index.size(), 0u);
}
