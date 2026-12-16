#pragma once
// Results of an evaluation run, the numbers worked out from them, and the report.
//
// A "target" is one thing being compared: a model name sent through a gateway.
// Every test case is sent to every target, which gives one Attempt each.

#include <cstddef>
#include <map>
#include <string>
#include <vector>

#include "llmgate/eval/dataset.h"
#include "llmgate/eval/scoring.h"

namespace llmgate::eval {

struct Attempt {
    std::string case_id;
    bool answered = false;     // got a 200 answer (an error response or no response is false)
    int http_status = 0;       // 0 = no HTTP response at all (could not connect, timed out)
    std::string error_code;    // the gateway's error code when not answered, for example "rate_limited"
    std::string provider;      // who answered, as reported by the gateway
    bool cached = false;       // the gateway served it from its cache (no model was called)
    std::string answer;
    double latency_ms = 0;
    long long tokens = 0;      // total tokens the provider reported (for a cached answer: of the original call)
    CaseScore score;           // only meaningful when answered

    bool passed() const { return answered && score.passed; }
};

struct TargetResult {
    std::string name;   // label for the report, for example "llama3.2:1b via ollama"
    std::string model;  // what was sent as "model"
    std::vector<Attempt> attempts;
};

struct TargetSummary {
    std::string name;
    std::string model;
    std::size_t total = 0;
    std::size_t answered = 0;
    std::size_t passed = 0;
    std::size_t errors = 0;   // total - answered
    std::size_t cached = 0;   // answers that came from the gateway's cache
    double pass_rate = 0;     // passed / total, from 0 to 1; errors count as failures
    double mean_ms = 0;       // latency numbers cover fresh answers only (not errors, not cache hits)
    double p50_ms = 0;
    double p95_ms = 0;
    long long tokens = 0;     // tokens actually spent: fresh answers only
    std::map<std::string, std::size_t> providers;  // answers per provider
};

// Nearest-rank percentile of `values` (pct from 0 to 100). 0 for an empty list.
double percentile(std::vector<double> values, double pct);

TargetSummary summarize(const TargetResult& target);

// A Markdown report: summary table, case-by-case table, failures, differences from the first target.
// It never contains answer text, so it is safe to commit or share.
std::string render_markdown(const Dataset& dataset, const std::vector<TargetResult>& targets);

// The same results as JSON, including the answers, for other tools.
std::string render_json(const Dataset& dataset, const std::vector<TargetResult>& targets);

}  // namespace llmgate::eval
