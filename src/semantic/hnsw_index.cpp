#include "llmgate/semantic/hnsw_index.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <string>

namespace llmgate::semantic {

namespace {

constexpr int kMaxLayer = 16;

// A search needs to remember which nodes it has already looked at. Clearing an array of n flags for
// every search would cost as much as the search; instead each search uses a fresh "epoch" number and
// a node counts as seen when its flag holds the current epoch. One array per thread.
struct SeenMarks {
    std::vector<std::uint32_t> marks;
    std::uint32_t epoch = 0;

    void begin(std::size_t nodes) {
        if (marks.size() < nodes) marks.resize(nodes, 0);
        if (++epoch == 0) {  // wrapped around: forget everything
            std::fill(marks.begin(), marks.end(), 0);
            epoch = 1;
        }
    }
    bool seen(std::uint32_t slot) const { return marks[slot] == epoch; }
    void mark(std::uint32_t slot) { marks[slot] = epoch; }
};

SeenMarks& thread_marks() {
    thread_local SeenMarks marks;
    return marks;
}

}  // namespace

HnswIndex::HnswIndex(std::size_t dimensions, HnswOptions options)
    : dimensions_(dimensions),
      options_(options),
      level_scale_(1.0 / std::log(static_cast<double>(std::max<std::size_t>(options.m, 2)))),
      rng_(options.seed) {
    if (dimensions == 0) throw std::invalid_argument("an index needs at least 1 dimension");
    if (options.m < 2 || options.m > 64) throw std::invalid_argument("hnsw: m must be between 2 and 64");
    if (options.ef_construction < options.m) {
        throw std::invalid_argument("hnsw: ef_construction must be at least m");
    }
    if (options.ef_search < 1) throw std::invalid_argument("hnsw: ef_search must be at least 1");
}

float HnswIndex::similarity(const float* a, const float* b) const {
    float s = 0;
    for (std::size_t i = 0; i < dimensions_; ++i) s += a[i] * b[i];
    return s;
}

int HnswIndex::random_level() {
    // u in (0, 1], built by hand because std::uniform_real_distribution differs between standard libraries.
    const double u = (static_cast<double>(rng_() >> 11) + 1.0) / 9007199254740992.0;
    const int level = static_cast<int>(std::floor(-std::log(u) * level_scale_));
    return std::min(level, kMaxLayer);
}

// Walks the graph of one layer from the entry points, keeping the `ef` best nodes seen. Removed nodes
// are walked through like any other. Returns them best first.
std::vector<HnswIndex::Candidate> HnswIndex::search_layer(const float* query,
                                                          const std::vector<std::uint32_t>& entries,
                                                          std::size_t ef, int layer) const {
    SeenMarks& seen = thread_marks();
    seen.begin(nodes_.size());

    auto worse = [](const Candidate& a, const Candidate& b) { return a.score < b.score; };
    auto better = [](const Candidate& a, const Candidate& b) { return a.score > b.score; };
    std::priority_queue<Candidate, std::vector<Candidate>, decltype(worse)> to_visit(worse);    // best on top
    std::priority_queue<Candidate, std::vector<Candidate>, decltype(better)> found(better);     // worst on top

    for (std::uint32_t slot : entries) {
        if (seen.seen(slot)) continue;
        seen.mark(slot);
        const Candidate c{similarity(query, row(slot)), slot};
        to_visit.push(c);
        found.push(c);
        if (found.size() > ef) found.pop();
    }

    while (!to_visit.empty()) {
        const Candidate current = to_visit.top();
        to_visit.pop();
        if (found.size() >= ef && current.score < found.top().score) break;  // nothing nearby can improve the result

        for (std::uint32_t next : nodes_[current.slot].links[static_cast<std::size_t>(layer)]) {
            if (seen.seen(next)) continue;
            seen.mark(next);
            const float s = similarity(query, row(next));
            if (found.size() < ef || s > found.top().score) {
                to_visit.push({s, next});
                found.push({s, next});
                if (found.size() > ef) found.pop();
            }
        }
    }

    std::vector<Candidate> out(found.size());
    for (std::size_t i = out.size(); i-- > 0;) {
        out[i] = found.top();
        found.pop();
    }
    return out;  // popped worst first into the back: best first
}

// Picks up to `m` neighbours out of candidates (sorted best first). A candidate is only taken when it
// is closer to the query than to every neighbour taken so far: that spreads the links in different
// directions instead of piling them into one cluster. Leftover room is filled with the best skipped.
std::vector<std::uint32_t> HnswIndex::select_neighbors(const std::vector<Candidate>& best_first,
                                                       std::size_t m) const {
    std::vector<std::uint32_t> chosen;
    std::vector<std::uint32_t> skipped;
    chosen.reserve(m);
    for (const Candidate& c : best_first) {
        if (chosen.size() >= m) break;
        bool spread = true;
        for (std::uint32_t other : chosen) {
            if (similarity(row(c.slot), row(other)) > c.score) {
                spread = false;
                break;
            }
        }
        (spread ? chosen : skipped).push_back(c.slot);
    }
    for (std::size_t i = 0; i < skipped.size() && chosen.size() < m; ++i) chosen.push_back(skipped[i]);
    return chosen;
}

void HnswIndex::shrink_links(std::uint32_t slot, int layer) {
    auto& links = nodes_[slot].links[static_cast<std::size_t>(layer)];
    std::vector<Candidate> candidates;
    candidates.reserve(links.size());
    for (std::uint32_t other : links) candidates.push_back({similarity(row(slot), row(other)), other});
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) { return a.score > b.score; });
    links = select_neighbors(candidates, layer == 0 ? options_.m * 2 : options_.m);
}

