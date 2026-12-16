#include <gtest/gtest.h>

#include <cmath>
#include <limits>

#include "llmgate/semantic/vector.h"

using namespace llmgate::semantic;

TEST(Vector, DotAndNorm) {
    EXPECT_FLOAT_EQ(dot({1, 2, 3}, {4, 5, 6}), 32);
    EXPECT_FLOAT_EQ(norm({3, 4}), 5);
    EXPECT_FLOAT_EQ(norm({0, 0}), 0);
}

TEST(Vector, DifferentSizesThrow) {
    EXPECT_THROW(dot({1, 2}, {1, 2, 3}), std::invalid_argument);
    EXPECT_THROW(cosine_similarity({1}, {1, 2}), std::invalid_argument);
}

TEST(Vector, NormalizeGivesLengthOne) {
    Embedding v = {3, 4};
    ASSERT_TRUE(normalize(v));
    EXPECT_FLOAT_EQ(v[0], 0.6F);
    EXPECT_FLOAT_EQ(v[1], 0.8F);
    EXPECT_NEAR(norm(v), 1.0F, 1e-6);
}

TEST(Vector, NormalizeRefusesUselessVectors) {
    Embedding zeros = {0, 0, 0};
    EXPECT_FALSE(normalize(zeros));
    EXPECT_EQ(zeros, (Embedding{0, 0, 0}));  // unchanged

    Embedding empty;
    EXPECT_FALSE(normalize(empty));

    Embedding nan = {1, std::numeric_limits<float>::quiet_NaN()};
    EXPECT_FALSE(normalize(nan));

    Embedding inf = {1, std::numeric_limits<float>::infinity()};
    EXPECT_FALSE(normalize(inf));
}

TEST(Vector, CosineSimilarity) {
    EXPECT_NEAR(cosine_similarity({1, 0}, {1, 0}), 1.0F, 1e-6);
    EXPECT_NEAR(cosine_similarity({1, 0}, {0, 1}), 0.0F, 1e-6);
    EXPECT_NEAR(cosine_similarity({1, 0}, {-1, 0}), -1.0F, 1e-6);
    EXPECT_NEAR(cosine_similarity({1, 1}, {1, 0}), std::sqrt(0.5F), 1e-6);
}

TEST(Vector, CosineIgnoresLength) {
    EXPECT_NEAR(cosine_similarity({1, 2, 3}, {10, 20, 30}), 1.0F, 1e-6);
}

TEST(Vector, CosineWithAZeroVectorIsZero) {
    EXPECT_EQ(cosine_similarity({0, 0}, {1, 1}), 0);
    EXPECT_EQ(cosine_similarity({1, 1}, {0, 0}), 0);
}
