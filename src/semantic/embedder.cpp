#include "llmgate/semantic/embedder.h"

#include <cmath>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <vector>

namespace llmgate::semantic {

namespace {

std::uint64_t fnv1a(const std::string& s) {
    std::uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

// Words are runs of ASCII letters and digits, lower-cased, and of any non-ASCII bytes (so text in
// other scripts is split at spaces and punctuation too). An apostrophe splits a word: "what's" is
// "what" and "s".
std::vector<std::string> words_of(const std::string& text) {
    std::vector<std::string> words;
    std::string current;
    for (unsigned char c : text) {
        const bool ascii_word = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (ascii_word || c >= 0x80) {
            current.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c));
        } else if (!current.empty()) {
            words.push_back(std::move(current));
            current.clear();
        }
    }
    if (!current.empty()) words.push_back(std::move(current));
    return words;
}

}  // namespace

HashingEmbedder::HashingEmbedder(std::size_t dimensions) : dimensions_(dimensions) {
    if (dimensions < 8) throw std::invalid_argument("HashingEmbedder needs at least 8 dimensions");
}

Embedding HashingEmbedder::embed(const std::string& text) const {
    const std::vector<std::string> words = words_of(text);

    // How often each feature occurs: single words (weight 1) and neighbouring pairs (weight 0.7).
    std::map<std::string, std::pair<int, float>> features;
    for (std::size_t i = 0; i < words.size(); ++i) {
        auto& u = features[words[i]];
        ++u.first;
        u.second = 1.0F;
        if (i + 1 < words.size()) {
            auto& b = features[words[i] + " " + words[i + 1]];
            ++b.first;
            b.second = 0.7F;
        }
    }

    Embedding v(dimensions_, 0.0F);
    for (const auto& kv : features) {
        const std::uint64_t h = fnv1a(kv.first);
        const std::size_t bucket = static_cast<std::size_t>(h % dimensions_);
        const float sign = ((h >> 40) & 1U) != 0 ? -1.0F : 1.0F;  // keeps unrelated texts near 0
        const float weight = kv.second.second * (1.0F + std::log(static_cast<float>(kv.second.first)));
        v[bucket] += sign * weight;
    }
    normalize(v);  // an all-zero result (no words) stays all zeros
    return v;
}

}  // namespace llmgate::semantic
