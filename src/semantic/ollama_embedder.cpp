#include "llmgate/semantic/ollama_embedder.h"

#include <httplib.h>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <stdexcept>

namespace llmgate::semantic {

namespace {

using json = nlohmann::json;

bool status_is_transient(int status) { return status >= 500 || status == 408 || status == 429; }

bool is_blank(const std::string& text) {
    return text.find_first_not_of(" \t\r\n") == std::string::npos;
}

// Ollama puts the reason in {"error": "..."}.
std::string error_text(const std::string& body) {
    const json j = json::parse(body, nullptr, /*allow_exceptions=*/false);
    if (j.is_object()) {
        auto e = j.find("error");
        if (e != j.end() && e->is_string()) return e->get<std::string>();
    }
    return "";
}

}  // namespace

OllamaEmbedder::OllamaEmbedder(OllamaEmbedderOptions options) : options_(std::move(options)) {
    if (options_.url.rfind("http://", 0) != 0) {
        throw std::invalid_argument("the embedding url must start with http:// (got \"" + options_.url + "\")");
    }
    if (options_.timeout_ms <= 0) throw std::invalid_argument("the embedding timeout must be positive");
    if (options_.model.empty()) throw std::invalid_argument("the embedding model must not be empty");
}

Embedding OllamaEmbedder::embed(const std::string& text) const {
    if (is_blank(text)) return {};

    const std::chrono::milliseconds timeout(options_.timeout_ms);
    const json body = {{"model", options_.model}, {"input", text}};

    httplib::Client client(options_.url);
    client.set_connection_timeout(timeout);
    client.set_read_timeout(timeout);
    client.set_write_timeout(timeout);

    const auto started = std::chrono::steady_clock::now();
    const httplib::Result result = client.Post("/api/embed", body.dump(), "application/json");
    const auto elapsed = std::chrono::steady_clock::now() - started;

    if (!result) {
        // The library reports a timeout as a read or connection error, so decide by the clock.
        if (elapsed >= (timeout * 9) / 10) {
            throw EmbedError("embedding timed out after " + std::to_string(options_.timeout_ms) + " ms");
        }
        throw EmbedError("cannot reach the embedding server (is Ollama running?)");
    }

    const int status = result->status;
    if (status < 200 || status >= 300) {
        std::string message = "embedding request failed: HTTP " + std::to_string(status);
        const std::string detail = error_text(result->body);
        if (!detail.empty()) message += ": " + detail;
        throw EmbedError(message, status_is_transient(status));
    }

    const json reply = json::parse(result->body, nullptr, /*allow_exceptions=*/false);
    if (!reply.is_object()) throw EmbedError("embedding reply is not a JSON object", false);
    if (auto err = reply.find("error"); err != reply.end() && err->is_string()) {
        throw EmbedError("embedding failed: " + err->get<std::string>(), false);
    }

    auto lists = reply.find("embeddings");
    if (lists == reply.end() || !lists->is_array() || lists->empty() || !(*lists)[0].is_array()) {
        throw EmbedError("embedding reply has no \"embeddings\" list", false);
    }
    const json& first = (*lists)[0];
    if (first.empty()) throw EmbedError("embedding reply has an empty vector", false);

    Embedding v;
    v.reserve(first.size());
    for (const json& x : first) {
        if (!x.is_number()) throw EmbedError("embedding reply has a non-number in the vector", false);
        const float f = x.get<float>();
        if (!std::isfinite(f)) throw EmbedError("embedding reply has a value that is not finite", false);
        v.push_back(f);
    }

    // The first answer tells us the size; a different size later means the model was swapped.
    std::size_t expected = 0;
    if (!dimensions_.compare_exchange_strong(expected, v.size()) && expected != v.size()) {
        throw EmbedError("the embedding size changed from " + std::to_string(expected) + " to " +
                             std::to_string(v.size()) + "; was the model replaced?",
                         false);
    }
    return v;
}

}  // namespace llmgate::semantic
