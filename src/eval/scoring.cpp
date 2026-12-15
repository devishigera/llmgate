#include "llmgate/eval/scoring.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>

namespace llmgate::eval {

namespace {

std::string lowered(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trimmed(const std::string& s) {
    const char* space = " \t\r\n";
    const std::size_t b = s.find_first_not_of(space);
    if (b == std::string::npos) return "";
    return s.substr(b, s.find_last_not_of(space) - b + 1);
}

// Prepares both sides for comparison.
std::string prepare(const std::string& s, bool ignore_case) { return ignore_case ? lowered(s) : s; }

bool has(const std::string& haystack, const std::string& needle, bool ignore_case) {
    return prepare(haystack, ignore_case).find(prepare(needle, ignore_case)) != std::string::npos;
}

// One line, so a report table never breaks.
std::string quoted(const std::string& s) {
    std::string out = "\"";
    for (char c : s) out.push_back(c == '\n' || c == '\r' ? ' ' : c);
    out.push_back('"');
    return out;
}

}  // namespace

std::size_t utf8_length(const std::string& text) {
    std::size_t n = 0;
    for (unsigned char c : text) {
        if ((c & 0xC0) != 0x80) ++n;  // count every byte that is not a continuation byte
    }
    return n;
}

CheckResult run_check(const Check& check, const std::string& answer) {
    CheckResult r;
    r.type = check.type;
    switch (check.type) {
        case CheckType::Contains:
            r.passed = has(answer, check.text, check.ignore_case);
            r.expectation = "contains " + quoted(check.text);
            break;
        case CheckType::NotContains:
            r.passed = !has(answer, check.text, check.ignore_case);
            r.expectation = "does not contain " + quoted(check.text);
            break;
        case CheckType::ContainsAny: {
            r.expectation = "contains any of ";
            for (std::size_t i = 0; i < check.any.size(); ++i) {
                if (has(answer, check.any[i], check.ignore_case)) r.passed = true;
                r.expectation += (i == 0 ? "" : ", ") + quoted(check.any[i]);
            }
            break;
        }
        case CheckType::Equals:
            r.passed = prepare(trimmed(answer), check.ignore_case) == prepare(trimmed(check.text), check.ignore_case);
            r.expectation = "equals " + quoted(check.text);
            break;
        case CheckType::StartsWith:
            r.passed = prepare(trimmed(answer), check.ignore_case).rfind(prepare(check.text, check.ignore_case), 0) == 0;
            r.expectation = "starts with " + quoted(check.text);
            break;
        case CheckType::MinChars:
            r.passed = static_cast<long long>(utf8_length(answer)) >= check.number;
            r.expectation = "at least " + std::to_string(check.number) + " characters";
            break;
        case CheckType::MaxChars:
            r.passed = static_cast<long long>(utf8_length(answer)) <= check.number;
            r.expectation = "at most " + std::to_string(check.number) + " characters";
            break;
        case CheckType::IsJson:
            r.passed = !nlohmann::json::parse(trimmed(answer), nullptr, /*allow_exceptions=*/false).is_discarded();
            r.expectation = "is valid JSON";
            break;
    }
    if (check.ignore_case && check.type != CheckType::MinChars && check.type != CheckType::MaxChars &&
        check.type != CheckType::IsJson) {
        r.expectation += " (ignoring case)";
    }
    return r;
}

CaseScore score_answer(const TestCase& test_case, const std::string& answer) {
    CaseScore s;
    s.passed = true;
    for (const Check& c : test_case.checks) {
        s.checks.push_back(run_check(c, answer));
        if (!s.checks.back().passed) s.passed = false;
    }
    return s;
}

}  // namespace llmgate::eval
