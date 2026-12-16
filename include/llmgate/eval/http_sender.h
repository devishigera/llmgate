#pragma once
// Sends test cases to a running LLMGate (POST /v1/chat) over plain HTTP.

#include <chrono>
#include <functional>
#include <stdexcept>
#include <string>

#include "llmgate/eval/runner.h"

namespace llmgate::eval {

struct GatewayAddress {
    std::string host;
    int port = 80;
};

// "http://localhost:8080" -> {"localhost", 8080}. Throws std::invalid_argument with a clear message
// for anything else (https is not supported: LLMGate itself speaks plain HTTP).
GatewayAddress parse_gateway_url(const std::string& url);

struct HttpSenderOptions {
    std::string url;       // for example http://localhost:8080
    std::string api_key;   // sent as "Authorization: Bearer <key>"; never logged or printed
    int timeout_seconds = 60;
    // A 429 rate_limited answer is waited out (the gateway says how long) and retried this many times.
    // A 429 budget_exceeded is not retried: it lasts until midnight UTC.
    int max_rate_limit_retries = 5;
    std::function<void(std::chrono::milliseconds)> sleeper;  // default: really sleep (tests replace it)
};

// Throws std::invalid_argument if the URL is not valid.
Sender make_http_sender(const HttpSenderOptions& options);

}  // namespace llmgate::eval
