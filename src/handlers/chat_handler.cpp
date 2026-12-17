#include "llmgate/handlers/chat_handler.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <optional>
#include <string>

#include "llmgate/safety/redactor.h"
#include "llmgate/util/sha256.h"

namespace llmgate {

namespace {

using json = nlohmann::json;

constexpr int kDefaultMaxTokens = 256;
constexpr int kMaxAllowedTokens = 8192;

// What the client asked for, after validation.
struct ParsedRequest {
    ChatRequest chat;
    bool stream = false;
};

// Returns an empty string if the body is fine, otherwise a message that says
// what is wrong. Fills `out` on success.
std::string parse_body(const std::string& body, ParsedRequest& out) {
    json j;
    try {
        j = json::parse(body);
    } catch (const json::parse_error&) {
        return "the body is not valid JSON";
    }
    if (!j.is_object()) return "the body must be a JSON object";

    auto model = j.find("model");
    if (model == j.end() || !model->is_string() || model->get<std::string>().empty()) {
        return "\"model\" must be a non-empty string";
    }
    out.chat.model = model->get<std::string>();

    auto messages = j.find("messages");
    if (messages == j.end() || !messages->is_array() || messages->empty()) {
        return "\"messages\" must be a non-empty array";
    }
    for (std::size_t i = 0; i < messages->size(); ++i) {
        const json& m = (*messages)[i];
        const std::string where = "messages[" + std::to_string(i) + "]";
        if (!m.is_object()) return where + " must be an object";

        auto role = m.find("role");
        if (role == m.end() || !role->is_string()) return where + ".role must be a string";
        const std::string r = role->get<std::string>();
        if (r != "system" && r != "user" && r != "assistant") {
            return where + ".role must be \"system\", \"user\" or \"assistant\"";
        }

        auto content = m.find("content");
        if (content == m.end() || !content->is_string()) {
            return where + ".content must be a string";
        }
        out.chat.messages.push_back({r, content->get<std::string>()});
    }

    out.chat.max_tokens = kDefaultMaxTokens;
    if (auto it = j.find("max_tokens"); it != j.end()) {
        if (!it->is_number_integer()) return "\"max_tokens\" must be a whole number";
        const long long v = it->get<long long>();
        if (v < 1 || v > kMaxAllowedTokens) {
            return "\"max_tokens\" must be between 1 and " + std::to_string(kMaxAllowedTokens);
        }
        out.chat.max_tokens = static_cast<int>(v);
    }

    if (auto it = j.find("stream"); it != j.end()) {
        if (!it->is_boolean()) return "\"stream\" must be true or false";
        out.stream = it->get<bool>();
        out.chat.stream = out.stream;
    }
    return "";
}

// Same question from the same team gives the same key. The team is part of
// the key so one team can never be served another team's cached answer.
std::string cache_key(const std::string& team, const ChatRequest& chat) {
    json messages = json::array();
    for (const auto& m : chat.messages) {
        messages.push_back({{"role", m.role}, {"content", m.content}});
    }
    // dump() of a JSON array of objects is deterministic (object keys are sorted).
    return sha256_hex(team + "\n" + chat.model + "\n" + messages.dump() + "\n" +
                      std::to_string(chat.max_tokens));
}

// The semantic cache only handles a single question: an optional system message and one user
// message. (A longer conversation depends on its whole history, which "similar" cannot judge.)
// On success `scope` holds everything that must be identical for two answers to be
// interchangeable, and `text` the user's question. By now the text has been through the safety
// step, so personal data in it is already replaced.
bool semantic_input(const std::string& team, const ChatRequest& chat, std::string& scope,
                    std::string& text) {
    const auto& m = chat.messages;
    std::string system;
    if (m.size() == 2 && m[0].role == "system" && m[1].role == "user") {
        system = m[0].content;
    } else if (!(m.size() == 1 && m[0].role == "user")) {
        return false;
    }
    text = m.back().content;
    scope = sha256_hex("semantic\n" + team + "\n" + chat.model + "\n" + std::to_string(chat.max_tokens) +
                       "\n" + sha256_hex(system));
    return true;
}

// A cheap guess made before the call: about 4 characters per token, at least 1.
// After the call we record the real number from the provider instead.
long long estimate_request_tokens(const ChatRequest& chat) {
    long long chars = 0;
    for (const auto& m : chat.messages) chars += static_cast<long long>(m.content.size());
    return std::max(1LL, chars / 4);
}

// One Server-Sent Event. The data is one line of JSON: dump() escapes newlines.
std::string sse_event(const char* event, const json& data) {
    return std::string("event: ") + event + "\ndata: " + data.dump() + "\n\n";
}

json done_data(const ChatResponse& r, bool cached) {
    return {
        {"model", r.model},
        {"provider", r.provider},
        {"usage",
         {{"prompt_tokens", r.usage.prompt_tokens},
          {"completion_tokens", r.usage.completion_tokens},
          {"total_tokens", r.usage.total()}}},
        {"cached", cached},
    };
}

json error_data(const std::string& code, const std::string& message) {
    return {{"error", {{"code", code}, {"message", message}}}};
}

long long estimate_text_tokens(const std::string& text) {
    return text.empty() ? 0 : std::max(1LL, static_cast<long long>(text.size()) / 4);
}

HttpResponse sse_response() {
    HttpResponse r;
    r.status = 200;
    r.headers["content-type"] = "text/event-stream";
    r.headers["cache-control"] = "no-cache";
    r.headers["x-accel-buffering"] = "no";  // tell proxies such as nginx not to hold the stream back
    return r;
}

HttpResponse success(const ChatResponse& r, bool cached) {
    json body = {
        {"model", r.model},
        {"provider", r.provider},
        {"content", r.content},
        {"usage",
         {{"prompt_tokens", r.usage.prompt_tokens},
          {"completion_tokens", r.usage.completion_tokens},
          {"total_tokens", r.usage.total()}}},
        {"cached", cached},
    };
    return json_response(200, body.dump());
}

// Safety step (3a). Looks at the text of the messages, never at who sent it.
//   - Injection rules look at "user" messages only.
//   - Personal data is looked for in "user" and "assistant" messages (chat history can hold it
//     too). "system" messages are the operator's own text and are left alone.
// What was found goes into `found_pii` / `found_rules` for the log line (numbers and rule
// names only, never the text). Returns an error response if the request must be refused;
// otherwise the messages in `chat` may have been rewritten. Nothing is changed on a refusal.
std::optional<HttpResponse> apply_safety(ChatRequest& chat, const SafetyConfig& cfg,
                                         long long& found_pii,
                                         std::vector<std::string>& found_rules) {
    if (cfg.injection != "off") {
        for (const auto& m : chat.messages) {
            if (m.role != "user") continue;
            for (auto& rule : safety::detect_injection(m.content)) {
                if (std::find(found_rules.begin(), found_rules.end(), rule) == found_rules.end()) {
                    found_rules.push_back(std::move(rule));
                }
            }
        }
        if (!found_rules.empty() && cfg.injection == "block") {
            return error_response(400, "prompt_rejected",
                                  "the prompt looks like an attempt to override the model's "
                                  "instructions and was rejected");
        }
    }

    if (cfg.pii != "off") {
        std::vector<std::string> redacted;  // one entry per message, same order
        std::vector<std::string> kinds;     // which kinds were seen, for the error message
        redacted.reserve(chat.messages.size());
        for (const auto& m : chat.messages) {
            if (m.role == "system") {
                redacted.push_back(m.content);
                continue;
            }
            safety::RedactResult r = safety::redact_pii(m.content);
            found_pii += static_cast<long long>(r.count);
            for (const auto& kv : r.by_kind) {
                if (std::find(kinds.begin(), kinds.end(), kv.first) == kinds.end()) {
                    kinds.push_back(kv.first);
                }
            }
            redacted.push_back(std::move(r.text));
        }
        if (found_pii > 0 && cfg.pii == "block") {
            std::string list;
            for (const auto& k : kinds) list += (list.empty() ? "" : ", ") + k;
            return error_response(400, "pii_detected",
                                  "the prompt contains personal data (" + list +
                                      "); remove it and try again");
        }
        for (std::size_t i = 0; i < chat.messages.size(); ++i) {
            chat.messages[i].content = std::move(redacted[i]);
        }
    }
    return std::nullopt;
}

}  // namespace

// Filled in by the producer of a streamed answer; read by handle() when it has ended.
struct ChatHandler::StreamResult {
    std::string provider;
    bool cache_hit = false;
    std::string outcome = "complete";  // complete, cancelled or error
    int status = 200;                  // what this request counts as: 200, 499 (client left), 502, 504
    long long pieces = 0;
    double first_token_seconds = -1;
};

ChatHandler::ChatHandler(const KeyStore& keys, RateLimiter& limiter, ChatCache& cache,
                         ProviderRouter& router, BudgetTracker* budget, GatewayMetrics* metrics,
                         Logger* logger)
    : keys_(keys),
      limiter_(limiter),
      cache_(cache),
      router_(router),
      budget_(budget),
      metrics_(metrics),
      logger_(logger) {}

// Wraps the pipeline: request id, timing, metrics and the log line, whatever the outcome.
HttpResponse ChatHandler::handle(const HttpRequest& request) {
    const std::string request_id = generate_request_id();
    const auto started = std::chrono::steady_clock::now();
    const TimePoint metrics_started = metrics_ != nullptr ? metrics_->now() : TimePoint{};

    RequestInfo info;
    HttpResponse response = handle_impl(request, info);
    response.headers["x-request-id"] = request_id;

    if (response.stream) {
        // The answer is still to come: metrics and the log line wait until the stream has ended.
        auto producer = std::move(response.stream);
        response.stream = [this, producer, info, request_id, started, metrics_started](StreamWriter& writer) {
            producer(writer);
            RequestInfo done = info;
            done.cache_hit = info.stream->cache_hit;
            done.provider = info.stream->provider;
            finish(request_id, info.stream->status, started, metrics_started, done);
        };
        return response;
    }

    finish(request_id, response.status, started, metrics_started, info);
    return response;
}

void ChatHandler::finish(const std::string& request_id, int status,
                         std::chrono::steady_clock::time_point started, TimePoint metrics_started,
                         const RequestInfo& info) {
    if (metrics_ != nullptr) {
        metrics_->request_finished(
            status, GatewayMetrics::seconds_between(metrics_started, metrics_->now()));
        if (info.stream) metrics_->stream_finished(info.stream->outcome);
    }

    if (logger_ != nullptr) {
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
                .count();
        LogLevel level = LogLevel::Info;
        if (status >= 500) level = LogLevel::Error;
        else if (status >= 400) level = LogLevel::Warn;

        // Only ids, the team name, numbers and the provider name. Never the key, never the prompt.
        LogFields fields = LogFields::object();
        fields["request_id"] = request_id;
        fields["team"] = info.team.empty() ? LogFields(nullptr) : LogFields(info.team);
        fields["route"] = "/v1/chat";
        fields["status"] = status;
        fields["latency_ms"] = std::round(ms * 1000.0) / 1000.0;
        fields["cache_hit"] = info.cache_hit;
        fields["provider"] = info.provider.empty() ? LogFields(nullptr) : LogFields(info.provider);
        // Only when something was found, so ordinary lines stay as they were.
        if (info.semantic_hit) fields["semantic_hit"] = true;
        if (info.pii_redactions > 0) fields["pii_found"] = info.pii_redactions;
        if (!info.injection_rules.empty()) fields["injection_rules"] = info.injection_rules;
        if (info.stream) {
            fields["stream"] = true;
            fields["outcome"] = info.stream->outcome;
            fields["pieces"] = info.stream->pieces;
            fields["first_token_ms"] = info.stream->first_token_seconds < 0
                                           ? LogFields(nullptr)
                                           : LogFields(std::round(info.stream->first_token_seconds * 1e6) / 1e3);
        }
        logger_->log(level, "request", fields);
    }
}

HttpResponse ChatHandler::handle_impl(const HttpRequest& request, RequestInfo& info) {
    // 1. Authenticate
    const auto token = parse_bearer(request.header("authorization"));
    const KeyConfig* key = token ? keys_.authenticate(*token) : nullptr;
    if (key == nullptr) {
        HttpResponse r = error_response(401, "unauthorized",
                                        "missing or invalid API key; send "
                                        "\"Authorization: Bearer <key>\"");
        r.headers["www-authenticate"] = "Bearer";
        return r;
    }

    info.team = key->team;

    // 2. Validate the body
    ParsedRequest parsed;
    const std::string problem = parse_body(request.body, parsed);
    if (!problem.empty()) return error_response(400, "bad_request", problem);

    // 3. Rate limit (one bucket per key)
    if (!limiter_.allow(key->key_sha256, key->rate_limit.burst, key->rate_limit.per_second)) {
        const double wait = limiter_.retry_after_seconds(key->key_sha256);
        const long long seconds = std::max(1LL, static_cast<long long>(std::ceil(wait)));
        if (metrics_ != nullptr) metrics_->rate_limited();
        HttpResponse r = error_response(429, "rate_limited",
                                        "too many requests; retry in " +
                                            std::to_string(seconds) + " second(s)");
        r.headers["retry-after"] = std::to_string(seconds);
        return r;
    }

    // 3a. Safety checks on the prompt. This runs before the budget estimate and the cache
    //     key, so personal data never reaches the cache, the estimate or a provider.
    if (safety_.pii != "off" || safety_.injection != "off") {
        if (auto refused = apply_safety(parsed.chat, safety_, info.pii_redactions,
                                        info.injection_rules)) {
            return *refused;
        }
    }

    // 3b. Daily token budget. Checked before the cache, so a key that has
    //     used up its budget gets a clear 429 whatever it asks.
    if (budget_ != nullptr) {
        const long long estimate = estimate_request_tokens(parsed.chat);
        if (!budget_->can_spend(key->key_sha256, estimate, key->daily_token_budget)) {
            if (metrics_ != nullptr) metrics_->budget_rejected();
            HttpResponse r = error_response(429, "budget_exceeded",
                                            "the daily token budget is used up; it resets at "
                                            "00:00 UTC");
            r.headers["retry-after"] = std::to_string(budget_->seconds_until_reset());
            return r;
        }
    }

    // 4. Cache (a cache hit costs no tokens)
    const std::string ckey = cache_key(key->team, parsed.chat);
    if (auto hit = cache_.get(ckey)) {
        info.cache_hit = true;
        info.provider = hit->provider;
        if (metrics_ != nullptr) metrics_->cache_hit();
        if (parsed.stream) return stream_cached(*hit, info);
        return success(*hit, /*cached=*/true);
    }

    // 4b. Semantic cache: an earlier answer to a question that means the same. Any trouble with
    //     it (the embedding model is down, slow or confused) just means "not found": it never
    //     fails or delays the request beyond the embedder's own time limit.
    std::optional<SemanticSlot> slot;
    if (semantic_ != nullptr) {
        SemanticSlot s;
        std::string text;
        if (semantic_input(key->team, parsed.chat, s.scope, text)) {
            std::string problem;
            if (auto vector = semantic_->embed(text, &problem)) {
                s.vector = std::move(*vector);
                if (auto hit = semantic_->find(s.scope, s.vector)) {
                    info.cache_hit = true;
                    info.semantic_hit = true;
                    info.provider = hit->provider;
                    if (metrics_ != nullptr) {
                        metrics_->cache_hit();
                        metrics_->semantic_lookup("hit");
                    }
                    if (parsed.stream) return stream_cached(*hit, info);
                    return success(*hit, /*cached=*/true);
                }
                if (metrics_ != nullptr) metrics_->semantic_lookup("miss");
                slot = std::move(s);
            } else {
                // "error": the embedding model failed just now; "skipped": no vector was wanted or
                // possible (a cooldown after an earlier failure, or text with nothing to embed).
                if (metrics_ != nullptr) metrics_->semantic_lookup(problem.empty() ? "skipped" : "error");
                if (!problem.empty() && logger_ != nullptr) {
                    LogFields fields = LogFields::object();
                    fields["reason"] = problem;
                    logger_->log(LogLevel::Warn, "semantic_embed_failed", fields);
                }
            }
        }
    }
    if (metrics_ != nullptr) metrics_->cache_miss();

    if (parsed.stream) return stream_from_provider(parsed.chat, *key, ckey, std::move(slot), info);

    // 5. Providers. The router skips providers whose circuit breaker is open,
    //    retries transient failures and fails over to the next provider.
    try {
        ChatResponse response = router_.chat(parsed.chat);
        if (budget_ != nullptr) budget_->record(key->key_sha256, response.usage.total());
        if (metrics_ != nullptr) metrics_->tokens(key->team, response.usage.total());
        cache_.put(ckey, response);
        if (slot) semantic_->put(slot->scope, slot->vector, response);
        info.provider = response.provider;
        return success(response, /*cached=*/false);
    } catch (const NoProviderAvailable&) {
        return error_response(502, "provider_unavailable",
                              "the model provider is temporarily unavailable");
    } catch (const ProviderError& e) {
        if (e.timeout()) {
            return error_response(504, "provider_timeout", "the model provider took too long");
        }
        return error_response(502, "provider_error", "the model provider failed");
    } catch (const std::exception&) {
        return error_response(502, "provider_error", "the model provider failed");
    }
}

HttpResponse ChatHandler::stream_cached(const ChatResponse& hit, RequestInfo& info) {
    auto result = std::make_shared<StreamResult>();
    result->cache_hit = true;
    result->provider = hit.provider;
    info.stream = result;

    HttpResponse response = sse_response();
    response.stream = [hit, result](StreamWriter& writer) {
        bool open = writer.write(": stream\n\n");
        if (open && !hit.content.empty()) {
            open = writer.write(sse_event("delta", {{"content", hit.content}}));
            result->pieces = 1;
        }
        if (open) open = writer.write(sse_event("done", done_data(hit, /*cached=*/true)));
        if (!open) {
            result->outcome = "cancelled";
            result->status = 499;
        }
    };
    return response;
}

HttpResponse ChatHandler::stream_from_provider(const ChatRequest& chat, const KeyConfig& key,
                                               const std::string& ckey,
                                               std::optional<SemanticSlot> slot, RequestInfo& info) {
    auto result = std::make_shared<StreamResult>();
    info.stream = result;

    // Copies of everything the producer needs: it runs later, on a worker thread.
    const std::string team = key.team;
    const std::string key_hash = key.key_sha256;
    const auto begun_steady = std::chrono::steady_clock::now();

    HttpResponse response = sse_response();
    response.stream = [this, chat, team, key_hash, ckey, slot = std::move(slot), result,
                       begun_steady](StreamWriter& writer) {
        if (!writer.write(": stream\n\n")) {
            result->outcome = "cancelled";
            result->status = 499;
            return;
        }

        std::string sent;  // all the text the client has received
        auto sink = [&](const std::string& text) {
            if (result->pieces == 0) {
                result->first_token_seconds =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - begun_steady).count();
                if (metrics_ != nullptr) metrics_->first_token(result->first_token_seconds);
            }
            ++result->pieces;
            sent += text;
            return writer.write(sse_event("delta", {{"content", text}}));
        };

        // Tokens the provider produced for a stream that did not finish: still real work, so still counted.
        auto account_partial = [&] {
            if (result->pieces == 0) return;
            const long long tokens = estimate_request_tokens(chat) + estimate_text_tokens(sent);
            if (budget_ != nullptr) budget_->record(key_hash, tokens);
            if (metrics_ != nullptr) metrics_->tokens(team, tokens);
        };
        auto fail = [&](int status, const char* code, const char* message) {
            result->outcome = "error";
            result->status = status;
            writer.write(sse_event("error", error_data(code, message)));
        };

        try {
            ChatResponse answer = router_.chat_stream(chat, sink);
            if (budget_ != nullptr) budget_->record(key_hash, answer.usage.total());
            if (metrics_ != nullptr) metrics_->tokens(team, answer.usage.total());
            cache_.put(ckey, answer);
            if (slot) semantic_->put(slot->scope, slot->vector, answer);
            result->provider = answer.provider;
            if (!writer.write(sse_event("done", done_data(answer, /*cached=*/false)))) {
                result->outcome = "cancelled";  // left at the very end: the answer was complete and is cached
                result->status = 499;
            }
        } catch (const StreamCancelled&) {
            account_partial();
            result->outcome = "cancelled";
            result->status = 499;
        } catch (const StreamInterrupted& e) {
            account_partial();
            if (e.timeout()) fail(504, "provider_timeout", "the model provider stopped answering");
            else fail(502, "provider_error", "the model provider failed during the answer");
        } catch (const NoProviderAvailable&) {
            fail(502, "provider_unavailable", "the model provider is temporarily unavailable");
        } catch (const ProviderError& e) {
            if (e.timeout()) fail(504, "provider_timeout", "the model provider took too long");
            else fail(502, "provider_error", "the model provider failed");
        } catch (const std::exception&) {
            fail(502, "provider_error", "the model provider failed");
        }
    };
    return response;
}

}  // namespace llmgate
