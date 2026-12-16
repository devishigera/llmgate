#include "llmgate/eval/report.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <sstream>

namespace llmgate::eval {

namespace {

std::string fixed(double value, int decimals) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*f", decimals, value);
    return buf;
}

std::string percent(double fraction) { return fixed(fraction * 100.0, 1) + "%"; }

// Inside a Markdown table cell a pipe would start a new column.
std::string cell(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '|') out += "\\|";
        else if (c == '\n' || c == '\r') out.push_back(' ');
        else out.push_back(c);
    }
    return out;
}

const Attempt* find_attempt(const TargetResult& target, const std::string& case_id) {
    for (const Attempt& a : target.attempts) {
        if (a.case_id == case_id) return &a;
    }
    return nullptr;
}

std::string outcome(const Attempt* a) {
    if (a == nullptr) return "-";
    if (a->passed()) return "PASS";
    if (a->answered) return "FAIL";
    if (a->http_status == 0) return "ERR";
    return "ERR " + std::to_string(a->http_status);
}

std::string why_failed(const Attempt& a) {
    if (!a.answered) {
        std::string s = "no answer: ";
        s += a.http_status == 0 ? "could not reach the gateway" : "HTTP " + std::to_string(a.http_status);
        if (!a.error_code.empty()) s += " " + a.error_code;
        return s;
    }
    std::string s;
    for (const CheckResult& c : a.score.checks) {
        if (c.passed) continue;
        if (!s.empty()) s += "; ";
        s += "expected " + c.expectation;
    }
    return s;
}

}  // namespace

double percentile(std::vector<double> values, double pct) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    const double clamped = std::min(100.0, std::max(0.0, pct));
    auto rank = static_cast<std::size_t>(std::ceil(clamped / 100.0 * static_cast<double>(values.size())));
    rank = std::min(values.size(), std::max<std::size_t>(1, rank));
    return values[rank - 1];
}

TargetSummary summarize(const TargetResult& target) {
    TargetSummary s;
    s.name = target.name;
    s.model = target.model;
    s.total = target.attempts.size();

    std::vector<double> latencies;
    double sum = 0;
    for (const Attempt& a : target.attempts) {
        if (!a.answered) continue;
        ++s.answered;
        if (a.score.passed) ++s.passed;
        if (!a.provider.empty()) ++s.providers[a.provider];
        if (a.cached) {
            ++s.cached;  // answered by the cache: no model call, so no honest latency or token cost
            continue;
        }
        s.tokens += a.tokens;
        latencies.push_back(a.latency_ms);
        sum += a.latency_ms;
    }
    s.errors = s.total - s.answered;
    s.pass_rate = s.total == 0 ? 0 : static_cast<double>(s.passed) / static_cast<double>(s.total);
    if (!latencies.empty()) s.mean_ms = sum / static_cast<double>(latencies.size());
    s.p50_ms = percentile(latencies, 50);
    s.p95_ms = percentile(latencies, 95);
    return s;
}

