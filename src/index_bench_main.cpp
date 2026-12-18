// llmgate_index_bench: compares the exact brute-force index with the HNSW index on made-up vectors.
//
//   llmgate_index_bench [--count N] [--dim D] [--queries Q] [--k K] [--ef E1,E2,...] [--seed S]
//
// Prints a Markdown table: how long building took, how long an average search took, and "recall@k":
// of the k truly most similar vectors (which brute force finds by definition), how many HNSW returned.
// The vectors are random clusters in a small hidden space, so the numbers show the shape of the trade-off, not what your own
// embedding model will score.

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "llmgate/semantic/hnsw_index.h"
#include "llmgate/semantic/vector_index.h"

using namespace llmgate::semantic;
using Clock = std::chrono::steady_clock;

namespace {

struct Args {
    std::size_t count = 20000;
    std::size_t dim = 128;
    std::size_t queries = 200;
    std::size_t k = 10;
    std::vector<std::size_t> ef = {10, 50, 200};
    unsigned seed = 1;
};

bool parse_number(const std::string& text, std::size_t& out) {
    if (text.empty() || text.size() > 9 || text.find_first_not_of("0123456789") != std::string::npos) return false;
    out = static_cast<std::size_t>(std::stoul(text));
    return out > 0;
}

// Returns false (after printing why) when the arguments are not usable.
bool parse_args(int argc, char** argv, Args& a) {
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--help" || flag == "-h") {
            std::cout << "usage: llmgate_index_bench [--count N] [--dim D] [--queries Q] [--k K] [--ef E1,E2,...] [--seed S]\n";
            return false;
        }
        if (i + 1 >= argc) {
            std::cerr << "error: " << flag << " needs a value\n";
            return false;
        }
        const std::string value = argv[++i];
        std::size_t n = 0;
        if (flag == "--ef") {
            a.ef.clear();
            std::stringstream ss(value);
            std::string part;
            while (std::getline(ss, part, ',')) {
                if (!parse_number(part, n)) {
                    std::cerr << "error: --ef must be whole numbers separated by commas\n";
                    return false;
                }
                a.ef.push_back(n);
            }
            if (a.ef.empty()) return false;
            continue;
        }
        if (!parse_number(value, n)) {
            std::cerr << "error: " << flag << " needs a positive whole number, got \"" << value << "\"\n";
            return false;
        }
        if (flag == "--count") a.count = n;
        else if (flag == "--dim") a.dim = n;
        else if (flag == "--queries") a.queries = n;
        else if (flag == "--k") a.k = n;
        else if (flag == "--seed") a.seed = static_cast<unsigned>(n);
        else {
            std::cerr << "error: unknown option " << flag << "\n";
            return false;
        }
    }
    return true;
}

// Real text embeddings have a few dozen "directions that matter", not hundreds, so the vectors are
// made like that: random points in a small hidden space (grouped into clusters), spread into `dim`
// dimensions by a fixed random matrix, plus a little noise. (Pure random noise in 128 dimensions would
// make every vector almost equally far from every other one, which no index can search well.)
constexpr std::size_t kHiddenDims = 16;

std::vector<Embedding> make_vectors(std::size_t count, std::size_t dim, std::size_t clusters, unsigned seed,
                                    unsigned matrix_seed) {
    std::mt19937 matrix_rng(matrix_seed);  // the same for data and queries
    std::normal_distribution<float> normal(0.0F, 1.0F);
    std::vector<Embedding> spread(kHiddenDims, Embedding(dim));
    for (auto& row : spread) {
        for (auto& x : row) x = normal(matrix_rng);
    }
    std::vector<Embedding> centers(clusters, Embedding(kHiddenDims));
    for (auto& c : centers) {
        for (auto& x : c) x = 2.0F * normal(matrix_rng);
    }

    std::mt19937 rng(seed);
    std::vector<Embedding> out(count, Embedding(dim, 0.0F));
    for (std::size_t i = 0; i < count; ++i) {
        const Embedding& c = centers[i % clusters];
        for (std::size_t h = 0; h < kHiddenDims; ++h) {
            const float z = c[h] + normal(rng);
            for (std::size_t d = 0; d < dim; ++d) out[i][d] += z * spread[h][d];
        }
        for (std::size_t d = 0; d < dim; ++d) out[i][d] += 0.1F * normal(rng);
    }
    return out;
}

double ms_since(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

}  // namespace

int main(int argc, char** argv) {
    Args a;
    if (!parse_args(argc, argv, a)) return 2;

    const std::size_t clusters = std::max<std::size_t>(10, a.count / 500);
    const auto vectors = make_vectors(a.count, a.dim, clusters, a.seed, a.seed + 7);
    const auto queries = make_vectors(a.queries, a.dim, clusters, a.seed + 1000, a.seed + 7);

    std::cout << "# Vector index benchmark\n\n"
              << a.count << " vectors, " << a.dim << " dimensions, " << clusters << " clusters, " << a.queries
              << " queries, k = " << a.k << " (made-up data)\n\n";

    BruteForceIndex exact(a.dim);
    auto t = Clock::now();
    for (std::size_t i = 0; i < vectors.size(); ++i) exact.add(i, vectors[i]);
    const double exact_build = ms_since(t);

    std::vector<std::set<std::uint64_t>> truth;
    t = Clock::now();
    for (const auto& q : queries) {
        std::set<std::uint64_t> ids;
        for (const auto& h : exact.search(q, a.k)) ids.insert(h.id);
        truth.push_back(std::move(ids));
    }
    const double exact_search = ms_since(t) * 1000.0 / static_cast<double>(queries.size());

    std::cout << "| index | build (ms) | search (µs) | speed-up | recall@" << a.k << " |\n"
              << "|---|---|---|---|---|\n";
    std::cout << std::fixed << std::setprecision(1);
    std::cout << "| brute force | " << exact_build << " | " << exact_search << " | 1.0x | 100.0% |\n";

    for (std::size_t ef : a.ef) {
        HnswOptions options;
        options.ef_search = std::max(ef, static_cast<std::size_t>(1));
        HnswIndex hnsw(a.dim, options);
        t = Clock::now();
        for (std::size_t i = 0; i < vectors.size(); ++i) hnsw.add(i, vectors[i]);
        const double build = ms_since(t);

        std::size_t found = 0;
        std::size_t wanted = 0;
        t = Clock::now();
        std::vector<std::vector<SearchHit>> answers;
        answers.reserve(queries.size());
        for (const auto& q : queries) answers.push_back(hnsw.search(q, a.k));
        const double search = ms_since(t) * 1000.0 / static_cast<double>(queries.size());
        for (std::size_t i = 0; i < answers.size(); ++i) {
            for (const auto& h : answers[i]) found += truth[i].count(h.id);
            wanted += truth[i].size();
        }
        std::cout << "| hnsw ef_search=" << ef << " | " << build << " | " << search << " | "
                  << (search > 0 ? exact_search / search : 0.0) << "x | "
                  << (wanted == 0 ? 100.0 : 100.0 * static_cast<double>(found) / static_cast<double>(wanted))
                  << "% |\n";
    }
    return 0;
}
