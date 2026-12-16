#pragma once
// Turns text into vectors with an embedding model served by Ollama (POST /api/embed), for example
// nomic-embed-text:   ollama pull nomic-embed-text

#include <atomic>
#include <cstddef>
#include <string>

#include "llmgate/semantic/embedder.h"

namespace llmgate::semantic {

struct OllamaEmbedderOptions {
    std::string url = "http://localhost:11434";  // http://host:port, no path
    std::string model = "nomic-embed-text";
    int timeout_ms = 5000;  // an embedding is on the path of every request, so keep this short
};

// Failures are reported as EmbedError:
//
//   could not connect, 5xx, 408, 429   -> transient
//   timed out                          -> transient
//   other 4xx (for example the model has not been pulled) -> permanent
//   an answer we cannot understand, or a vector whose size changed -> permanent
//
// Thread-safe: every call uses its own connection.
class OllamaEmbedder : public Embedder {
public:
    // Throws std::invalid_argument if the url does not start with http:// or the timeout is not positive.
    explicit OllamaEmbedder(OllamaEmbedderOptions options = {});

    // An empty vector (no call is made) for a text that is only whitespace.
    Embedding embed(const std::string& text) const override;

    std::size_t dimensions() const override { return dimensions_.load(); }
    std::string name() const override { return "ollama:" + options_.model; }

private:
    OllamaEmbedderOptions options_;
    mutable std::atomic<std::size_t> dimensions_{0};  // learned from the first answer
};

}  // namespace llmgate::semantic
