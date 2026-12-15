#pragma once
// Scoring: does an answer pass the checks of a test case? Pure functions, no I/O.

#include <cstddef>
#include <string>
#include <vector>

#include "llmgate/eval/dataset.h"

namespace llmgate::eval {

struct CheckResult {
    CheckType type = CheckType::Contains;
    bool passed = false;
    std::string expectation;  // what was required, for example: contains "Paris"
};

struct CaseScore {
    bool passed = false;  // true only if EVERY check passed
    std::vector<CheckResult> checks;
};

CheckResult run_check(const Check& check, const std::string& answer);
CaseScore score_answer(const TestCase& test_case, const std::string& answer);

// Characters (Unicode code points), not bytes: "नमस्ते" is 6 characters but 18 bytes.
std::size_t utf8_length(const std::string& text);

}  // namespace llmgate::eval
