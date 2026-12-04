#include "llmgate/provider/ollama.h"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>

#include "llmgate/provider/mock.h"  // estimate_tokens

namespace llmgate {

namespace {

using json = nlohmann::json;

// Builds the text of an error from Ollama's {"error": "..."} body, if present.
std::string error_text(const std::string& body) {
    try {
        json j = json::parse(body);
        if (j.is_object()) {
            auto it = j.find("error");
            if (it != j.end() && it->is_string()) return it->get<std::string>();
        }
    } catch (const json::exception&) {  // NOLINT(bugprone-empty-catch)
        // Not JSON: there is simply no error text to show.
    }
    return "";
}

// Token counts: use Ollama's numbers, or estimate when it leaves them out
// (it can omit the prompt count when the prompt was cached).
void fill_usage(ChatResponse& response, const json& reply, const ChatRequest& request) {
    int prompt_estimate = 0;
    for (const auto& m : request.messages) prompt_estimate += estimate_tokens(m.content);

    auto count = [&reply](const char* field, int fallback) {
        auto it = reply.find(field);
        if (it != reply.end() && it->is_number_integer()) {
            return static_cast<int>(std::max<long long>(0, it->get<long long>()));
        }
        return fallback;
    };
    response.usage.prompt_tokens = count("prompt_eval_count", prompt_estimate);
    response.usage.completion_tokens = count("eval_count", estimate_tokens(response.content));
}

json build_body(const ChatRequest& request, bool stream) {
    json messages = json::array();
    for (const auto& m : request.messages) {
        messages.push_back({{"role", m.role}, {"content", m.content}});
    }
    return {
        {"model", request.model},
        {"messages", messages},
        {"stream", stream},
        {"options", {{"num_predict", request.max_tokens}}},
    };
}

bool status_is_transient(int status) { return status >= 500 || status == 408 || status == 429; }

}  // namespace

OllamaProvider::OllamaProvider(OllamaOptions options) : options_(std::move(options)) {}

ChatResponse OllamaProvider::chat(const ChatRequest& request, std::chrono::milliseconds timeout) {
    // 1. Build the request body.
    const json body = build_body(request, /*stream=*/false);

    // 2. Send it. A new client per call keeps this class thread-safe.
    httplib::Client client(options_.url);
    client.set_connection_timeout(timeout);
    client.set_read_timeout(timeout);
    client.set_write_timeout(timeout);

    const auto started = std::chrono::steady_clock::now();
    httplib::Result result = client.Post("/api/chat", body.dump(), "application/json");
    const auto elapsed = std::chrono::steady_clock::now() - started;

    // 3. No answer at all: could not connect, or we waited too long.
    if (!result) {
        // The library reports a timeout as a read or connection error, so we
        // decide by the clock: close to the limit means it was a timeout.
        const bool timed_out = elapsed >= (timeout * 9) / 10;
        if (timed_out) {
            throw ProviderError(options_.name + ": timed out after " +
                                    std::to_string(timeout.count()) + " ms",
                                /*transient=*/true, /*timeout=*/true);
        }
        throw ProviderError(options_.name + ": cannot reach " + options_.url,
                            /*transient=*/true);
    }

    // 4. An answer, but an error status.
    const int status = result->status;
    if (status < 200 || status >= 300) {
        std::string message = options_.name + ": HTTP " + std::to_string(status);
        const std::string detail = error_text(result->body);
        if (!detail.empty()) message += ": " + detail;

        throw ProviderError(message, status_is_transient(status));
    }

    // 5. Read the answer.
    json reply;
    try {
        reply = json::parse(result->body);
    } catch (const json::parse_error&) {
        throw ProviderError(options_.name + ": reply is not valid JSON", false);
    }
    if (!reply.is_object()) {
        throw ProviderError(options_.name + ": reply is not a JSON object", false);
    }
    if (auto err = reply.find("error"); err != reply.end() && err->is_string()) {
        throw ProviderError(options_.name + ": " + err->get<std::string>(), false);
    }

    auto message = reply.find("message");
    if (message == reply.end() || !message->is_object()) {
        throw ProviderError(options_.name + ": reply has no \"message\"", false);
    }
    auto content = message->find("content");
    if (content == message->end() || !content->is_string()) {
        throw ProviderError(options_.name + ": reply has no message content", false);
    }

    ChatResponse response;
    response.provider = options_.name;
    response.content = content->get<std::string>();
    response.model = request.model;
    if (auto m = reply.find("model"); m != reply.end() && m->is_string()) {
        response.model = m->get<std::string>();
    }

    fill_usage(response, reply, request);
    return response;
}

ChatResponse OllamaProvider::chat_stream(const ChatRequest& request, std::chrono::milliseconds timeout,
                                         const DeltaSink& on_delta) {
    const json body = build_body(request, /*stream=*/true);

    httplib::Client client(options_.url);
    client.set_connection_timeout(timeout);
    client.set_read_timeout(timeout);  // per read: how long we wait for the NEXT piece
    client.set_write_timeout(timeout);

    using Clock = std::chrono::steady_clock;
    Clock::time_point last_data = Clock::now();

    int status = 0;             // 0 until the answer's headers arrive
    std::string error_body;     // body of a non-2xx answer (kept small)
    std::string pending;        // received bytes not yet forming a whole line
    std::string content;        // all text so far
    std::string model = request.model;
    json final_reply = json::object();
    bool finished = false;
    bool cancelled = false;
    std::string failure;        // set when a line tells us something is wrong

    // Handles one line of the stream. Returns false to abort the download.
    auto handle_line = [&](const std::string& line) -> bool {
        json reply;
        try {
            reply = json::parse(line);
        } catch (const json::parse_error&) {
            failure = "stream contains invalid JSON";
            return false;
        }
        if (!reply.is_object()) {
            failure = "stream line is not a JSON object";
            return false;
        }
        if (auto err = reply.find("error"); err != reply.end() && err->is_string()) {
            failure = err->get<std::string>();
            return false;
        }
        if (auto m = reply.find("model"); m != reply.end() && m->is_string()) model = m->get<std::string>();
        if (auto message = reply.find("message"); message != reply.end() && message->is_object()) {
            auto piece = message->find("content");
            if (piece != message->end() && piece->is_string() && !piece->get<std::string>().empty()) {
                const std::string text = piece->get<std::string>();
                content += text;
                if (!on_delta(text)) {
                    cancelled = true;
                    return false;
                }
            }
        }
        if (auto done = reply.find("done"); done != reply.end() && done->is_boolean() && done->get<bool>()) {
            finished = true;
            final_reply = reply;
        }
        return true;
    };

    httplib::Request req;
    req.method = "POST";
    req.path = "/api/chat";
    req.set_header("Content-Type", "application/json");
    req.body = body.dump();
    req.response_handler = [&](const httplib::Response& r) {
        status = r.status;
        last_data = Clock::now();
        return true;
    };
    req.content_receiver = [&](const char* data, size_t length, uint64_t, uint64_t) {
        last_data = Clock::now();
        if (status < 200 || status >= 300) {
            if (error_body.size() < 8192) error_body.append(data, length);
            return true;
        }
        pending.append(data, length);
        std::size_t newline;
        while ((newline = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, newline);
            pending.erase(0, newline + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            if (!handle_line(line)) return false;
        }
        return true;
    };

    httplib::Result result = client.send(req);

    if (cancelled) throw StreamCancelled();
    if (!failure.empty()) throw ProviderError(options_.name + ": " + failure, /*transient=*/false);

    if (!result) {
        if (status == 0 || (status >= 200 && status < 300)) {
            const bool never_connected = result.error() == httplib::Error::Connection;
            const bool timed_out = Clock::now() - last_data >= (timeout * 9) / 10;
            if (timed_out) {
                throw ProviderError(options_.name + ": timed out after " + std::to_string(timeout.count()) +
                                        " ms without data",
                                    /*transient=*/true, /*timeout=*/true);
            }
            if (never_connected) {
                throw ProviderError(options_.name + ": cannot reach " + options_.url, /*transient=*/true);
            }
            throw ProviderError(options_.name + ": connection lost", /*transient=*/true);
        }
    }

    if (status < 200 || status >= 300) {
        std::string message = options_.name + ": HTTP " + std::to_string(status);
        const std::string detail = error_text(error_body);
        if (!detail.empty()) message += ": " + detail;
        throw ProviderError(message, status_is_transient(status));
    }

    // A last line without a newline at the end.
    if (!pending.empty()) {
        std::string line = pending;
        pending.clear();
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && !handle_line(line)) {
            if (cancelled) throw StreamCancelled();
            throw ProviderError(options_.name + ": " + failure, /*transient=*/false);
        }
    }

    if (!finished) {
        throw ProviderError(options_.name + ": stream ended before the answer was complete",
                            /*transient=*/true);
    }

    ChatResponse response;
    response.provider = options_.name;
    response.model = model;
    response.content = content;
    fill_usage(response, final_reply, request);
    return response;
}

}  // namespace llmgate
