#pragma once
// Vectors and the arithmetic on them. An "embedding" is a list of numbers that stands for the meaning
// of a text: texts that mean similar things get vectors that point in similar directions.

#include <vector>

namespace llmgate::semantic {

using Embedding = std::vector<float>;

// Throws std::invalid_argument if the sizes differ.
float dot(const Embedding& a, const Embedding& b);

// Length of the vector.
float norm(const Embedding& v);

// Scales `v` to length 1. Returns false and leaves `v` unchanged if that is impossible: the vector is
// empty, all zeros, or contains NaN or infinity.
bool normalize(Embedding& v);

// How alike the directions are: 1 same direction, 0 unrelated, -1 opposite.
// 0 if either vector is all zeros. Throws std::invalid_argument if the sizes differ.
float cosine_similarity(const Embedding& a, const Embedding& b);

}  // namespace llmgate::semantic
