#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <random>
#include <thread>
#include <vector>

#include "llmgate/semantic/vector_index.h"

using namespace llmgate::semantic;

namespace {

// The unit vector at `degrees` in a 2-D plane: easy to reason about similarities.
Embedding angle(double degrees) {
    const double r = degrees * 3.14159265358979323846 / 180.0;
    return {static_cast<float>(std::cos(r)), static_cast<float>(std::sin(r))};
}

}  // namespace

TEST(BruteForceIndex, FindsTheNearestFirst) {
    BruteForceIndex index(2);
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
    EXPECT_GT(hits[0].score, hits[1].score);
    EXPECT_NEAR(hits[3].score, std::cos(170 * 3.14159265358979 / 180), 1e-5);
}

TEST(BruteForceIndex, ReturnsAtMostKHits) {
    BruteForceIndex index(2);
    for (int i = 0; i < 10; ++i) index.add(static_cast<std::uint64_t>(i), angle(i * 10));
    EXPECT_EQ(index.search(angle(0), 3).size(), 3u);
    EXPECT_EQ(index.search(angle(0), 100).size(), 10u);
    EXPECT_TRUE(index.search(angle(0), 0).empty());
}

TEST(BruteForceIndex, EmptyIndexFindsNothing) {
    BruteForceIndex index(2);
    EXPECT_TRUE(index.search(angle(0), 5).empty());
    EXPECT_EQ(index.size(), 0u);
}

TEST(BruteForceIndex, VectorLengthDoesNotMatter) {
    BruteForceIndex index(2);
    index.add(1, {100, 0});
    auto hits = index.search({0.001F, 0}, 1);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_NEAR(hits[0].score, 1.0F, 1e-6);
}

TEST(BruteForceIndex, TiesAreBrokenBySmallerId) {
    BruteForceIndex index(2);
    index.add(7, angle(0));
    index.add(3, angle(0));
    index.add(5, angle(0));
    auto hits = index.search(angle(0), 3);
    EXPECT_EQ(hits[0].id, 3u);
    EXPECT_EQ(hits[1].id, 5u);
    EXPECT_EQ(hits[2].id, 7u);
}

TEST(BruteForceIndex, AddingTheSameIdReplacesTheVector) {
    BruteForceIndex index(2);
    index.add(1, angle(0));
    index.add(1, angle(90));
    EXPECT_EQ(index.size(), 1u);
    auto hits = index.search(angle(90), 1);
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_NEAR(hits[0].score, 1.0F, 1e-6);
}

TEST(BruteForceIndex, RemoveTakesAVectorOut) {
    BruteForceIndex index(2);
    index.add(1, angle(0));
    index.add(2, angle(45));
    index.add(3, angle(90));
    EXPECT_TRUE(index.remove(1));
    EXPECT_FALSE(index.remove(1));
    EXPECT_FALSE(index.remove(99));
    EXPECT_EQ(index.size(), 2u);
    auto hits = index.search(angle(0), 5);
    ASSERT_EQ(hits.size(), 2u);
    EXPECT_EQ(hits[0].id, 2u);
    EXPECT_EQ(hits[1].id, 3u);
}

TEST(BruteForceIndex, RemovingTheLastAndTheOnlyVector) {
    BruteForceIndex index(2);
    index.add(1, angle(0));
    index.add(2, angle(90));
    EXPECT_TRUE(index.remove(2));  // the last slot
    EXPECT_EQ(index.search(angle(90), 5)[0].id, 1u);
    EXPECT_TRUE(index.remove(1));  // the only one
    EXPECT_EQ(index.size(), 0u);
    EXPECT_TRUE(index.search(angle(0), 5).empty());
    index.add(9, angle(10));  // usable again
    EXPECT_EQ(index.search(angle(10), 1)[0].id, 9u);
}

TEST(BruteForceIndex, RemoveKeepsEveryOtherVectorIntact) {
    BruteForceIndex index(2);
    for (int i = 0; i < 20; ++i) index.add(static_cast<std::uint64_t>(i), angle(i * 9));
    for (int i = 0; i < 20; i += 2) EXPECT_TRUE(index.remove(static_cast<std::uint64_t>(i)));
    EXPECT_EQ(index.size(), 10u);
    for (int i = 1; i < 20; i += 2) {  // each remaining vector is still found, by itself, first
        auto hits = index.search(angle(i * 9), 1);
        ASSERT_EQ(hits.size(), 1u);
        EXPECT_EQ(hits[0].id, static_cast<std::uint64_t>(i));
        EXPECT_NEAR(hits[0].score, 1.0F, 1e-5);
    }
}

TEST(BruteForceIndex, RejectsBadInput) {
    EXPECT_THROW(BruteForceIndex(0), std::invalid_argument);
    BruteForceIndex index(3);
    EXPECT_THROW(index.add(1, {1, 2}), std::invalid_argument);
    EXPECT_THROW(index.add(1, {0, 0, 0}), std::invalid_argument);
    EXPECT_THROW(index.search({1, 2}, 1), std::invalid_argument);
    EXPECT_EQ(index.size(), 0u);
}

TEST(BruteForceIndex, AZeroQueryFindsNothing) {
    BruteForceIndex index(2);
    index.add(1, angle(0));
    EXPECT_TRUE(index.search({0, 0}, 3).empty());
}

TEST(BruteForceIndex, MatchesASimpleReferenceOnRandomData) {
    constexpr std::size_t kDim = 16;
    std::mt19937 rng(7);
    std::normal_distribution<float> gauss(0.0F, 1.0F);
    BruteForceIndex index(kDim);
    std::vector<Embedding> all;
    for (std::uint64_t id = 0; id < 300; ++id) {
        Embedding v(kDim);
        for (float& x : v) x = gauss(rng);
        all.push_back(v);
        index.add(id, v);
    }
    for (int q = 0; q < 20; ++q) {
        Embedding query(kDim);
        for (float& x : query) x = gauss(rng);
        std::uint64_t best = 0;
        float best_score = -2;
        for (std::uint64_t id = 0; id < all.size(); ++id) {
            const float s = cosine_similarity(query, all[id]);
            if (s > best_score) {
                best_score = s;
                best = id;
            }
        }
        auto hits = index.search(query, 1);
        ASSERT_EQ(hits.size(), 1u);
        EXPECT_EQ(hits[0].id, best);
        EXPECT_NEAR(hits[0].score, best_score, 1e-5);
    }
}

TEST(BruteForceIndex, SafeToUseFromSeveralThreads) {
    BruteForceIndex index(2);
    for (std::uint64_t i = 0; i < 50; ++i) index.add(i, angle(static_cast<double>(i)));
    std::atomic<bool> stop{false};
    std::atomic<int> searches{0};

    std::vector<std::thread> readers;
    for (int t = 0; t < 3; ++t) {
        readers.emplace_back([&] {
            while (!stop) {
                auto hits = index.search(angle(10), 5);
                EXPECT_LE(hits.size(), 5u);
                for (std::size_t i = 1; i < hits.size(); ++i) EXPECT_GE(hits[i - 1].score, hits[i].score);
                ++searches;
            }
        });
    }
    std::thread writer([&] {
        for (std::uint64_t i = 100; i < 400; ++i) {
            index.add(i, angle(static_cast<double>(i % 90)));
            if (i % 3 == 0) index.remove(i - 50);
        }
    });
    writer.join();
    while (searches < 20) std::this_thread::yield();
    stop = true;
    for (auto& r : readers) r.join();
    EXPECT_GT(index.size(), 0u);
}
