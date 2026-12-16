#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "llmgate/eval/cli.h"

using namespace llmgate::eval;

namespace {

bool mentions(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

std::string error_of(const std::vector<std::string>& args) {
    try {
        parse_cli(args);
    } catch (const CliError& e) {
        return e.what();
    }
    return "";
}

// A file that is removed at the end of the test.
class TempFile {
public:
    explicit TempFile(const std::string& content = "") {
        static std::atomic<int> counter{0};
        path_ = (std::filesystem::temp_directory_path() /
                 ("llmgate_eval_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                  "_" + std::to_string(counter++)))
                    .string();
        if (!content.empty()) std::ofstream(path_) << content;
    }
    ~TempFile() { std::remove(path_.c_str()); }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    const std::string& path() const { return path_; }
    std::string read() const {
        std::ifstream in(path_);
        std::stringstream s;
        s << in.rdbuf();
        return s.str();
    }

private:
    std::string path_;
};

const char* kDataset = R"({"name":"cli","cases":[
  {"id":"a","prompt":"pa","tags":["x"],"checks":[{"type":"contains","value":"yes"}]},
  {"id":"b","prompt":"pb","tags":["y"],"checks":[{"type":"contains","value":"yes"}]}]})";

// Answers "yes" to everything, except for model "bad", which answers "no".
SenderFactory fake_factory() {
    return [](const TargetSpec&, const CliOptions&) {
        return Sender([](const std::string& model, const TestCase&) {
            SendResult r;
            r.answered = true;
            r.http_status = 200;
            r.provider = "fake";
            r.content = model == "bad" ? "no" : "yes";
            r.latency_ms = 5;
            r.tokens = 3;
            return r;
        });
    };
}

CliOptions options_for(const std::string& dataset_path, std::vector<TargetSpec> targets) {
    CliOptions o;
    o.dataset_path = dataset_path;
    o.targets = std::move(targets);
    return o;
}

}  // namespace

// ---- parse_cli ----------------------------------------------------------------

TEST(EvalCli, ParsesAFullCommandLine) {
    CliOptions o = parse_cli({"--dataset", "d.json", "--gateway", "http://localhost:8080", "--model", "m1",
                              "--target", "big=m2@http://10.0.0.5:9000", "--tag", "x", "--tag", "y",
                              "--report", "r.md", "--json", "r.json", "--min-pass-rate", "0.75",
                              "--timeout", "30", "--key-env", "MY_KEY"});
    EXPECT_FALSE(o.help);
    EXPECT_EQ(o.dataset_path, "d.json");
    EXPECT_EQ(o.default_gateway, "http://localhost:8080");
    ASSERT_EQ(o.targets.size(), 2u);
    EXPECT_EQ(o.targets[0].name, "m1");
    EXPECT_EQ(o.targets[0].model, "m1");
    EXPECT_TRUE(o.targets[0].url.empty());
    EXPECT_EQ(o.targets[1].name, "big");
    EXPECT_EQ(o.targets[1].model, "m2");
    EXPECT_EQ(o.targets[1].url, "http://10.0.0.5:9000");
    EXPECT_EQ(o.tags, (std::vector<std::string>{"x", "y"}));
    EXPECT_EQ(o.report_path, "r.md");
    EXPECT_EQ(o.json_path, "r.json");
    EXPECT_DOUBLE_EQ(o.min_pass_rate, 0.75);
    EXPECT_EQ(o.timeout_seconds, 30);
    EXPECT_EQ(o.key_env, "MY_KEY");
}

TEST(EvalCli, DefaultsAndEqualsForm) {
    CliOptions o = parse_cli({"--dataset=d.json", "--gateway=http://h:1", "--model=m"});
    EXPECT_EQ(o.dataset_path, "d.json");
    EXPECT_EQ(o.targets[0].model, "m");
    EXPECT_EQ(o.key_env, "LLMGATE_API_KEY");
    EXPECT_EQ(o.timeout_seconds, 60);
    EXPECT_LT(o.min_pass_rate, 0);
    EXPECT_TRUE(o.report_path.empty());
}

TEST(EvalCli, TargetEqualsFormKeepsTheEqualsSign) {
    CliOptions o = parse_cli({"--dataset", "d", "--gateway", "http://h:1", "--target=lbl=model"});
    EXPECT_EQ(o.targets[0].name, "lbl");
    EXPECT_EQ(o.targets[0].model, "model");
}

TEST(EvalCli, ModelNamesWithColonsAreFine) {
    CliOptions o = parse_cli({"--dataset", "d", "--gateway", "http://h:1", "--model", "llama3.2:1b"});
    EXPECT_EQ(o.targets[0].model, "llama3.2:1b");
}

