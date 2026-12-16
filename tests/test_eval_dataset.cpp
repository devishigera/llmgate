#include <gtest/gtest.h>

#include <string>

#include "llmgate/eval/dataset.h"

using namespace llmgate::eval;

namespace {

// A dataset with one case whose checks array is `checks_json`.
std::string with_checks(const std::string& checks_json) {
    return R"({"cases":[{"id":"a","prompt":"p","checks":)" + checks_json + "}]}";
}

std::string error_of(const std::string& text) {
    try {
        load_dataset_from_string(text);
    } catch (const DatasetError& e) {
        return e.what();
    }
    return "";
}

bool mentions(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

}  // namespace

TEST(Dataset, ParsesAFullExample) {
    Dataset ds = load_dataset_from_string(R"({
      "name": "smoke",
      "cases": [
        {"id": "capital", "prompt": "Capital of France?", "system": "Be brief.", "max_tokens": 16,
         "tags": ["geo", "easy"],
         "checks": [{"type": "contains", "value": "Paris", "ignore_case": true},
                    {"type": "max_chars", "value": 40}]},
        {"id": "json", "prompt": "Reply with JSON", "checks": [{"type": "is_json"}]}
      ]})");
    EXPECT_EQ(ds.name, "smoke");
    ASSERT_EQ(ds.cases.size(), 2u);
    const TestCase& a = ds.cases[0];
    EXPECT_EQ(a.id, "capital");
    EXPECT_EQ(a.system, "Be brief.");
    EXPECT_EQ(a.max_tokens, 16);
    EXPECT_EQ(a.tags.size(), 2u);
    ASSERT_EQ(a.checks.size(), 2u);
    EXPECT_EQ(a.checks[0].type, CheckType::Contains);
    EXPECT_EQ(a.checks[0].text, "Paris");
    EXPECT_TRUE(a.checks[0].ignore_case);
    EXPECT_EQ(a.checks[1].type, CheckType::MaxChars);
    EXPECT_EQ(a.checks[1].number, 40);
    EXPECT_EQ(ds.cases[1].checks[0].type, CheckType::IsJson);
}

TEST(Dataset, DefaultsAreApplied) {
    Dataset ds = load_dataset_from_string(with_checks(R"([{"type":"is_json"}])"));
    EXPECT_EQ(ds.name, "unnamed");
    EXPECT_EQ(ds.cases[0].max_tokens, 256);
    EXPECT_TRUE(ds.cases[0].system.empty());
    EXPECT_TRUE(ds.cases[0].tags.empty());
}

TEST(Dataset, ParsesEveryCheckType) {
    Dataset ds = load_dataset_from_string(with_checks(R"([
      {"type":"contains","value":"a"},
      {"type":"not_contains","value":"b"},
      {"type":"contains_any","values":["x","y"]},
      {"type":"equals","value":"c"},
      {"type":"starts_with","value":"d"},
      {"type":"min_chars","value":1},
      {"type":"max_chars","value":9},
      {"type":"is_json"}])"));
    ASSERT_EQ(ds.cases[0].checks.size(), 8u);
    EXPECT_EQ(ds.cases[0].checks[2].any.size(), 2u);
    EXPECT_STREQ(to_string(ds.cases[0].checks[2].type), "contains_any");
}

TEST(Dataset, InvalidJsonAndWrongShapes) {
    EXPECT_TRUE(mentions(error_of("{ nope"), "dataset: invalid JSON"));
    EXPECT_TRUE(mentions(error_of("[]"), "top level"));
    EXPECT_TRUE(mentions(error_of("{}"), "missing required field \"cases\""));
    EXPECT_TRUE(mentions(error_of(R"({"cases":[]})"), "cases must be a non-empty array"));
    EXPECT_TRUE(mentions(error_of(R"({"cases":["x"]})"), "cases[0] must be an object"));
}

TEST(Dataset, UnknownFieldsAreTypos) {
    EXPECT_TRUE(mentions(error_of(R"({"cases":[{"id":"a","prompt":"p","check":[]}]})"), "cases[0].check"));
    EXPECT_TRUE(mentions(error_of(R"({"nam":"x","cases":[]})"), "unknown field \"nam\""));
    EXPECT_TRUE(mentions(error_of(with_checks(R"([{"type":"contains","value":"a","valu":"b"}])")),
                         "checks[0].valu"));
    EXPECT_TRUE(mentions(error_of(with_checks(R"([{"type":"is_json","value":"a"}])")), "checks[0].value"));
}