std::string render_markdown(const Dataset& dataset, const std::vector<TargetResult>& targets) {
    std::ostringstream out;
    out << "# Evaluation report: " << cell(dataset.name) << "\n\n";
    out << dataset.cases.size() << " test case(s), " << targets.size() << " target(s). "
        << "A case passes only if every check passes. A request that got no answer counts as a failure. "
        << "Latency and tokens count fresh answers only: answers served from the gateway's cache are "
        << "counted in the Cached column.\n\n";

    std::vector<TargetSummary> summaries;
    summaries.reserve(targets.size());
    for (const auto& t : targets) summaries.push_back(summarize(t));

    out << "## Summary\n\n";
    out << "| Target | Model | Passed | Pass rate | Errors | Cached | Mean ms | p50 ms | p95 ms | Tokens | Answered by |\n";
    out << "|---|---|---|---|---|---|---|---|---|---|---|\n";
    for (const TargetSummary& s : summaries) {
        std::string by;
        for (const auto& kv : s.providers) {
            if (!by.empty()) by += ", ";
            by += kv.first + " (" + std::to_string(kv.second) + ")";
        }
        out << "| " << cell(s.name) << " | " << cell(s.model) << " | " << s.passed << "/" << s.total << " | "
            << percent(s.pass_rate) << " | " << s.errors << " | " << s.cached << " | " << fixed(s.mean_ms, 0) << " | "
            << fixed(s.p50_ms, 0) << " | " << fixed(s.p95_ms, 0) << " | " << s.tokens << " | "
            << (by.empty() ? "-" : cell(by)) << " |\n";
    }

    out << "\n## Case by case\n\n| Case |";
    for (const auto& t : targets) out << " " << cell(t.name) << " |";
    out << "\n|---|";
    for (std::size_t i = 0; i < targets.size(); ++i) out << "---|";
    out << "\n";
    for (const TestCase& tc : dataset.cases) {
        out << "| `" << cell(tc.id) << "` |";
        for (const auto& t : targets) out << " " << outcome(find_attempt(t, tc.id)) << " |";
        out << "\n";
    }

    bool any_failure = false;
    for (const auto& t : targets) {
        for (const TestCase& tc : dataset.cases) {
            const Attempt* a = find_attempt(t, tc.id);
            if (a == nullptr || a->passed()) continue;
            if (!any_failure) out << "\n## Failures\n\n";
            any_failure = true;
            out << "- **" << cell(t.name) << "**, `" << cell(tc.id) << "`: " << cell(why_failed(*a)) << "\n";
        }
    }

    if (targets.size() >= 2) {
        bool any_difference = false;
        for (std::size_t i = 1; i < targets.size(); ++i) {
            for (const TestCase& tc : dataset.cases) {
                const Attempt* base = find_attempt(targets[0], tc.id);
                const Attempt* other = find_attempt(targets[i], tc.id);
                const bool base_ok = base != nullptr && base->passed();
                const bool other_ok = other != nullptr && other->passed();
                if (base_ok == other_ok) continue;
                if (!any_difference) {
                    out << "\n## Differences from the first target (" << cell(targets[0].name) << ")\n\n";
                }
                any_difference = true;
                out << "- `" << cell(tc.id) << "`: " << (base_ok ? "passes" : "fails") << " on "
                    << cell(targets[0].name) << ", " << (other_ok ? "passes" : "fails") << " on "
                    << cell(targets[i].name) << "\n";
            }
        }
        if (!any_difference) out << "\nAll targets agree on every case.\n";
    }
    return out.str();
}

std::string render_json(const Dataset& dataset, const std::vector<TargetResult>& targets) {
    using ojson = nlohmann::ordered_json;
    auto round3 = [](double v) { return std::round(v * 1000.0) / 1000.0; };

    ojson root = ojson::object();
    root["dataset"] = dataset.name;
    root["cases"] = dataset.cases.size();
    root["targets"] = ojson::array();
    for (const TargetResult& t : targets) {
        const TargetSummary s = summarize(t);
        ojson target = ojson::object();
        target["name"] = t.name;
        target["model"] = t.model;
        target["summary"] = {{"total", s.total},
                             {"answered", s.answered},
                             {"passed", s.passed},
                             {"errors", s.errors},
                             {"cached", s.cached},
                             {"pass_rate", round3(s.pass_rate)},
                             {"mean_ms", round3(s.mean_ms)},
                             {"p50_ms", round3(s.p50_ms)},
                             {"p95_ms", round3(s.p95_ms)},
                             {"tokens", s.tokens},
                             {"providers", s.providers}};
        target["results"] = ojson::array();
        for (const Attempt& a : t.attempts) {
            ojson r = ojson::object();
            r["case"] = a.case_id;
            r["answered"] = a.answered;
            r["http_status"] = a.http_status;
            r["error_code"] = a.error_code;
            r["provider"] = a.provider;
            r["cached"] = a.cached;
            r["passed"] = a.passed();
            r["latency_ms"] = round3(a.latency_ms);
            r["tokens"] = a.tokens;
            r["checks"] = ojson::array();
            for (const CheckResult& c : a.score.checks) {
                r["checks"].push_back({{"type", to_string(c.type)}, {"passed", c.passed},
                                       {"expectation", c.expectation}});
            }
            r["answer"] = a.answer;
            target["results"].push_back(std::move(r));
        }
        root["targets"].push_back(std::move(target));
    }
    return root.dump(2);
}

}  // namespace llmgate::eval