TEST(EvalCli, HelpNeedsNothingElse) {
    EXPECT_TRUE(parse_cli({"--help"}).help);
    EXPECT_TRUE(parse_cli({"-h"}).help);
    EXPECT_TRUE(mentions(cli_usage("llmgate_eval"), "Usage: llmgate_eval"));
    EXPECT_TRUE(mentions(cli_usage("x"), "never from the command line"));
}

TEST(EvalCli, ProblemsAreExplained) {
    EXPECT_TRUE(mentions(error_of({"--gateway", "http://h:1", "--model", "m"}), "--dataset is required"));
    EXPECT_TRUE(mentions(error_of({"--dataset", "d", "--gateway", "http://h:1"}), "at least one --model"));
    EXPECT_TRUE(mentions(error_of({"--dataset", "d", "--model", "m"}), "has no gateway"));
    EXPECT_TRUE(mentions(error_of({"--dataset", "d", "--model", "m", "--bogus"}), "unknown argument: --bogus"));
    EXPECT_TRUE(mentions(error_of({"--dataset", "d", "stray"}), "unknown argument: stray"));
    EXPECT_TRUE(mentions(error_of({"--dataset"}), "--dataset needs a value"));
    EXPECT_TRUE(mentions(error_of({"--dataset", "d", "--gateway", "http://h:1", "--model", "m", "--timeout", "0"}),
                         "--timeout must be a whole number"));
    EXPECT_TRUE(mentions(error_of({"--dataset", "d", "--gateway", "http://h:1", "--model", "m", "--timeout", "x"}),
                         "--timeout"));
    EXPECT_TRUE(mentions(error_of({"--dataset", "d", "--gateway", "http://h:1", "--model", "m",
                                   "--min-pass-rate", "80"}),
                         "--min-pass-rate must be a number from 0 to 1"));
    EXPECT_TRUE(mentions(error_of({"--dataset", "d", "--gateway", "http://h:1", "--model", "m",
                                   "--min-pass-rate", "abc"}),
                         "--min-pass-rate"));
}

TEST(EvalCli, TargetProblems) {
    const std::vector<std::string> base = {"--dataset", "d", "--gateway", "http://h:1"};
    auto with = [&](std::vector<std::string> more) {
        std::vector<std::string> a = base;
        a.insert(a.end(), more.begin(), more.end());
        return error_of(a);
    };
    EXPECT_TRUE(mentions(with({"--target", "nomodel"}), "--target must look like NAME=MODEL"));
    EXPECT_TRUE(mentions(with({"--target", "=m"}), "--target must look like"));
    EXPECT_TRUE(mentions(with({"--target", "a="}), "has no model"));
    EXPECT_TRUE(mentions(with({"--model", "m", "--model", "m"}), "two targets are called \"m\""));
    EXPECT_TRUE(mentions(with({"--target", "a=m@http://bad url"}), "target \"a\""));
}

TEST(EvalCli, GatewayUrlProblems) {
    EXPECT_TRUE(mentions(error_of({"--dataset", "d", "--gateway", "https://h:1", "--model", "m"}),
                         "--gateway: gateway URL must start with http://"));
    EXPECT_TRUE(mentions(error_of({"--dataset", "d", "--gateway", "h:1", "--model", "m"}), "--gateway"));
}

// ---- run_eval -----------------------------------------------------------------

TEST(EvalRun, PrintsTheReportAndProgress) {
    TempFile dataset(kDataset);
    std::ostringstream out, err;
    int code = run_eval(options_for(dataset.path(), {{"good", "good", ""}, {"bad", "bad", ""}}), fake_factory(), out, err);
    EXPECT_EQ(code, 0);
    EXPECT_TRUE(mentions(out.str(), "# Evaluation report: cli"));
    EXPECT_TRUE(mentions(out.str(), "| good | good | 2/2 | 100.0% |"));
    EXPECT_TRUE(mentions(out.str(), "| bad | bad | 0/2 | 0.0% |"));
    EXPECT_TRUE(mentions(out.str(), "## Differences from the first target (good)"));
    EXPECT_TRUE(mentions(err.str(), "[1/2] good  a  PASS"));
    EXPECT_TRUE(mentions(err.str(), "[2/2] bad  b  FAIL"));
}

TEST(EvalRun, WritesReportAndJsonFiles) {
    TempFile dataset(kDataset), report, json;
    CliOptions o = options_for(dataset.path(), {{"good", "good", ""}});
    o.report_path = report.path();
    o.json_path = json.path();
    std::ostringstream out, err;
    ASSERT_EQ(run_eval(o, fake_factory(), out, err), 0);
    EXPECT_EQ(report.read(), out.str());
    EXPECT_TRUE(mentions(json.read(), "\"dataset\": \"cli\""));
    EXPECT_TRUE(mentions(json.read(), "\"answer\": \"yes\""));
}

