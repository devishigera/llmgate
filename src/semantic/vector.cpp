#include "llmgate/semantic/vector.h"

#include <cmath>
#include <stdexcept>

namespace llmgate::semantic {

float dot(const Embedding& a, const Embedding& b) {
    if (a.size() != b.size()) {
        throw std::invalid_argument("vectors have different sizes (" + std::to_string(a.size()) + " and " +
                                    std::to_string(b.size()) + ")");
    }
    float sum = 0;
    for (std::size_t i = 0; i < a.size(); ++i) sum += a[i] * b[i];
    return sum;
}

float norm(const Embedding& v) { return std::sqrt(dot(v, v)); }

bool normalize(Embedding& v) {
    if (v.empty()) return false;
    const float length = norm(v);
    if (!std::isfinite(length) || length == 0) return false;
    for (float& x : v) x /= length;
    return true;
}

float cosine_similarity(const Embedding& a, const Embedding& b) {
    const float d = dot(a, b);  // checks the sizes
    const float na = norm(a);
    const float nb = norm(b);
    if (na == 0 || nb == 0) return 0;
    return d / (na * nb);
}

}  // namespace llmgate::semantic
