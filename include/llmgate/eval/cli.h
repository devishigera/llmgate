#pragma once
// The llmgate_eval command line: reading the arguments and running the evaluation.
// Kept out of main() so both can be tested.

#include <functional>
#include <iosfwd>
#include <stdexcept>
#include <string>
#include <vector>

#include "llmgate/eval/runner.h"

namespace llmgate::eval {

// A bad command line. The message says which argument is wrong.
class CliError : public std::runtime_error {
public:
    explicit CliError(const std::string& message) : std::runtime_error(message) {}
};

struct TargetSpec {
    std::string name;   // label in the report
    std::string model;  // sent as "model"
    std::string url;    // gateway for this target; empty = the default --gateway
};

struct CliOptions {
    bool help = false;
    std::string dataset_path;
    std::string default_gateway;
    std::string key_env = "LLMGATE_API_KEY";  // NAME of the environment variable that holds the key
    std::vector<TargetSpec> targets;
    std::vector<std::string> tags;
    std::string report_path;  // Markdown report file ("" = only print it)
    std::string json_path;    // JSON results file ("" = none)
    double min_pass_rate = -1;  // below 0: no threshold
    int timeout_seconds = 60;
};

// `args` are the arguments after the program name. Throws CliError.
CliOptions parse_cli(const std::vector<std::string>& args);

std::string cli_usage(const std::string& program);

// Builds the function that sends cases for one target.
using SenderFactory = std::function<Sender(const TargetSpec& target, const CliOptions& options)>;

// The real one: HTTP to the gateway, with `api_key` as the bearer key.
SenderFactory http_sender_factory(const std::string& api_key);

// Runs everything: loads the dataset, runs every target, prints the Markdown report to `out`,
// progress and problems to `err`, writes the report files.
// Returns the exit code: 0 success, 1 a problem (unreadable dataset, no matching cases, file not
// writable), 3 a pass rate below --min-pass-rate.
int run_eval(const CliOptions& options, const SenderFactory& make_sender, std::ostream& out,
             std::ostream& err);

}  // namespace llmgate::eval
