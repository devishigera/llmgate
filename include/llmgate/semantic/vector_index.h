#pragma once
// A collection of vectors that can be searched for the ones most like a given vector.
// BruteForceIndex compares against every stored vector: exact, simple, and fast enough for
// thousands of entries. Faster approximate indexes (LSH, HNSW) will implement the same interface.

#include <cstddef>
#include <cstdint>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "llmgate/semantic/vector.h"

namespace llmgate::semantic {

struct SearchHit {
    std::uint64_t id = 0;  // the id given to add()
    float score = 0;       // cosine similarity with the query, from -1 to 1
};

class VectorIndex {
public:
    virtual ~VectorIndex() = default;

    // Stores `vector` under `id`, replacing any vector already stored under that id.
    // Throws std::invalid_argument for a vector of the wrong size, all zeros or not finite.
    virtual void add(std::uint64_t id, const Embedding& vector) = 0;

    // Returns false if there was no such id.
    virtual bool remove(std::uint64_t id) = 0;

    // The (at most) `k` most similar stored vectors, best first; ties are broken by the smaller id so
    // the answer is always the same. Empty if the index is empty, k is 0 or the query is all zeros.
    // Throws std::invalid_argument for a query of the wrong size.
    virtual std::vector<SearchHit> search(const Embedding& query, std::size_t k) const = 0;

    virtual std::size_t size() const = 0;
};

// Safe to use from several threads: searches run at the same time, adds and removes take turns.
class BruteForceIndex : public VectorIndex {
public:
    explicit BruteForceIndex(std::size_t dimensions);

    void add(std::uint64_t id, const Embedding& vector) override;
    bool remove(std::uint64_t id) override;
    std::vector<SearchHit> search(const Embedding& query, std::size_t k) const override;
    std::size_t size() const override;

    std::size_t dimensions() const { return dimensions_; }

private:
    const std::size_t dimensions_;
    mutable std::shared_mutex mutex_;
    // Vectors are stored normalized, one after the other, so a cosine similarity is just a dot product.
    std::vector<float> data_;                          // slot * dimensions_ + i
    std::vector<std::uint64_t> ids_;                   // id of each slot
    std::unordered_map<std::uint64_t, std::size_t> slot_of_;
};

}  // namespace llmgate::semantic
