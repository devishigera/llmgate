#include <gtest/gtest.h>

#include "llmgate/semantic/embedder.h"

using namespace llmgate::semantic;

namespace {

float similarity(const Embedder& e, const std::string& a, const std::string& b) {
    return cosine_similarity(e.embed(a), e.embed(b));
}

}  // namespace

TEST(HashingEmbedder, HasTheRequestedSizeAndName) {
    HashingEmbedder e(64);
    EXPECT_EQ(e.dimensions(), 64u);
    EXPECT_EQ(e.embed("hello world").size(), 64u);
    EXPECT_EQ(e.name(), "hashing-64");
    EXPECT_EQ(HashingEmbedder().dimensions(), 256u);
    EXPECT_THROW(HashingEmbedder(4), std::invalid_argument);
}

TEST(HashingEmbedder, ResultsHaveLengthOne) {
    HashingEmbedder e;
    EXPECT_NEAR(norm(e.embed("What is the capital of France?")), 1.0F, 1e-5);
}

TEST(HashingEmbedder, SameTextGivesTheSameVector) {
    HashingEmbedder e;
    EXPECT_EQ(e.embed("the same words"), e.embed("the same words"));
    EXPECT_EQ(e.embed("the same words"), HashingEmbedder().embed("the same words"));
}

TEST(HashingEmbedder, CapitalsPunctuationAndSpacingDoNotMatter) {
    HashingEmbedder e;
    EXPECT_NEAR(similarity(e, "What is the capital of France?", "what is the capital of france"), 1.0F, 1e-5);
    EXPECT_NEAR(similarity(e, "Hello,   world!!", "hello world"), 1.0F, 1e-5);
    EXPECT_NEAR(similarity(e, "line one\nline two", "line one line two"), 1.0F, 1e-5);
}

TEST(HashingEmbedder, SimilarTextsAreCloserThanUnrelatedOnes) {
    HashingEmbedder e;
    const float close = similarity(e, "What is the capital of France?", "Tell me the capital of France");
    const float far = similarity(e, "What is the capital of France?", "How do I bake sourdough bread at home");
    EXPECT_GT(close, 0.6F);
    EXPECT_LT(far, 0.3F);
    EXPECT_GT(close, far + 0.3F);
}

TEST(HashingEmbedder, WordOrderMattersALittle) {
    HashingEmbedder e;
    const float s = similarity(e, "dog bites man", "man bites dog");
    EXPECT_GT(s, 0.4F);   // same words
    EXPECT_LT(s, 0.99F);  // but different pairs of neighbours
}

TEST(HashingEmbedder, DoesNotUnderstandSynonyms) {
    HashingEmbedder e;
    EXPECT_LT(similarity(e, "buy a car", "purchase an automobile"), 0.3F);  // honest limit
}

TEST(HashingEmbedder, TextWithNoWordsGivesAZeroVector) {
    HashingEmbedder e;
    for (const char* text : {"", "   ", "?!.,", "\n\t"}) {
        Embedding v = e.embed(text);
        EXPECT_EQ(norm(v), 0.0F) << text;
    }
}

TEST(HashingEmbedder, WorksForOtherScripts) {
    HashingEmbedder e;
    EXPECT_NEAR(similarity(e, "नमस्ते दुनिया", "नमस्ते,  दुनिया!"), 1.0F, 1e-5);
    EXPECT_LT(similarity(e, "नमस्ते दुनिया", "bonjour le monde"), 0.3F);
    EXPECT_GT(norm(e.embed("नमस्ते")), 0.99F);
}

TEST(HashingEmbedder, RepeatedWordsDoNotDrownOtherWords) {
    HashingEmbedder e;
    EXPECT_GT(similarity(e, "paris paris paris paris paris capital", "paris capital"), 0.7F);  // repeats are damped (about 0.78)
}
