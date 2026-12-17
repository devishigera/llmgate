#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "llmgate/auth/key_store.h"
#include "llmgate/budget/budget_tracker.h"
#include "llmgate/cache/lru_cache.h"
#include "llmgate/cache/semantic_cache.h"
#include "llmgate/config/config.h"
#include "llmgate/limiter/token_bucket.h"
#include "llmgate/metrics/gateway_metrics.h"
#include "llmgate/provider/router.h"
#include "llmgate/server/http_types.h"
#include "llmgate/util/logger.h"

namespace llmgate {

using ChatCache = LruCache<std::string, ChatResponse>;

// Handles POST /v1/chat. Every request goes through the same pipeline:
//
//   1. authenticate the API key            -> 401 unauthorized
//   2. parse and validate the JSON body    -> 400 bad_request
//   3. rate limit this key                 -> 429 rate_limited (+ retry-after)
//   3a. safety checks (if enabled)         -> 400 pii_detected / prompt_rejected, or the
//                                             prompt is changed: personal data is replaced by
//                                             [EMAIL], [PHONE] ... before anything else sees it
//   3b. daily token budget (if enabled)    -> 429 budget_exceeded (+ retry-after)
//   4. look in the cache                   -> 200 (cached: true)
//   4b. semantic cache (if enabled): for a single question, an earlier answer to a question that
//       means the same                     -> 200 (cached: true)
//   5. ask the provider router            -> 200 (cached: false)
//        (circuit breaker, retry and failover happen inside the router)
//                                             502 provider_unavailable (none could be tried)
//                                             502 provider_error / 504 provider_timeout
//
// With "stream": true the same pipeline runs up to the cache, so errors before the
// answer starts (401, 400, 429) are ordinary error responses. Then the answer is
// sent as Server-Sent Events (content-type text/event-stream) while the provider
// writes it:
//
//     : stream                                  (a comment, sent first so headers go out at once)
//     event: delta  data: {"content":"Hel"}      (any number of these)
//     event: done   data: {"model":...,"provider":...,"usage":{...},"cached":false}
//   or
//     event: error  data: {"error":{"code":"provider_error","message":"..."}}
//
// Once the 200 header is sent the status cannot change, so a provider failure,
// even before the first word, arrives as an "error" event. A cache hit is replayed
// as one "delta" and a "done" with cached:true. If the client disconnects, the
// provider call is abandoned and the tokens produced so far are still counted.
//
// The handler only uses references, so whoever creates it (main, or a test)
// owns the dependencies and must keep them alive as long as the handler.
class ChatHandler {
public:
    ChatHandler(const KeyStore& keys, RateLimiter& limiter, ChatCache& cache,
                ProviderRouter& router, BudgetTracker* budget = nullptr,
                GatewayMetrics* metrics = nullptr, Logger* logger = nullptr);

    // Gives every response an x-request-id header and (if there is a logger)
    // writes one log line per request.
    HttpResponse handle(const HttpRequest& request);

    // Turns the prompt safety checks on (they are off by default). Call it before the
    // server starts: it is not safe to change while requests are being handled.
    void set_safety(const SafetyConfig& safety) { safety_ = safety; }

    // Turns on the semantic cache (off by default); `cache` must outlive the handler. Call it before
    // the server starts. See SemanticCache and docs/semantic-cache.md.
    void set_semantic_cache(SemanticCache* cache) { semantic_ = cache; }

private:
    struct StreamResult;  // what a streamed answer turned out to be (defined in the .cpp)

    // What the pipeline learned about a request, for the log line.
    struct RequestInfo {
        std::shared_ptr<StreamResult> stream;  // set only for streaming requests
        std::string team;      // empty until the key is accepted
        bool cache_hit = false;
        std::string provider;  // who produced the answer (empty if nobody did)
        bool semantic_hit = false;                  // the answer came from the semantic cache
        long long pii_redactions = 0;               // how many pieces of personal data were found
        std::vector<std::string> injection_rules;   // names of injection rules that matched
    };

    // What is needed to remember an answer in the semantic cache after the provider has given it.
    struct SemanticSlot {
        std::string scope;
        semantic::Embedding vector;
    };

    HttpResponse handle_impl(const HttpRequest& request, RequestInfo& info);
    // The two ways a streaming request is answered (see the comment on the class).
    HttpResponse stream_cached(const ChatResponse& hit, RequestInfo& info);
    HttpResponse stream_from_provider(const ChatRequest& chat, const KeyConfig& key,
                                      const std::string& cache_key,
                                      std::optional<SemanticSlot> slot, RequestInfo& info);
    // Metrics and the log line, once the outcome is known (for a stream: when it has ended).
    void finish(const std::string& request_id, int status,
                std::chrono::steady_clock::time_point started, TimePoint metrics_started,
                const RequestInfo& info);

    const KeyStore& keys_;
    RateLimiter& limiter_;
    ChatCache& cache_;
    ProviderRouter& router_;
    BudgetTracker* budget_;    // may be null: budgets are not enforced then
    GatewayMetrics* metrics_;  // may be null: nothing is measured then
    Logger* logger_;           // may be null: nothing is logged then
    SafetyConfig safety_;      // all "off" unless set_safety() was called
    SemanticCache* semantic_ = nullptr;  // null: no semantic cache
};

}  // namespace llmgate
