#include "llmgate/app/app.h"

#include <chrono>

#include "llmgate/health.h"
#include "llmgate/provider/mock.h"
#include "llmgate/provider/ollama.h"
#include "llmgate/semantic/embedder.h"
#include "llmgate/semantic/ollama_embedder.h"

namespace llmgate {

namespace {

// Builds the provider a config entry describes, or nullptr for an unknown type.
std::unique_ptr<Provider> make_provider(const ProviderConfig& p) {
    if (p.type == "ollama") {
        OllamaOptions options;
        options.name = p.name;
        options.url = p.url;
        return std::make_unique<OllamaProvider>(options);
    }
    if (p.type == "mock") {
        MockOptions options;
        options.name = p.name;
        return std::make_unique<MockProvider>(options);
    }
    return nullptr;
}

// The semantic cache a config describes, or null when it is off.
std::unique_ptr<SemanticCache> make_semantic_cache(const SemanticCacheConfig& c, const Clock& clock) {
    if (!c.enabled) return nullptr;
    std::unique_ptr<semantic::Embedder> embedder;
    if (c.embedder == "ollama") {
        semantic::OllamaEmbedderOptions o;
        o.url = c.url;
        o.model = c.model;
        o.timeout_ms = c.timeout_ms;
        embedder = std::make_unique<semantic::OllamaEmbedder>(o);
    } else {
        embedder = std::make_unique<semantic::HashingEmbedder>(static_cast<std::size_t>(c.dimensions));
    }
    SemanticCacheOptions options;
    options.threshold = static_cast<float>(c.threshold);
    options.capacity = c.capacity;
    options.ttl = std::chrono::seconds(c.ttl_seconds);
    options.index = c.index == "hnsw" ? SemanticIndexKind::Hnsw : SemanticIndexKind::BruteForce;
    return std::make_unique<SemanticCache>(std::move(embedder), options, clock);
}

}  // namespace

App::App(const Config& config, const Clock& clock, WallClock wall_clock, Sleeper sleeper,
         Logger* logger)
    : keys_(config.keys),
      limiter_(clock),
      cache_(config.cache.capacity, std::chrono::seconds(config.cache.ttl_seconds), clock),
      metrics_(clock),
      providers_(RetryPolicy{}, std::move(sleeper), clock),
      budget_(std::move(wall_clock)),
      semantic_(make_semantic_cache(config.semantic_cache, clock)) {
    router_.add("GET", "/health", [](const HttpRequest&) {
        return json_response(200, health_json());
    });

    // /metrics needs no key: a Prometheus server scrapes it. Keep it on a private
    // network (see docs). The breaker states are read at the moment of the scrape.
    router_.add("GET", "/metrics", [this](const HttpRequest&) {
        for (const auto& status : providers_.status()) {
            metrics_.set_breaker_state(status.name, status.breaker);
        }
        if (wal_) metrics_.set_wal_errors(static_cast<long long>(budget_.persistence_errors()));
        HttpResponse response;
        response.status = 200;
        response.body = metrics_.render();
        response.headers["content-type"] = "text/plain; version=0.0.4; charset=utf-8";
        return response;
    });

    providers_.set_metrics(&metrics_);
    providers_.set_logger(logger);

    // Budgets that survive a restart (optional). Throws std::runtime_error if the
    // log file cannot be opened, so a typo in the path is noticed at startup.
    if (!config.wal.path.empty()) {
        WalOptions options;
        options.path = config.wal.path;
        parse_fsync_policy(config.wal.fsync, options.fsync);
        options.fsync_interval = std::chrono::milliseconds(config.wal.fsync_interval_ms);
        wal_ = std::make_unique<WriteAheadLog>(options, clock);
        const RecoveryReport r = budget_.enable_persistence(
            *wal_, config.wal.path + ".snapshot",
            static_cast<std::uint64_t>(config.wal.snapshot_every_records));
        std::string note = "budget log: recovered " + std::to_string(r.keys) + " key(s) with usage today (" +
                           (r.snapshot_loaded ? "snapshot + " : "no snapshot, ") +
                           std::to_string(r.wal_records_applied) + " log record(s))";
        notes_.push_back(note);
        if (r.snapshot_invalid) {
            notes_.push_back("WARNING budget log: the snapshot file failed its checks and was ignored");
        }
        if (r.wal_bytes_discarded > 0) {
            notes_.push_back("budget log: cut off " + std::to_string(r.wal_bytes_discarded) +
                             " byte(s) of an unfinished record (normal after a crash)");
        }
    }

    // One provider (with its own circuit breaker) per config entry. The router
    // tries them in priority order and fails over when one is down.
    for (const auto& p : config.providers) {
        std::unique_ptr<Provider> provider = make_provider(p);
        if (!provider) {
            notes_.push_back("provider '" + p.name + "' has unknown type '" + p.type + "', skipping");
            continue;
        }
        auto breaker = std::make_unique<CircuitBreaker>(
            config.circuit_breaker.failure_threshold,
            std::chrono::seconds(config.circuit_breaker.cool_down_seconds),
            /*half_open_trials=*/1, clock);
        providers_.add(std::move(provider), std::move(breaker), p.priority,
                       std::chrono::milliseconds(p.timeout_ms));
        notes_.push_back("using provider '" + p.name + "' (" + p.type + "), priority " +
                         std::to_string(p.priority));
    }

    if (keys_.size() == 0) {
        notes_.push_back("no API keys configured: /v1/chat is disabled");
        return;
    }

    usage_ = std::make_unique<UsageHandler>(keys_, budget_);
    router_.add("GET", "/v1/usage", [this](const HttpRequest& request) {
        return usage_->handle(request);
    });

    if (providers_.size() == 0) {
        notes_.push_back("no usable provider: /v1/chat is disabled");
        return;
    }

    chat_ = std::make_unique<ChatHandler>(keys_, limiter_, cache_, providers_, &budget_,
                                          &metrics_, logger);
    chat_->set_safety(config.safety);
    if (semantic_) {
        chat_->set_semantic_cache(semantic_.get());
        notes_.push_back("semantic cache on (" + semantic_->embedder_name() + ")");
    }
    router_.add("POST", "/v1/chat", [this](const HttpRequest& request) {
        return chat_->handle(request);
    });
}


void App::shutdown() {
    if (!wal_) return;
    try {
        budget_.snapshot();  // also empties the log
    } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
        // The log still holds the data; a failed final snapshot loses nothing.
    }
    try {
        budget_.flush();
    } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
        // Nothing more can be done while shutting down.
    }
}

}  // namespace llmgate
