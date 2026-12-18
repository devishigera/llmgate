#pragma once
// A cache that finds an earlier answer to a question that is worded differently:
// "What is the capital of France?" and "which city is France's capital" can share one answer.
//
// How it works: the question is turned into a vector (an Embedder); the vectors of earlier questions
// are kept in a VectorIndex; an earlier answer is reused when its question's vector is at least
// `threshold` similar (cosine similarity) to the new one.
//
// Questions are only compared inside a "scope": a string the caller builds from everything that must
// be identical for two answers to be interchangeable (team, model, system prompt, max_tokens ...).
// Each scope has its own index, so one team's questions can never find another team's answers and
// busy scopes cannot crowd out quiet ones.
//
// This class never throws on a failing model: embed() returns nothing instead, and stays quiet for a
// while (error_cooldown) so a model that is down does not slow down every request with a timeout.
//
// Thread-safe. The embedding itself (the slow part) runs without holding the lock.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include "llmgate/provider/provider.h"
#include "llmgate/semantic/embedder.h"
#include "llmgate/semantic/hnsw_index.h"
#include "llmgate/semantic/vector.h"
#include "llmgate/semantic/vector_index.h"
#include "llmgate/util/clock.h"

namespace llmgate {

// How the earlier questions of a scope are searched: compare with every one (exact, fine up to a few
// thousand questions per scope) or through an HNSW graph (approximate, faster for many more).
enum class SemanticIndexKind { BruteForce, Hnsw };

struct SemanticCacheOptions {
    SemanticIndexKind index = SemanticIndexKind::BruteForce;
    semantic::HnswOptions hnsw;  // used when index is Hnsw
    float threshold = 0.92F;  // 0 < threshold <= 1; higher = stricter (1 = only identical meaning-vectors)
    std::size_t capacity = 1000;  // most answers kept, over all scopes; the oldest go first
    std::chrono::milliseconds ttl = std::chrono::seconds(600);
    // After the embedder fails, embed() returns nothing for this long without calling it again.
    std::chrono::milliseconds error_cooldown = std::chrono::seconds(30);
};

struct SemanticCacheStats {
    std::uint64_t hits = 0;          // find() returned an answer
    std::uint64_t misses = 0;        // find() looked and found nothing close enough
    std::uint64_t embed_errors = 0;  // the embedder failed (each one starts a cooldown)
    std::uint64_t embed_skipped = 0; // embed() did nothing because of a cooldown
};

class SemanticCache {
public:
    // Throws std::invalid_argument for a null embedder, a threshold outside (0, 1], a zero capacity
    // or a ttl / cooldown that is not positive.
    SemanticCache(std::unique_ptr<semantic::Embedder> embedder, SemanticCacheOptions options,
                  Clock clock = real_clock());

    // The vector for `text`, or nothing when it cannot be had: the text is blank or has no usable
    // vector, the embedder failed, or a cooldown after an earlier failure is running.
    // If `problem` is given it is set to the embedder's error message when (and only when) the
    // embedder itself failed on this call, and cleared otherwise, so the caller can log it. The
    // message never contains the text.
    std::optional<semantic::Embedding> embed(const std::string& text, std::string* problem = nullptr);

    // The newest-stored answer among the closest earlier questions in `scope` that is similar enough
    // and not expired. Nothing if the vector has the wrong size or is unusable.
    std::optional<ChatResponse> find(const std::string& scope, const semantic::Embedding& vector);

    // Remembers `response` as the answer to the question with this vector. If the same question is
    // already stored (similarity ~1) its answer is replaced instead of storing a second copy.
    // Ignores unusable vectors and vectors whose size differs from the first one stored.
    void put(const std::string& scope, const semantic::Embedding& vector, const ChatResponse& response);

    std::size_t size() const;
    SemanticCacheStats stats() const;
    std::string embedder_name() const { return embedder_->name(); }

private:
    struct Entry {
        std::string scope;
        ChatResponse response;
        TimePoint expires;
        std::list<std::uint64_t>::iterator order_pos;  // place in order_
    };
    struct Scope {
        std::unique_ptr<semantic::VectorIndex> index;
    };

    std::unique_ptr<semantic::VectorIndex> make_index() const;
    void erase_locked(std::uint64_t id);
    void drop_expired_locked(TimePoint now);

    std::unique_ptr<semantic::Embedder> embedder_;
    const SemanticCacheOptions options_;
    const Clock clock_;

    mutable std::mutex mutex_;
    std::size_t dimensions_ = 0;  // set by the first put()
    std::uint64_t next_id_ = 1;
    std::unordered_map<std::string, Scope> scopes_;
    std::unordered_map<std::uint64_t, Entry> entries_;
    std::list<std::uint64_t> order_;  // oldest first; same order as expiry because ttl is fixed
    TimePoint embed_disabled_until_{};
    bool embed_disabled_ = false;
    SemanticCacheStats stats_;
};

}  // namespace llmgate
