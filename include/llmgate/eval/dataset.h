#pragma once
// The evaluation dataset: a list of prompts, and for each one the checks its answer must pass.
//
//   {
//     "name": "smoke",
//     "cases": [
//       { "id": "capital-france",
//         "prompt": "What is the capital of France? Answer in one word.",
//         "max_tokens": 16,
//         "tags": ["geography"],
//         "checks": [ {"type": "contains", "value": "Paris", "ignore_case": true} ] }
//     ]
//   }
//
// Check types: contains, contains_any, not_contains, equals, starts_with,
// min_chars, max_chars, is_json (see docs/evaluation.md).

#include <stdexcept>
#include <string>
#include <vector>

namespace llmgate::eval {

// Thrown for any problem with a dataset. The message starts with "dataset:" and names the field.
class DatasetError : public std::runtime_error {
public:
    explicit DatasetError(const std::string& message) : std::runtime_error(message) {}
};

enum class CheckType { Contains, ContainsAny, NotContains, Equals, StartsWith, MinChars, MaxChars, IsJson };

const char* to_string(CheckType type);  // "contains", "contains_any", ...

struct Check {
    CheckType type = CheckType::Contains;
    std::string text;               // contains, not_contains, equals, starts_with
    std::vector<std::string> any;   // contains_any
    long long number = 0;           // min_chars, max_chars
    bool ignore_case = false;       // ASCII letters only
};

struct TestCase {
    std::string id;
    std::string system;             // optional system message
    std::string prompt;
    int max_tokens = 256;
    std::vector<std::string> tags;
    std::vector<Check> checks;      // never empty: a case without a check would always "pass"
};

struct Dataset {
    std::string name = "unnamed";
    std::vector<TestCase> cases;
};

// Parse and validate. Throw DatasetError on any problem.
Dataset load_dataset_from_string(const std::string& json_text);
Dataset load_dataset_from_file(const std::string& path);

}  // namespace llmgate::eval
