#include "llmgate/cache/semantic_cache.h"

#include <cmath>
#include <exception>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace llmgate {

namespace {

// How many of the closest questions are looked at: a few, in case the best ones are expired.
constexpr std::size_t kLookAt = 4;

// Questions this alike are the same question: store one answer for them.
constexpr float kSameQuestion = 0.9999F;

bool blank(const std::string& text) {
    return text.find_first_not_of(" \t\r\n") == std::string::npos;
}

// Not empty, every value finite, and not all zeros.
bool usable(const semantic::Embedding& v) {
    if (v.empty()) return false;
    bool any = false;
    for (float x : v) {
        if (!std::isfinite(x)) return false;
        if (x != 0.0F) any = true;
    }
    return any;
}

}  // namespace

SemanticCache::SemanticCache(std::unique_ptr<semantic::Embedder> embedder, SemanticCacheOptions options,
                             Clock clock)
    : embedder_(std::move(embedder)), options_(options), clock_(std::move(clock)) {
    if (!embedder_) throw std::invalid_argument("SemanticCache: the embedder must not be null");
    if (!(options_.threshold > 0.0F && options_.threshold <= 1.0F)) {
        throw std::invalid_argument("SemanticCache: threshold must be above 0 and at most 1");
    }
    if (options_.capacity == 0) throw std::invalid_argument("SemanticCache: capacity must be above 0");
    if (options_.ttl <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("SemanticCache: ttl must be positive");
    }
    if (options_.error_cooldown <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("SemanticCache: error_cooldown must be positive");
    }
}

std::optional<semantic::Embedding> SemanticCache::embed(const std::string& text, std::string* problem) {
    if (problem != nullptr) problem->clear();
    if (blank(text)) return std::nullopt;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (embed_disabled_) {
            if (clock_() < embed_disabled_until_) {
                ++stats_.embed_skipped;
                return std::nullopt;
            }
            embed_disabled_ = false;
        }
    }

    try {
        semantic::Embedding v = embedder_->embed(text);  // slow: no lock held
        if (!usable(v)) return std::nullopt;             // no words in it: not a failure
        return v;
    } catch (const std::exception& e) {
        if (problem != nullptr) *problem = e.what();
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.embed_errors;
        embed_disabled_ = true;
        embed_disabled_until_ = clock_() + options_.error_cooldown;
        return std::nullopt;
    }
}

std::optional<ChatResponse> SemanticCache::find(const std::string& scope,
                                                const semantic::Embedding& vector) {
    if (!usable(vector)) return std::nullopt;

    std::lock_guard<std::mutex> lock(mutex_);
    if (dimensions_ == 0 || vector.size() != dimensions_) return std::nullopt;

    auto s = scopes_.find(scope);
    if (s == scopes_.end()) {
        ++stats_.misses;
        return std::nullopt;
    }

    const TimePoint now = clock_();
    // Copy the hits: erasing an expired entry below changes the index (and may remove the scope).
    const std::vector<semantic::SearchHit> hits = s->second.index->search(vector, kLookAt);
    for (const semantic::SearchHit& hit : hits) {
        if (hit.score < options_.threshold) break;  // best first: nothing after this is close enough
        auto e = entries_.find(hit.id);
        if (e == entries_.end()) continue;
        if (now >= e->second.expires) {
            erase_locked(hit.id);
            continue;
        }
        ++stats_.hits;
        return e->second.response;
    }
    ++stats_.misses;
    return std::nullopt;
}

void SemanticCache::put(const std::string& scope, const semantic::Embedding& vector,
                        const ChatResponse& response) {
    if (!usable(vector)) return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (dimensions_ == 0) dimensions_ = vector.size();
    if (vector.size() != dimensions_) return;

    const TimePoint now = clock_();
    drop_expired_locked(now);

    // The same question again: replace its answer. (Done before making room, so that replacing
    // never evicts some other answer.)
    if (auto s = scopes_.find(scope); s != scopes_.end()) {
        const std::vector<semantic::SearchHit> same = s->second.index->search(vector, 1);
        if (!same.empty() && same.front().score >= kSameQuestion) erase_locked(same.front().id);
    }

    while (entries_.size() >= options_.capacity && !order_.empty()) erase_locked(order_.front());

    // Looked up only now: the erasing above may have removed the scope when it became empty.
    Scope& dest = scopes_[scope];
    if (!dest.index) dest.index = make_index();

    const std::uint64_t id = next_id_++;
    dest.index->add(id, vector);
    order_.push_back(id);
    Entry entry;
    entry.scope = scope;
    entry.response = response;
    entry.expires = now + options_.ttl;
    entry.order_pos = std::prev(order_.end());
    entries_.emplace(id, std::move(entry));
}

std::unique_ptr<semantic::VectorIndex> SemanticCache::make_index() const {
    if (options_.index == SemanticIndexKind::Hnsw) {
        return std::make_unique<semantic::HnswIndex>(dimensions_, options_.hnsw);
    }
    return std::make_unique<semantic::BruteForceIndex>(dimensions_);
}

void SemanticCache::erase_locked(std::uint64_t id) {
    auto e = entries_.find(id);
    if (e == entries_.end()) return;
    auto s = scopes_.find(e->second.scope);
    if (s != scopes_.end()) {
        s->second.index->remove(id);
        if (s->second.index->size() == 0) scopes_.erase(s);
    }
    order_.erase(e->second.order_pos);
    entries_.erase(e);
}

void SemanticCache::drop_expired_locked(TimePoint now) {
    // Entries are stored in the order they expire (the ttl is the same for all).
    while (!order_.empty()) {
        auto e = entries_.find(order_.front());
        if (e == entries_.end()) {  // cannot happen; never loop forever if it does
            order_.pop_front();
            continue;
        }
        if (now < e->second.expires) break;
        erase_locked(order_.front());
    }
}

std::size_t SemanticCache::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

SemanticCacheStats SemanticCache::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

}  // namespace llmgate
