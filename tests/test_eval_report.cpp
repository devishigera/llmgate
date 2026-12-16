#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include "llmgate/eval/report.h"

using namespace llmgate::eval;
using json = nlohmann::json;

namespace {

bool mentions(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

Dataset make_dataset() {
    Dataset ds;
    ds.name = "demo";
    for (const char* id : {"c1", "c2", "c3"}) {
        TestCase tc;
        tc.id = id;
        tc.prompt = "p";
        Check c;
        c.type = CheckType::Contains;
        c.text = "yes";
        tc.checks.push_back(c);
        ds.cases.push_back(tc);
    }
    return ds;
}

Attempt answer(const std::string& id, const std::string& text, double ms, long long tokens,
               const Dataset& ds, const std::string& provider = "mock") {
    Attempt a;
    a.case_id = id;
    a.answered = true;
    a.http_status = 200;
    a.provider = provider;
    a.answer = text;
    a.latency_ms = ms;
    a.tokens = tokens;
    for (const auto& tc : ds.cases) {
        if (tc.id == id) a.score = score_answer(tc, text);
    }
    return a;
}

Attempt failed(const std::string& id, int status, const std::string& code) {
    Attempt a;
    a.case_id = id;
    a.http_status = status;
    a.error_code = code;
    return a;
}

}  // namespace

TEST(Percentile, NearestRank) {
    std::vector<double> v = {50, 10, 40, 20, 30};
    EXPECT_EQ(percentile(v, 0), 10);
    EXPECT_EQ(percentile(v, 50), 30);
    EXPECT_EQ(percentile(v, 95), 50);
    EXPECT_EQ(percentile(v, 100), 50);
    EXPECT_EQ(percentile(v, 20), 10);
    EXPECT_EQ(percentile(v, 21), 20);
}

TEST(Percentile, EdgeCases) {
    EXPECT_EQ(percentile({}, 50), 0);
    EXPECT_EQ(percentile({7}, 95), 7);
    EXPECT_EQ(percentile({1, 2}, 500), 2);
    EXPECT_EQ(percentile({1, 2}, -5), 1);
}

TEST(Summary, CountsPassesFailuresAndErrors) {
    Dataset ds = make_dataset();
    TargetResult t;
    t.name = "A";
    t.model = "m";
    t.attempts = {answer("c1", "yes", 100, 10, ds), answer("c2", "no", 300, 20, ds, "other"),
                  failed("c3", 502, "provider_error")};
    TargetSummary s = summarize(t);
    EXPECT_EQ(s.total, 3u);
    EXPECT_EQ(s.answered, 2u);
    EXPECT_EQ(s.passed, 1u);
    EXPECT_EQ(s.errors, 1u);
    EXPECT_NEAR(s.pass_rate, 1.0 / 3.0, 1e-9);
    EXPECT_EQ(s.tokens, 30);
    EXPECT_DOUBLE_EQ(s.mean_ms, 200);
    EXPECT_EQ(s.providers.at("mock"), 1u);
    EXPECT_EQ(s.providers.at("other"), 1u);
}

TEST(Summary, LatencyIgnoresFailedRequests) {
    Dataset ds = make_dataset();
    TargetResult t;
    Attempt bad = failed("c2", 0, "");
    bad.latency_ms = 99999;
    t.attempts = {answer("c1", "yes", 10, 1, ds), bad};
    EXPECT_DOUBLE_EQ(summarize(t).p95_ms, 10);
}

TEST(Summary, CachedAnswersAreCountedButNotTimedOrCostedTwice) {
    Dataset ds = make_dataset();
    TargetResult t;
    Attempt fresh = answer("c1", "yes", 200, 10, ds);
    Attempt hit = answer("c2", "yes", 1, 10, ds);
    hit.cached = true;
    t.attempts = {fresh, hit};
    TargetSummary s = summarize(t);
    EXPECT_EQ(s.answered, 2u);
    EXPECT_EQ(s.passed, 2u);
    EXPECT_EQ(s.cached, 1u);
    EXPECT_EQ(s.tokens, 10);
    EXPECT_DOUBLE_EQ(s.mean_ms, 200);
    EXPECT_DOUBLE_EQ(s.p95_ms, 200);
    EXPECT_EQ(s.providers.at("mock"), 2u);
}

TEST(Summary, EmptyTargetIsAllZeros) {
    TargetSummary s = summarize(TargetResult{});
    EXPECT_EQ(s.total, 0u);
    EXPECT_EQ(s.pass_rate, 0);
    EXPECT_EQ(s.mean_ms, 0);
}

TEST(Markdown, ContainsSummaryCaseTableAndFailures) {
    Dataset ds = make_dataset();
    TargetResult a;
    a.name = "alpha";
    a.model = "m1";
    a.attempts = {answer("c1", "yes", 100, 10, ds), answer("c2", "no", 200, 10, ds),
                  failed("c3", 429, "rate_limited")};
    const std::string md = render_markdown(ds, {a});
    EXPECT_TRUE(mentions(md, "# Evaluation report: demo"));
    EXPECT_TRUE(mentions(md, "3 test case(s), 1 target(s)"));
    EXPECT_TRUE(mentions(md, "| alpha | m1 | 1/3 | 33.3% | 1 | 0 |"));
    EXPECT_TRUE(mentions(md, "| `c1` | PASS |"));
    EXPECT_TRUE(mentions(md, "| `c2` | FAIL |"));
    EXPECT_TRUE(mentions(md, "| `c3` | ERR 429 |"));
    EXPECT_TRUE(mentions(md, "## Failures"));
    EXPECT_TRUE(mentions(md, "`c2`: expected contains \"yes\""));
    EXPECT_TRUE(mentions(md, "`c3`: no answer: HTTP 429 rate_limited"));
    EXPECT_FALSE(mentions(md, "Differences"));  // one target: nothing to compare
}

TEST(Markdown, NeverContainsAnswerText) {
    Dataset ds = make_dataset();
    TargetResult a;
    a.name = "alpha";
    a.attempts = {answer("c1", "TOP-SECRET-ANSWER", 1, 1, ds)};
    EXPECT_FALSE(mentions(render_markdown(ds, {a}), "TOP-SECRET-ANSWER"));
}

TEST(Markdown, ComparesTargetsAgainstTheFirst) {
    Dataset ds = make_dataset();
    TargetResult a, b;
    a.name = "alpha";
    b.name = "beta";
    a.attempts = {answer("c1", "yes", 1, 1, ds), answer("c2", "yes", 1, 1, ds), answer("c3", "no", 1, 1, ds)};
    b.attempts = {answer("c1", "yes", 1, 1, ds), answer("c2", "no", 1, 1, ds), answer("c3", "yes", 1, 1, ds)};
    const std::string md = render_markdown(ds, {a, b});
    EXPECT_TRUE(mentions(md, "## Differences from the first target (alpha)"));
    EXPECT_TRUE(mentions(md, "`c2`: passes on alpha, fails on beta"));
    EXPECT_TRUE(mentions(md, "`c3`: fails on alpha, passes on beta"));
    EXPECT_FALSE(mentions(md, "`c1`: passes on"));
}

TEST(Markdown, SaysWhenTargetsAgree) {
    Dataset ds = make_dataset();
    TargetResult a, b;
    a.name = "alpha";
    b.name = "beta";
    for (const char* id : {"c1", "c2", "c3"}) {
        a.attempts.push_back(answer(id, "yes", 1, 1, ds));
        b.attempts.push_back(answer(id, "yes", 1, 1, ds));
    }
    const std::string md = render_markdown(ds, {a, b});
    EXPECT_TRUE(mentions(md, "All targets agree on every case."));
    EXPECT_FALSE(mentions(md, "## Failures"));
}

TEST(Markdown, PipesInNamesDoNotBreakTables) {
    Dataset ds = make_dataset();
    TargetResult a;
    a.name = "a|b";
    EXPECT_TRUE(mentions(render_markdown(ds, {a}), "a\\|b"));
}

TEST(Markdown, MissingAttemptShowsADash) {
    Dataset ds = make_dataset();
    TargetResult a;
    a.name = "alpha";
    a.attempts = {answer("c1", "yes", 1, 1, ds)};
    EXPECT_TRUE(mentions(render_markdown(ds, {a}), "| `c2` | - |"));
}

TEST(Json, HasSummaryAndPerCaseResultsIncludingAnswers) {
    Dataset ds = make_dataset();
    TargetResult a;
    a.name = "alpha";
    a.model = "m1";
    a.attempts = {answer("c1", "yes please", 12.3456, 7, ds), failed("c2", 502, "provider_error")};
    json j = json::parse(render_json(ds, {a}));
    EXPECT_EQ(j["dataset"], "demo");
    EXPECT_EQ(j["cases"], 3);
    const json& t = j["targets"][0];
    EXPECT_EQ(t["name"], "alpha");
    EXPECT_EQ(t["summary"]["total"], 2);
    EXPECT_EQ(t["summary"]["passed"], 1);
    EXPECT_EQ(t["summary"]["errors"], 1);
    EXPECT_EQ(t["summary"]["cached"], 0);
    EXPECT_EQ(t["results"][0]["cached"], false);
    EXPECT_EQ(t["summary"]["pass_rate"], 0.5);
    EXPECT_EQ(t["summary"]["providers"]["mock"], 1);
    EXPECT_EQ(t["results"][0]["case"], "c1");
    EXPECT_EQ(t["results"][0]["passed"], true);
    EXPECT_EQ(t["results"][0]["latency_ms"], 12.346);
    EXPECT_EQ(t["results"][0]["answer"], "yes please");
    EXPECT_EQ(t["results"][0]["checks"][0]["type"], "contains");
    EXPECT_EQ(t["results"][1]["passed"], false);
    EXPECT_EQ(t["results"][1]["error_code"], "provider_error");
}
