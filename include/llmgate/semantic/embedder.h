#pragma once
// Something that turns a text into an Embedding. The interface lets the semantic cache use a real
// model (an Ollama embedding model, a later task) or the built-in HashingEmbedder, and lets tests
// use a fake one.

#include <cstddef>
#include <stdexcept>
#include <string>

#include "llmgate/semantic/vector.h"

namespace llmgate::semantic {

// Thrown by an embedder that could not produce a vector (the model server is down, slow, or answered
// with something unusable). transient() is true when trying again later could work.
class EmbedError : public std::runtime_error {
public:
    explicit EmbedError(const std::string& message, bool transient = true)
        : std::runtime_error(message), transient_(transient) {}
    bool transient() const { return transient_; }

private:
    bool transient_;
};

class Embedder {
public:
    virtual ~Embedder() = default;

    // A text the embedder cannot represent (for example one with no words) gives an unusable vector:
    // all zeros, or empty. Callers must check for that (the index refuses zero vectors).
    // Embedders that talk to a model throw EmbedError when it cannot be reached.
    virtual Embedding embed(const std::string& text) const = 0;

    // The size of the vectors, or 0 if it is not known yet (an embedder that asks a model learns it
    // from the first answer).
    virtual std::size_t dimensions() const = 0;

    // A short label for logs, for example "hashing-256".
    virtual std::string name() const = 0;
};

// An embedder that needs no model and no network: it counts the words and word pairs of the text
// into a fixed number of buckets ("the hashing trick"). Texts that use the same words get nearly the
// same vector, whatever their capital letters or punctuation. It does NOT understand meaning:
// "automobile" and "car" are unrelated to it. That makes it a safe baseline and a good test double;
// a real embedding model finds paraphrases that it cannot.
class HashingEmbedder : public Embedder {
public:
    explicit HashingEmbedder(std::size_t dimensions = 256);

    Embedding embed(const std::string& text) const override;
    std::size_t dimensions() const override { return dimensions_; }
    std::string name() const override { return "hashing-" + std::to_string(dimensions_); }

private:
    std::size_t dimensions_;
};

}  // namespace llmgate::semantic
