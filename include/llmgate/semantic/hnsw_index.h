#pragma once
// HNSW ("Hierarchical Navigable Small World") index: finds *approximately* the most similar vectors
// without comparing against all of them. Same interface as BruteForceIndex, so they can be swapped.
//
// The idea, in short: every vector is a node in a graph and is linked to a few similar vectors.
// A search starts somewhere and keeps stepping to whichever neighbour is more like the query,
// until no step gets closer. A few "express lane" layers (each holding a random subset of the
// nodes) make the first steps long, so the walk reaches the right area quickly. The cost grows
// roughly with log(n) instead of n, and the price is that the answer is sometimes not exactly the
// best one (the "recall" of a search is how many of the true top-k it found).
//
// Removal: a removed vector stays in the graph as a stepping stone but is never returned. When
// more than half of the nodes are such leftovers, the graph is rebuilt from the live vectors.
//
// Thread-safe like BruteForceIndex: searches run at the same time, adds and removes take turns.
// Given the same seed and the same sequence of adds, the result is the same on every platform.

#include <cstddef>
#include <cstdint>
#include <random>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "llmgate/semantic/vector_index.h"

namespace llmgate::semantic {

struct HnswOptions {
    std::size_t m = 16;                // links per node (twice that on the bottom layer): more = better recall, more memory
    std::size_t ef_construction = 100; // how many candidates are looked at while inserting: more = better graph, slower adds
    std::size_t ef_search = 50;        // how many candidates are looked at while searching: more = better recall, slower searches
    std::uint64_t seed = 42;           // decides the random layers
};

class HnswIndex : public VectorIndex {
public:
    // Throws std::invalid_argument for 0 dimensions, m outside 2..64, ef_construction < m or ef_search < 1.
    explicit HnswIndex(std::size_t dimensions, HnswOptions options = {});

    void add(std::uint64_t id, const Embedding& vector) override;
    bool remove(std::uint64_t id) override;
    std::vector<SearchHit> search(const Embedding& query, std::size_t k) const override;
    std::size_t size() const override;

    std::size_t dimensions() const { return dimensions_; }
    // Removed vectors that still sit in the graph (for tests and diagnostics).
    std::size_t leftovers() const;

private:
    struct Node {
        std::uint64_t id = 0;
        bool removed = false;
        std::vector<std::vector<std::uint32_t>> links;  // links[layer]
    };
    struct Candidate {
        float score;
        std::uint32_t slot;
    };

    const float* row(std::uint32_t slot) const { return data_.data() + static_cast<std::size_t>(slot) * dimensions_; }
    float similarity(const float* a, const float* b) const;
    int random_level();
    std::vector<Candidate> search_layer(const float* query, const std::vector<std::uint32_t>& entries,
                                        std::size_t ef, int layer) const;
    std::vector<std::uint32_t> select_neighbors(const std::vector<Candidate>& best_first, std::size_t m) const;
    void shrink_links(std::uint32_t slot, int layer);
    void insert_locked(std::uint64_t id, const float* unit);
    void remove_locked(std::uint32_t slot);
    void clear_graph_locked();
    void rebuild_locked();

    const std::size_t dimensions_;
    const HnswOptions options_;
    const double level_scale_;

    mutable std::shared_mutex mutex_;
    std::mt19937_64 rng_;
    std::vector<float> data_;  // normalized vectors, slot * dimensions_ + i
    std::vector<Node> nodes_;
    std::unordered_map<std::uint64_t, std::uint32_t> slot_of_;  // live ids only
    std::uint32_t entry_ = 0;
    int top_layer_ = -1;  // -1: the graph is empty
    std::size_t live_ = 0;
};

}  // namespace llmgate::semantic
