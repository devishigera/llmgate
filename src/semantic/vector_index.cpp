#include "llmgate/semantic/vector_index.h"

#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <string>

namespace llmgate::semantic {

BruteForceIndex::BruteForceIndex(std::size_t dimensions) : dimensions_(dimensions) {
    if (dimensions == 0) throw std::invalid_argument("an index needs at least 1 dimension");
}

void BruteForceIndex::add(std::uint64_t id, const Embedding& vector) {
    if (vector.size() != dimensions_) {
        throw std::invalid_argument("vector has " + std::to_string(vector.size()) +
                                    " dimensions, the index expects " + std::to_string(dimensions_));
    }
    Embedding unit = vector;
    if (!normalize(unit)) throw std::invalid_argument("vector is all zeros or not finite");

    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto it = slot_of_.find(id);
    std::size_t slot = 0;
    if (it != slot_of_.end()) {
        slot = it->second;
    } else {
        slot = ids_.size();
        ids_.push_back(id);
        data_.resize(data_.size() + dimensions_);
        slot_of_.emplace(id, slot);
    }
    std::copy(unit.begin(), unit.end(), data_.begin() + static_cast<std::ptrdiff_t>(slot * dimensions_));
}

bool BruteForceIndex::remove(std::uint64_t id) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto it = slot_of_.find(id);
    if (it == slot_of_.end()) return false;

    const std::size_t slot = it->second;
    const std::size_t last = ids_.size() - 1;
    if (slot != last) {  // move the last vector into the hole
        std::copy(data_.begin() + static_cast<std::ptrdiff_t>(last * dimensions_),
                  data_.begin() + static_cast<std::ptrdiff_t>((last + 1) * dimensions_),
                  data_.begin() + static_cast<std::ptrdiff_t>(slot * dimensions_));
        ids_[slot] = ids_[last];
        slot_of_[ids_[slot]] = slot;
    }
    ids_.pop_back();
    data_.resize(data_.size() - dimensions_);
    slot_of_.erase(it);
    return true;
}

std::vector<SearchHit> BruteForceIndex::search(const Embedding& query, std::size_t k) const {
    if (query.size() != dimensions_) {
        throw std::invalid_argument("query has " + std::to_string(query.size()) +
                                    " dimensions, the index expects " + std::to_string(dimensions_));
    }
    Embedding unit = query;
    if (k == 0 || !normalize(unit)) return {};

    std::shared_lock<std::shared_mutex> lock(mutex_);
    const std::size_t n = ids_.size();
    std::vector<SearchHit> hits(n);
    for (std::size_t slot = 0; slot < n; ++slot) {
        const float* row = data_.data() + slot * dimensions_;
        float score = 0;
        for (std::size_t i = 0; i < dimensions_; ++i) score += row[i] * unit[i];
        hits[slot] = SearchHit{ids_[slot], score};
    }
    auto better = [](const SearchHit& a, const SearchHit& b) {
        return a.score > b.score || (a.score == b.score && a.id < b.id);
    };
    const std::size_t keep = std::min(k, n);
    std::partial_sort(hits.begin(), hits.begin() + static_cast<std::ptrdiff_t>(keep), hits.end(), better);
    hits.resize(keep);
    return hits;
}

std::size_t BruteForceIndex::size() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return ids_.size();
}

}  // namespace llmgate::semantic
