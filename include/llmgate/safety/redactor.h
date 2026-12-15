#pragma once
// Safety helpers that look at prompt text before it leaves the gateway.
//
//   redact_pii()       finds personal data (email, phone, card, SSN, secret
//                      keys) and replaces each hit with a label such as [EMAIL].
//   detect_injection() looks for well-known prompt-injection phrases and
//                      returns the NAMES of the rules that matched.
//
// Both are plain functions: no state, no I/O, safe to call from many threads.
// They are heuristics, not guarantees (see docs/safety.md).

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace llmgate::safety {

struct RedactResult {
    std::string text;                        // input with every hit replaced
    std::size_t count = 0;                   // total number of hits
    std::map<std::string, std::size_t> by_kind;  // e.g. {"EMAIL": 2, "CARD": 1}
};

RedactResult redact_pii(std::string_view text);

// Rule names that matched, each at most once, in a fixed order. Empty = clean.
std::vector<std::string> detect_injection(std::string_view text);

// Exposed for tests: the Luhn checksum used for card numbers.
bool luhn_valid(std::string_view digits);

}  // namespace llmgate::safety
