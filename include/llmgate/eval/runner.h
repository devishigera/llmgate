#pragma once
// Runs a dataset against one target: sends every case, scores every answer.
// How a case is sent is a function (a "Sender"), so tests use a fake one
// and the command-line tool uses the HTTP one (http_sender.h).

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "llmgate/eval/dataset.h"
#include "llmgate/eval/report.h"

namespace llmgate::eval {

struct SendResult {
    bool answered = false;   // got a 200 answer
    int http_status = 0;     // 0 = no HTTP response at all
    std::string error_code;  // gateway error code (or a short reason) when not answered
    std::string provider;
    std::string content;
    bool cached = false;
    long long tokens = 0;
    double latency_ms = 0;
};

using Sender = std::function<SendResult(const std::string& model, const TestCase& test_case)>;

// Called after every case: how many are done, how many there are, and the result.
using Progress = std::function<void(std::size_t done, std::size_t total, const Attempt& attempt)>;

TargetResult run_target(const Dataset& dataset, const std::string& name, const std::string& model,
                        const Sender& send, const Progress& progress = nullptr);

// Keeps the cases that have at least one of `tags`. An empty list keeps everything.
Dataset filter_by_tags(const Dataset& dataset, const std::vector<std::string>& tags);

}  // namespace llmgate::eval