TEST(Dataset, CaseFieldProblemsNameTheField) {
    EXPECT_TRUE(mentions(error_of(R"({"cases":[{"prompt":"p","checks":[{"type":"is_json"}]}]})"),
                         "cases[0].id"));
    EXPECT_TRUE(mentions(error_of(R"({"cases":[{"id":"a","checks":[{"type":"is_json"}]}]})"),
                         "cases[0].prompt"));
    EXPECT_TRUE(mentions(error_of(R"({"cases":[{"id":"","prompt":"p","checks":[{"type":"is_json"}]}]})"),
                         "cases[0].id must not be empty"));
    EXPECT_TRUE(mentions(error_of(R"({"cases":[{"id":"a","prompt":"p","max_tokens":0,"checks":[{"type":"is_json"}]}]})"),
                         "cases[0].max_tokens"));
    EXPECT_TRUE(mentions(error_of(R"({"cases":[{"id":"a","prompt":"p","max_tokens":9000,"checks":[{"type":"is_json"}]}]})"),
                         "cases[0].max_tokens"));
    EXPECT_TRUE(mentions(error_of(R"({"cases":[{"id":"a","prompt":"p","tags":"x","checks":[{"type":"is_json"}]}]})"),
                         "cases[0].tags"));
}

TEST(Dataset, ACaseNeedsAtLeastOneCheck) {
    EXPECT_TRUE(mentions(error_of(with_checks("[]")), "cases[0].checks must be a non-empty array"));
    EXPECT_TRUE(mentions(error_of(R"({"cases":[{"id":"a","prompt":"p"}]})"), "cases[0].checks"));
}

TEST(Dataset, CheckProblemsNameTheField) {
    EXPECT_TRUE(mentions(error_of(with_checks(R"([{"type":"contain","value":"a"}])")),
                         "checks[0].type must be one of: contains, contains_any"));
    EXPECT_TRUE(mentions(error_of(with_checks(R"([{"value":"a"}])")), "checks[0].type"));
    EXPECT_TRUE(mentions(error_of(with_checks(R"([{"type":"contains"}])")), "checks[0].value"));
    EXPECT_TRUE(mentions(error_of(with_checks(R"([{"type":"contains","value":""}])")), "must not be empty"));
    EXPECT_TRUE(mentions(error_of(with_checks(R"([{"type":"contains_any","values":[]}])")), "checks[0].values"));
    EXPECT_TRUE(mentions(error_of(with_checks(R"([{"type":"contains_any","values":["a",""]}])")),
                         "checks[0].values[1]"));
    EXPECT_TRUE(mentions(error_of(with_checks(R"([{"type":"max_chars","value":-1}])")), "checks[0].value"));
    EXPECT_TRUE(mentions(error_of(with_checks(R"([{"type":"max_chars","value":"5"}])")), "checks[0].value"));
    EXPECT_TRUE(mentions(error_of(with_checks(R"([{"type":"contains","value":"a","ignore_case":"yes"}])")),
                         "ignore_case"));
}

TEST(Dataset, DuplicateIdsAreRejected) {
    EXPECT_TRUE(mentions(error_of(R"({"cases":[
      {"id":"a","prompt":"p","checks":[{"type":"is_json"}]},
      {"id":"a","prompt":"q","checks":[{"type":"is_json"}]}]})"),
                         "duplicate case id \"a\""));
}

TEST(Dataset, MissingFileGivesClearError) {
    try {
        load_dataset_from_file("/definitely/not/here.json");
        FAIL() << "expected DatasetError";
    } catch (const DatasetError& e) {
        EXPECT_TRUE(mentions(e.what(), "cannot open file"));
        EXPECT_TRUE(mentions(e.what(), "dataset:"));
    }
}

TEST(Dataset, TheSampleDatasetIsValid) {
    Dataset ds = load_dataset_from_file(std::string(LLMGATE_SOURCE_DIR) + "/eval/datasets/smoke.json");
    EXPECT_EQ(ds.name, "smoke");
    EXPECT_GE(ds.cases.size(), 5u);
}