void HnswIndex::insert_locked(std::uint64_t id, const float* unit) {
    const auto slot = static_cast<std::uint32_t>(nodes_.size());
    const int level = random_level();

    data_.insert(data_.end(), unit, unit + dimensions_);
    Node node;
    node.id = id;
    node.links.assign(static_cast<std::size_t>(level) + 1, {});
    nodes_.push_back(std::move(node));
    slot_of_[id] = slot;
    ++live_;

    if (top_layer_ < 0) {  // the first node
        entry_ = slot;
        top_layer_ = level;
        return;
    }

    std::vector<std::uint32_t> entries{entry_};
    // The express lanes above this node's top layer: only find a good place to descend from.
    for (int layer = top_layer_; layer > level; --layer) {
        entries = {search_layer(unit, entries, 1, layer).front().slot};
    }
    for (int layer = std::min(level, top_layer_); layer >= 0; --layer) {
        const std::vector<Candidate> found = search_layer(unit, entries, options_.ef_construction, layer);
        const std::vector<std::uint32_t> neighbors = select_neighbors(found, options_.m);
        nodes_[slot].links[static_cast<std::size_t>(layer)] = neighbors;
        const std::size_t cap = layer == 0 ? options_.m * 2 : options_.m;
        for (std::uint32_t n : neighbors) {
            auto& back = nodes_[n].links[static_cast<std::size_t>(layer)];
            back.push_back(slot);
            if (back.size() > cap) shrink_links(n, layer);
        }
        entries.clear();
        for (const Candidate& c : found) entries.push_back(c.slot);
    }
    if (level > top_layer_) {
        entry_ = slot;
        top_layer_ = level;
    }
}

void HnswIndex::clear_graph_locked() {
    data_.clear();
    nodes_.clear();
    slot_of_.clear();
    entry_ = 0;
    top_layer_ = -1;
    live_ = 0;
}

void HnswIndex::rebuild_locked() {
    std::vector<std::uint64_t> ids;
    std::vector<float> vectors;
    ids.reserve(live_);
    vectors.reserve(live_ * dimensions_);
    for (std::uint32_t slot = 0; slot < nodes_.size(); ++slot) {
        if (nodes_[slot].removed) continue;
        ids.push_back(nodes_[slot].id);
        vectors.insert(vectors.end(), row(slot), row(slot) + dimensions_);
    }
    clear_graph_locked();
    for (std::size_t i = 0; i < ids.size(); ++i) insert_locked(ids[i], vectors.data() + i * dimensions_);
}

void HnswIndex::remove_locked(std::uint32_t slot) {
    nodes_[slot].removed = true;
    slot_of_.erase(nodes_[slot].id);
    --live_;
    if (live_ == 0) {
        clear_graph_locked();
    } else if (nodes_.size() - live_ > live_ && nodes_.size() - live_ >= 32) {
        rebuild_locked();  // more than half of the graph is leftovers
    }
}

void HnswIndex::add(std::uint64_t id, const Embedding& vector) {
    if (vector.size() != dimensions_) {
        throw std::invalid_argument("vector has " + std::to_string(vector.size()) +
                                    " dimensions, the index expects " + std::to_string(dimensions_));
    }
    Embedding unit = vector;
    if (!normalize(unit)) throw std::invalid_argument("vector is all zeros or not finite");

    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (auto it = slot_of_.find(id); it != slot_of_.end()) remove_locked(it->second);
    insert_locked(id, unit.data());
}

bool HnswIndex::remove(std::uint64_t id) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto it = slot_of_.find(id);
    if (it == slot_of_.end()) return false;
    remove_locked(it->second);
    return true;
}

std::vector<SearchHit> HnswIndex::search(const Embedding& query, std::size_t k) const {
    if (query.size() != dimensions_) {
        throw std::invalid_argument("query has " + std::to_string(query.size()) +
                                    " dimensions, the index expects " + std::to_string(dimensions_));
    }
    Embedding unit = query;
    if (k == 0 || !normalize(unit)) return {};

    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (live_ == 0) return {};

    std::vector<std::uint32_t> entries{entry_};
    for (int layer = top_layer_; layer > 0; --layer) {
        entries = {search_layer(unit.data(), entries, 1, layer).front().slot};
    }
    // Leftovers take up room among the candidates, so look at a few more when there are many.
    const std::size_t leftovers = nodes_.size() - live_;
    const std::size_t ef = std::max(options_.ef_search, k) + std::min(leftovers, k);
    const std::vector<Candidate> found = search_layer(unit.data(), entries, ef, 0);

    std::vector<SearchHit> hits;
    hits.reserve(found.size());
    for (const Candidate& c : found) {
        if (!nodes_[c.slot].removed) hits.push_back({nodes_[c.slot].id, c.score});
    }
    std::sort(hits.begin(), hits.end(), [](const SearchHit& a, const SearchHit& b) {
        return a.score > b.score || (a.score == b.score && a.id < b.id);
    });
    if (hits.size() > k) hits.resize(k);
    return hits;
}

std::size_t HnswIndex::size() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return live_;
}

std::size_t HnswIndex::leftovers() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return nodes_.size() - live_;
}

}  // namespace llmgate::semantic
