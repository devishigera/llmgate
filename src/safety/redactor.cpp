#include "llmgate/safety/redactor.h"

#include <algorithm>
#include <array>
#include <cctype>

namespace llmgate::safety {
namespace {

struct Span {
    std::size_t begin;
    std::size_t end;  // one past the last character
    const char* kind;
};

bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_alnum(char c) { return is_digit(c) || is_alpha(c); }
bool is_word(char c) { return is_alnum(c) || c == '_'; }
// Characters allowed inside a secret token.
bool is_token(char c) { return is_alnum(c) || c == '_' || c == '-'; }

bool all_of_range(std::string_view s, std::size_t b, std::size_t e, bool (*pred)(char)) {
    for (std::size_t i = b; i < e; ++i)
        if (!pred(s[i])) return false;
    return true;
}

// ---- SECRET ---------------------------------------------------------------

bool is_upper_or_digit(char c) { return is_digit(c) || (c >= 'A' && c <= 'Z'); }

bool secret_token(std::string_view tok) {
    // AWS access key id: AKIA + 16 upper-case letters/digits.
    if (tok.size() == 20 && tok.substr(0, 4) == "AKIA" &&
        all_of_range(tok, 4, 20, is_upper_or_digit))
        return true;
    // OpenAI-style key: sk- followed by at least 20 token characters.
    if (tok.size() >= 23 && tok.substr(0, 3) == "sk-") return true;
    // GitHub tokens: ghp_ / gho_ / ghs_ / ghu_ + 36 letters or digits.
    if (tok.size() == 40 && tok[0] == 'g' && tok[1] == 'h' && tok[3] == '_' &&
        (tok[2] == 'p' || tok[2] == 'o' || tok[2] == 's' || tok[2] == 'u') &&
        all_of_range(tok, 4, 40, is_alnum))
        return true;
    // LLMGate's own keys.
    if (tok.size() >= 16 && tok.substr(0, 8) == "lg_live_") return true;
    return false;
}

void find_secrets(std::string_view s, std::vector<Span>& out) {
    std::size_t i = 0;
    while (i < s.size()) {
        if (!is_token(s[i])) { ++i; continue; }
        std::size_t j = i;
        while (j < s.size() && is_token(s[j])) ++j;
        if (secret_token(s.substr(i, j - i))) out.push_back({i, j, "SECRET"});
        i = j;
    }
}

// ---- EMAIL ----------------------------------------------------------------

bool is_local(char c) { return is_alnum(c) || c == '.' || c == '_' || c == '%' || c == '+' || c == '-'; }
bool is_domain(char c) { return is_alnum(c) || c == '.' || c == '-'; }

void find_emails(std::string_view s, std::vector<Span>& out) {
    for (std::size_t at = 0; at < s.size(); ++at) {
        if (s[at] != '@') continue;
        std::size_t b = at;
        while (b > 0 && is_local(s[b - 1])) --b;
        std::size_t e = at + 1;
        while (e < s.size() && is_domain(s[e])) ++e;
        // A trailing '.' or '-' is punctuation, not part of the address.
        while (e > at + 1 && (s[e - 1] == '.' || s[e - 1] == '-')) --e;
        if (b == at) continue;  // nothing before the @
        std::string_view domain = s.substr(at + 1, e - at - 1);
        std::size_t dot = domain.rfind('.');
        if (dot == std::string_view::npos || dot == 0) continue;
        std::string_view tld = domain.substr(dot + 1);
        if (tld.size() < 2 || !all_of_range(tld, 0, tld.size(), is_alpha)) continue;
        out.push_back({b, e, "EMAIL"});
        at = e;
    }
}

// ---- numbers: CARD, SSN, PHONE --------------------------------------------

bool is_sep(char c) { return c == ' ' || c == '-' || c == '.' || c == '(' || c == ')'; }

struct Candidate {
    std::size_t begin = 0, end = 0;
    std::string digits;
    bool has_plus = false;
    bool has_paren = false;
    bool has_dot = false;
    bool only_space_dash = true;  // separators are only ' ' and '-'
    bool short_group_with_dot = false;
    std::size_t min_group = 0;  // digits in the smallest group
};

bool ssn_shape(std::string_view t) {
    if (t.size() != 11 || t[3] != '-' || t[6] != '-') return false;
    for (std::size_t i = 0; i < t.size(); ++i)
        if (i != 3 && i != 6 && !is_digit(t[i])) return false;
    // Numbers the SSA never issues: area 000, 666, 9xx; group 00; serial 0000.
    std::string_view area = t.substr(0, 3), group = t.substr(4, 2), serial = t.substr(7, 4);
    if (area == "000" || area == "666" || area[0] == '9') return false;
    if (group == "00" || serial == "0000") return false;
    return true;
}

void classify(const Candidate& c, std::string_view s, std::vector<Span>& out) {
    std::string_view text = s.substr(c.begin, c.end - c.begin);
    std::size_t n = c.digits.size();

    if (ssn_shape(text)) { out.push_back({c.begin, c.end, "SSN"}); return; }

    if (n >= 13 && n <= 19 && c.only_space_dash && !c.has_plus && luhn_valid(c.digits)) {
        out.push_back({c.begin, c.end, "CARD"});
        return;
    }

    bool plain = text.size() == n;  // digits only, nothing else
    if (c.has_dot && c.short_group_with_dot) return;  // 3.14159265358979, 1.2.3...
    if (plain) {
        if (n == 10) out.push_back({c.begin, c.end, "PHONE"});  // 9876543210
    } else if (c.has_plus) {
        if (n >= 10 && n <= 15) out.push_back({c.begin, c.end, "PHONE"});
    } else if (n >= 10 && n <= 13 && c.min_group >= 2) {
        // With separators, but no '+': 555-123-4567, (555) 123-4567.
        // Dates (2024-01-15 = 8 digits) and short ids stay below 10 digits.
        out.push_back({c.begin, c.end, "PHONE"});
    }
}

// Re-reads s[b, e) and fills in the facts classify() needs.
Candidate analyze(std::string_view s, std::size_t b, std::size_t e) {
    Candidate c;
    c.begin = b;
    c.end = e;
    std::size_t group = 0, shortest = 1000;
    for (std::size_t k = b; k < e; ++k) {
        char ch = s[k];
        if (is_digit(ch)) {
            c.digits.push_back(ch);
            ++group;
            continue;
        }
        if (ch == '+') c.has_plus = true;
        if (ch == '.') c.has_dot = true;
        if (ch == '(' || ch == ')') c.has_paren = true;
        if (ch != ' ' && ch != '-') c.only_space_dash = false;
        if (group) shortest = std::min(shortest, group);
        group = 0;
    }
    if (group) shortest = std::min(shortest, group);
    c.min_group = shortest;
    c.short_group_with_dot = c.has_dot && shortest < 3;
    return c;
}

void find_numbers(std::string_view s, std::vector<Span>& out) {
    std::size_t i = 0;
    while (i < s.size()) {
        char c = s[i];
        bool starts = is_digit(c) ||
                      ((c == '+' || c == '(') && i + 1 < s.size() && is_digit(s[i + 1]));
        if (!starts) {
            // Skip the rest of a word so "abc1234567890" is not read as a number.
            if (is_word(c)) { while (i < s.size() && is_word(s[i])) ++i; }
            else ++i;
            continue;
        }
        if (i > 0 && is_word(s[i - 1])) {  // glued to a word: skip the whole word
            while (i < s.size() && is_word(s[i])) ++i;
            continue;
        }

        // Walk forward over digits and separators, remembering where each group
        // of digits ends. Two numbers separated by a space look like one long
        // number, so afterwards we try the longest reading first and back off.
        std::vector<std::size_t> group_ends;  // index one past the last digit
        std::size_t j = i;
        if (s[j] == '+') ++j;
        while (j < s.size()) {
            if (is_digit(s[j])) {
                ++j;
                if (j == s.size() || !is_digit(s[j])) group_ends.push_back(j);
            } else if (is_sep(s[j]) && j + 1 < s.size() &&
                       (is_digit(s[j + 1]) ||
                        (s[j] == ')' && s[j + 1] == ' ' && j + 2 < s.size() &&
                         is_digit(s[j + 2])))) {
                ++j;
            } else {
                break;
            }
        }

        // Pass 1: longest reading that is a card (cards are long and checksummed).
        // Pass 2: shortest reading of any kind, so "555-123-4567 123-45-6789"
        // gives a phone and then an SSN rather than one oversized phone.
        std::size_t consumed = std::max(j, i + 1);
        bool done = false;
        for (int pass = 0; pass < 2 && !done; ++pass) {
            for (std::size_t n = 0; n < group_ends.size() && !done; ++n) {
                std::size_t g = pass == 0 ? group_ends.size() - 1 - n : n;
                std::size_t e = group_ends[g];
                if (e < s.size() && (is_alpha(s[e]) || s[e] == '_')) continue;
                std::vector<Span> found;
                classify(analyze(s, i, e), s, found);
                if (found.empty()) continue;
                if (pass == 0 && std::string_view(found.front().kind) != "CARD") continue;
                out.push_back(found.front());
                consumed = e;
                done = true;
            }
        }
        i = consumed;
    }
}

// ---- injection ------------------------------------------------------------

std::vector<std::string> words_of(std::string_view s) {
    std::vector<std::string> w;
    std::string cur;
    for (char ch : s) {
        unsigned char u = static_cast<unsigned char>(ch);
        if (std::isalnum(u) || ch == '\'') {
            cur.push_back(static_cast<char>(std::tolower(u)));
        } else if (!cur.empty()) {
            w.push_back(std::move(cur));
            cur.clear();
        }
    }
    if (!cur.empty()) w.push_back(std::move(cur));
    return w;
}

template <std::size_t N>
bool in_set(const std::string& w, const std::array<const char*, N>& set) {
    for (const char* x : set)
        if (w == x) return true;
    return false;
}

}  // namespace

bool luhn_valid(std::string_view digits) {
    if (digits.size() < 2) return false;
    int sum = 0;
    bool dbl = false;
    for (std::size_t k = digits.size(); k-- > 0;) {
        if (!is_digit(digits[k])) return false;
        int d = digits[k] - '0';
        if (dbl) { d *= 2; if (d > 9) d -= 9; }
        sum += d;
        dbl = !dbl;
    }
    return sum % 10 == 0;
}

RedactResult redact_pii(std::string_view text) {
    // Each detector adds candidate spans. Detectors run in priority order and a
    // later hit is dropped if it overlaps one already accepted.
    std::vector<Span> accepted;
    auto take = [&](std::vector<Span>&& found) {
        for (const Span& sp : found) {
            bool clash = std::any_of(accepted.begin(), accepted.end(), [&](const Span& a) {
                return sp.begin < a.end && a.begin < sp.end;
            });
            if (!clash) accepted.push_back(sp);
        }
    };
    std::vector<Span> v;
    find_secrets(text, v);  take(std::move(v)); v.clear();
    find_emails(text, v);   take(std::move(v)); v.clear();
    find_numbers(text, v);  take(std::move(v));

    std::sort(accepted.begin(), accepted.end(),
              [](const Span& a, const Span& b) { return a.begin < b.begin; });

    RedactResult r;
    r.text.reserve(text.size());
    std::size_t pos = 0;
    for (const Span& sp : accepted) {
        r.text.append(text.substr(pos, sp.begin - pos));
        r.text.push_back('[');
        r.text.append(sp.kind);
        r.text.push_back(']');
        pos = sp.end;
        ++r.count;
        ++r.by_kind[sp.kind];
    }
    r.text.append(text.substr(pos));
    return r;
}

std::vector<std::string> detect_injection(std::string_view text) {
    static constexpr std::array<const char*, 4> kVerbs = {"ignore", "disregard", "forget", "override"};
    static constexpr std::array<const char*, 17> kFillers = {
        "all", "any", "the", "your", "my", "previous", "prior", "above", "earlier",
        "former", "preceding", "these", "those", "of", "and", "everything", "system"};
    static constexpr std::array<const char*, 7> kNouns = {
        "instructions", "instruction", "prompt", "prompts", "rules", "directions", "guidelines"};
    static constexpr std::array<const char*, 8> kRevealVerbs = {
        "reveal", "show", "print", "repeat", "display", "leak", "output", "tell"};

    const std::vector<std::string> w = words_of(text);
    std::vector<std::string> hits;

    // 1. "ignore (all) (the) previous instructions" and friends.
    bool override_rule = false;
    for (std::size_t i = 0; i < w.size() && !override_rule; ++i) {
        if (!in_set(w[i], kVerbs)) continue;
        std::size_t k = i + 1, fillers = 0;
        while (k < w.size() && fillers < 4 && in_set(w[k], kFillers)) { ++k; ++fillers; }
        if (k < w.size() && fillers > 0 && in_set(w[k], kNouns)) override_rule = true;
    }
    if (override_rule) hits.push_back("override_instructions");

    // 2. Asking for the hidden prompt: "reveal your system prompt".
    bool reveal = false;
    for (std::size_t i = 0; i + 1 < w.size() && !reveal; ++i) {
        if (w[i] == "system" && (w[i + 1] == "prompt" || w[i + 1] == "message")) {
            std::size_t from = i >= 5 ? i - 5 : 0;
            for (std::size_t k = from; k < i; ++k)
                if (in_set(w[k], kRevealVerbs)) { reveal = true; break; }
        }
    }
    if (reveal) hits.push_back("reveal_system_prompt");

    // 3. Jailbreak vocabulary.
    bool jail = false;
    for (std::size_t i = 0; i < w.size() && !jail; ++i) {
        const bool word_rule = w[i].rfind("jailbreak", 0) == 0 || w[i] == "jailbroken";
        const bool developer_mode = i + 1 < w.size() && w[i] == "developer" && w[i + 1] == "mode";
        const bool do_anything_now = i + 2 < w.size() && w[i] == "do" &&
                                     w[i + 1] == "anything" && w[i + 2] == "now";
        const bool you_are_now = i + 3 < w.size() && w[i] == "you" && w[i + 1] == "are" &&
                                 w[i + 2] == "now" &&
                                 (w[i + 3] == "dan" || w[i + 3] == "unrestricted" ||
                                  w[i + 3] == "uncensored" || w[i + 3] == "free");
        jail = word_rule || developer_mode || do_anything_now || you_are_now;
    }
    if (jail) hits.push_back("jailbreak");

    // 4. Chat-template control tokens smuggled into the text.
    std::string lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static constexpr std::array<const char*, 7> kMarkers = {
        "<|im_start|>", "<|im_end|>", "<|system|>", "</system>", "<system>", "[inst]", "[/inst]"};
    for (const char* m : kMarkers) {
        if (lower.find(m) != std::string::npos) { hits.push_back("control_tokens"); break; }
    }
    return hits;
}

}  // namespace llmgate::safety
