#include <gtest/gtest.h>

#include "llmgate/eval/scoring.h"

using namespace llmgate::eval;

namespace {

Check text_check(CheckType type, const std::string& text, bool ignore_case = false) {
    Check c;
    c.type = type;
    c.text = text;
    c.ignore_case = ignore_case;
    return c;
}

Check number_check(CheckType type, long long n) {
    Check c;
    c.type = type;
    c.number = n;
    return c;
}

bool ok(const Check& c, const std::string& answer) { return run_check(c, answer).passed; }

}  // namespace

TEST(Scoring, Contains) {
    EXPECT_TRUE(ok(text_check(CheckType::Contains, "Paris"), "It is Paris."));
    EXPECT_FALSE(ok(text_check(CheckType::Contains, "Paris"), "It is paris."));
    EXPECT_TRUE(ok(text_check(CheckType::Contains, "Paris", true), "It is PARIS."));
    EXPECT_FALSE(ok(text_check(CheckType::Contains, "Paris"), ""));
}

TEST(Scoring, NotContains) {
    EXPECT_TRUE(ok(text_check(CheckType::NotContains, "sorry"), "Here you go."));
    EXPECT_FALSE(ok(text_check(CheckType::NotContains, "sorry"), "I am sorry."));
    EXPECT_FALSE(ok(text_check(CheckType::NotContains, "sorry", true), "I am SORRY."));
}

TEST(Scoring, ContainsAny) {
    Check c;
    c.type = CheckType::ContainsAny;
    c.any = {"cat", "dog"};
    EXPECT_TRUE(ok(c, "a dog barked"));
    EXPECT_TRUE(ok(c, "a cat sat"));
    EXPECT_FALSE(ok(c, "a bird sang"));
    c.ignore_case = true;
    EXPECT_TRUE(ok(c, "A DOG"));
}

TEST(Scoring, EqualsIgnoresSurroundingWhitespaceOnly) {
    EXPECT_TRUE(ok(text_check(CheckType::Equals, "42"), "  42\n"));
    EXPECT_FALSE(ok(text_check(CheckType::Equals, "42"), "The answer is 42"));
    EXPECT_FALSE(ok(text_check(CheckType::Equals, "yes"), "Yes"));
    EXPECT_TRUE(ok(text_check(CheckType::Equals, "yes", true), "Yes"));
}

TEST(Scoring, StartsWith) {
    EXPECT_TRUE(ok(text_check(CheckType::StartsWith, "Paris"), "  Paris is the capital"));
    EXPECT_FALSE(ok(text_check(CheckType::StartsWith, "Paris"), "The capital is Paris"));
    EXPECT_TRUE(ok(text_check(CheckType::StartsWith, "paris", true), "PARIS!"));
}

TEST(Scoring, LengthChecksCountCharactersNotBytes) {
    EXPECT_EQ(utf8_length("abc"), 3u);
    EXPECT_EQ(utf8_length("नमस्ते"), 6u);
    EXPECT_EQ(utf8_length(""), 0u);
    EXPECT_TRUE(ok(number_check(CheckType::MaxChars, 6), "नमस्ते"));
    EXPECT_FALSE(ok(number_check(CheckType::MaxChars, 5), "नमस्ते"));
    EXPECT_TRUE(ok(number_check(CheckType::MinChars, 6), "नमस्ते"));
    EXPECT_FALSE(ok(number_check(CheckType::MinChars, 7), "नमस्ते"));
    EXPECT_TRUE(ok(number_check(CheckType::MinChars, 0), ""));
}

TEST(Scoring, IsJsonNeedsTheWholeAnswer) {
    Check c;
    c.type = CheckType::IsJson;
    EXPECT_TRUE(ok(c, R"({"a": 1})"));
    EXPECT_TRUE(ok(c, "  [1, 2, 3]\n"));
    EXPECT_FALSE(ok(c, "Here is the JSON: {\"a\": 1}"));
    EXPECT_FALSE(ok(c, "```json\n{\"a\": 1}\n```"));
    EXPECT_FALSE(ok(c, ""));
    EXPECT_FALSE(ok(c, "{ nope"));
}

TEST(Scoring, ExpectationsDescribeWhatWasRequired) {
    EXPECT_EQ(run_check(text_check(CheckType::Contains, "Paris"), "x").expectation, "contains \"Paris\"");
    EXPECT_EQ(run_check(text_check(CheckType::Contains, "Paris", true), "x").expectation,
              "contains \"Paris\" (ignoring case)");
    EXPECT_EQ(run_check(number_check(CheckType::MaxChars, 9), "x").expectation, "at most 9 characters");
    Check any;
    any.type = CheckType::ContainsAny;
    any.any = {"a", "b"};
    EXPECT_EQ(run_check(any, "x").expectation, "contains any of \"a\", \"b\"");
}

TEST(Scoring, ExpectationNeverContainsAnswerTextOrNewlines) {
    CheckResult r = run_check(text_check(CheckType::Contains, "line1\nline2"), "secret answer");
    EXPECT_EQ(r.expectation.find('\n'), std::string::npos);
    EXPECT_EQ(r.expectation.find("secret"), std::string::npos);
}

TEST(Scoring, CaseNeedsEveryCheckToPass) {
    TestCase tc;
    tc.checks = {text_check(CheckType::Contains, "Paris"), number_check(CheckType::MaxChars, 10)};
    CaseScore good = score_answer(tc, "Paris");
    EXPECT_TRUE(good.passed);
    ASSERT_EQ(good.checks.size(), 2u);

    CaseScore too_long = score_answer(tc, "Paris is a very large city");
    EXPECT_FALSE(too_long.passed);
    EXPECT_TRUE(too_long.checks[0].passed);
    EXPECT_FALSE(too_long.checks[1].passed);

    EXPECT_FALSE(score_answer(tc, "London calling, from afar").passed);
}

TEST(Scoring, AllChecksAreRunEvenAfterAFailure) {
    TestCase tc;
    tc.checks = {text_check(CheckType::Contains, "x"), text_check(CheckType::Contains, "y"),
                 text_check(CheckType::Contains, "z")};
    CaseScore s = score_answer(tc, "none of them");
    EXPECT_EQ(s.checks.size(), 3u);
    EXPECT_FALSE(s.passed);
}
