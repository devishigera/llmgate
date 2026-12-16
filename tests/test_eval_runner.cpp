#include <gtest/gtest.h>

#include <vector>

#include "llmgate/eval/runner.h"

using namespace llmgate::eval;

namespace {

TestCase make_case(const std::string& id, const std::string& must_contain,
                   std::vector<std::string> tags = {}) {
    TestCase tc;
    tc.id = id;
    tc.prompt = "prompt for " + id;
    tc.tags = std::move(tags);
    Check c;
    c.type = CheckType::Contains;
    c.text = must_contain;
    tc.checks.push_back(c);
    return tc;
}

Dataset make_dataset() {
    Dataset ds;
    ds.name = "d";
    ds.cases = {make_case("a", "yes", {"x"}), make_case("b", "yes", {"y"}), make_case("c", "yes", {"x", "y"})};
    return ds;
}

SendResult ok(const std::string& text) {
    SendResult r;
    r.answered = true;
    r.http_status = 200;
    r.provider = "p";
    r.content = text;
    r.tokens = 5;
    r.latency_ms = 10;
    return r;
}

}  // namespace

TEST(Runner, SendsEveryCaseAndScoresTheAnswers) {
    std::vector<std::string> seen_models, seen_prompts;
    Sender send = [&](const std::string& model, const TestCase& tc) {
        seen_models.push_back(model);
        seen_prompts.push_back(tc.prompt);
        return ok(tc.id == "b" ? "no" : "yes indeed");
    };
    TargetResult r = run_target(make_dataset(), "label", "model-1", send);
    EXPECT_EQ(r.name, "label");
    EXPECT_EQ(r.model, "model-1");
    ASSERT_EQ(r.attempts.size(), 3u);
    EXPECT_EQ(seen_models, (std::vector<std::string>{"model-1", "model-1", "model-1"}));
    EXPECT_EQ(seen_prompts[1], "prompt for b");
    EXPECT_TRUE(r.attempts[0].passed());
    EXPECT_FALSE(r.attempts[1].passed());
    EXPECT_TRUE(r.attempts[1].answered);
    EXPECT_TRUE(r.attempts[2].passed());
    EXPECT_EQ(r.attempts[0].case_id, "a");
    EXPECT_EQ(r.attempts[0].answer, "yes indeed");
    EXPECT_EQ(r.attempts[0].provider, "p");
    EXPECT_EQ(r.attempts[0].tokens, 5);
    EXPECT_EQ(r.attempts[0].latency_ms, 10);
}

TEST(Runner, FailedRequestsAreRecordedNotScored) {
    Sender send = [](const std::string&, const TestCase&) {
        SendResult r;
        r.http_status = 502;
        r.error_code = "provider_error";
        return r;
    };
    TargetResult r = run_target(make_dataset(), "t", "m", send);
    ASSERT_EQ(r.attempts.size(), 3u);
    for (const Attempt& a : r.attempts) {
        EXPECT_FALSE(a.answered);
        EXPECT_FALSE(a.passed());
        EXPECT_EQ(a.http_status, 502);
        EXPECT_EQ(a.error_code, "provider_error");
        EXPECT_TRUE(a.score.checks.empty());
        EXPECT_TRUE(a.answer.empty());
    }
}

TEST(Runner, CachedFlagIsKept) {
    Sender send = [](const std::string&, const TestCase&) {
        SendResult r = ok("yes");
        r.cached = true;
        return r;
    };
    EXPECT_TRUE(run_target(make_dataset(), "t", "m", send).attempts[0].cached);
}

TEST(Runner, ReportsProgressAfterEveryCase) {
    std::vector<std::size_t> dones;
    std::vector<std::string> ids;
    Sender send = [](const std::string&, const TestCase&) { return ok("yes"); };
    run_target(make_dataset(), "t", "m", send, [&](std::size_t done, std::size_t total, const Attempt& a) {
        dones.push_back(done);
        ids.push_back(a.case_id);
        EXPECT_EQ(total, 3u);
    });
    EXPECT_EQ(dones, (std::vector<std::size_t>{1, 2, 3}));
    EXPECT_EQ(ids, (std::vector<std::string>{"a", "b", "c"}));
}

TEST(Runner, FilterByTagsKeepsCasesWithAnyOfTheTags) {
    Dataset ds = make_dataset();
    EXPECT_EQ(filter_by_tags(ds, {}).cases.size(), 3u);
    Dataset x = filter_by_tags(ds, {"x"});
    ASSERT_EQ(x.cases.size(), 2u);
    EXPECT_EQ(x.cases[0].id, "a");
    EXPECT_EQ(x.cases[1].id, "c");
    EXPECT_EQ(x.name, "d");
    EXPECT_EQ(filter_by_tags(ds, {"x", "y"}).cases.size(), 3u);
    EXPECT_TRUE(filter_by_tags(ds, {"nothing"}).cases.empty());
}