TEST(EvalRun, TagFilterLimitsTheCases) {
    TempFile dataset(kDataset);
    CliOptions o = options_for(dataset.path(), {{"good", "good", ""}});
    o.tags = {"x"};
    std::ostringstream out, err;
    ASSERT_EQ(run_eval(o, fake_factory(), out, err), 0);
    EXPECT_TRUE(mentions(out.str(), "| good | good | 1/1 |"));
    EXPECT_FALSE(mentions(out.str(), "`b`"));
}

TEST(EvalRun, NoMatchingTagIsAProblem) {
    TempFile dataset(kDataset);
    CliOptions o = options_for(dataset.path(), {{"good", "good", ""}});
    o.tags = {"nothing"};
    std::ostringstream out, err;
    EXPECT_EQ(run_eval(o, fake_factory(), out, err), 1);
    EXPECT_TRUE(mentions(err.str(), "no test case has any of the requested tags"));
}

TEST(EvalRun, MinPassRateGivesExitCode3) {
    TempFile dataset(kDataset);
    CliOptions o = options_for(dataset.path(), {{"good", "good", ""}, {"bad", "bad", ""}});
    o.min_pass_rate = 0.5;
    std::ostringstream out, err;
    EXPECT_EQ(run_eval(o, fake_factory(), out, err), 3);
    EXPECT_TRUE(mentions(err.str(), "pass rate of \"bad\" is 0.0%, below the required 50.0%"));
    EXPECT_FALSE(mentions(err.str(), "pass rate of \"good\""));

    o.targets.pop_back();
    std::ostringstream out2, err2;
    EXPECT_EQ(run_eval(o, fake_factory(), out2, err2), 0);
}

TEST(EvalRun, ExactlyAtTheThresholdPasses) {
    TempFile dataset(kDataset);
    CliOptions o = options_for(dataset.path(), {{"good", "good", ""}});
    o.min_pass_rate = 1.0;
    std::ostringstream out, err;
    EXPECT_EQ(run_eval(o, fake_factory(), out, err), 0);
}

TEST(EvalRun, UnreadableOrInvalidDatasetIsAProblem) {
    std::ostringstream out, err;
    EXPECT_EQ(run_eval(options_for("/no/such/file.json", {{"m", "m", ""}}), fake_factory(), out, err), 1);
    EXPECT_TRUE(mentions(err.str(), "dataset: cannot open file"));

    TempFile broken("{ not json");
    std::ostringstream out2, err2;
    EXPECT_EQ(run_eval(options_for(broken.path(), {{"m", "m", ""}}), fake_factory(), out2, err2), 1);
    EXPECT_TRUE(mentions(err2.str(), "dataset: invalid JSON"));
}

TEST(EvalRun, UnwritableReportIsAProblem) {
    TempFile dataset(kDataset);
    CliOptions o = options_for(dataset.path(), {{"good", "good", ""}});
    o.report_path = "/no/such/dir/report.md";
    std::ostringstream out, err;
    EXPECT_EQ(run_eval(o, fake_factory(), out, err), 1);
    EXPECT_TRUE(mentions(err.str(), "cannot write the report"));
    EXPECT_TRUE(mentions(out.str(), "# Evaluation report"));  // it was still printed
}

TEST(EvalRun, SenderFactoryFailureNamesTheTarget) {
    TempFile dataset(kDataset);
    SenderFactory failing = [](const TargetSpec&, const CliOptions&) -> Sender {
        throw std::invalid_argument("nope");
    };
    std::ostringstream out, err;
    EXPECT_EQ(run_eval(options_for(dataset.path(), {{"t1", "m", ""}}), failing, out, err), 1);
    EXPECT_TRUE(mentions(err.str(), "target \"t1\": nope"));
}

TEST(EvalRun, ProgressShowsErrorsAndCacheHits) {
    TempFile dataset(kDataset);
    SenderFactory mixed = [](const TargetSpec&, const CliOptions&) {
        return Sender([](const std::string&, const TestCase& tc) {
            SendResult r;
            if (tc.id == "a") {
                r.answered = true;
                r.http_status = 200;
                r.content = "yes";
                r.cached = true;
                r.latency_ms = 2;
            } else {
                r.http_status = 429;
                r.error_code = "budget_exceeded";
            }
            return r;
        });
    };
    std::ostringstream out, err;
    ASSERT_EQ(run_eval(options_for(dataset.path(), {{"t", "m", ""}}), mixed, out, err), 0);
    EXPECT_TRUE(mentions(err.str(), "a  PASS  2 ms (cached)"));
    EXPECT_TRUE(mentions(err.str(), "b  ERR 429 budget_exceeded"));
    EXPECT_TRUE(mentions(out.str(), "| `b` | ERR 429 |"));
}
