#pragma once

#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>

namespace llmgate {

// Thrown for any problem with the configuration. The message always starts
// with "config:" and names the exact field that is wrong.
class ConfigError : public std::runtime_error {
public:
    explicit ConfigError(const std::string& message) : std::runtime_error(message) {}
};

struct RateLimitConfig {
    double burst = 10;       // bucket size (largest burst)
    double per_second = 5;   // refill rate
};

struct KeyConfig {
    std::string team;
    std::string key_sha256;  // 64 lowercase hex characters; never the raw key
    RateLimitConfig rate_limit;
    long long daily_token_budget = 100000;
};

struct ProviderConfig {
    std::string name;
    std::string type;        // "mock" or "ollama"
    std::string url;         // required for "ollama"
    int timeout_ms = 30000;
    int priority = 1;        // lower number = tried first
};

struct CacheConfig {
    std::size_t capacity = 10000;
    int ttl_seconds = 600;
};

struct BreakerConfig {
    int failure_threshold = 5;
    int cool_down_seconds = 20;
};

// Optional: keeps budget counters across restarts. An empty path turns it off.
struct WalConfig {
    std::string path;                       // e.g. "data/budget.wal"; snapshot goes to path + ".snapshot"
    std::string fsync = "interval";         // "always", "interval" or "never"
    int fsync_interval_ms = 100;            // used when fsync is "interval"
    long long snapshot_every_records = 1000;
};

// Which HTTP engine runs the gateway.
//   "httplib": the portable cpp-httplib server (thread per connection). Works everywhere.
//   "epoll":   our own event-driven server (Linux only). One thread watches all
//              connections; handlers run on `worker_threads` workers.
struct ServerConfig {
    std::string backend = "httplib";
    int worker_threads = 64;          // epoll only: how many requests can be inside a handler at once
    int max_connections = 10000;      // epoll only
    int idle_timeout_seconds = 30;    // epoll only: close connections that sit idle this long
    int request_timeout_seconds = 10; // epoll only: a request must fully arrive within this long
};

// Optional checks on the prompt text, run before it is cached or sent to a provider.
//   pii:       "off", "redact" (replace emails, phones, cards ... with [EMAIL] etc.)
//              or "block" (answer 400 pii_detected).
//   injection: "off", "flag" (only note it in the log line) or "block" (answer 400 prompt_rejected).
// Both are heuristics, not guarantees: see docs/safety.md.
struct SafetyConfig {
    std::string pii = "off";
    std::string injection = "off";
};

// Reuses an earlier answer when a new question means the same thing (see docs/semantic-cache.md).
//   embedder:   "ollama" (a real embedding model, needs Ollama running) or "hashing" (no model: matches
//               questions that use the same words, not the same meaning).
//   threshold:  how similar two questions must be, from just above 0 to 1 (cosine similarity).
//   Only single-question requests (an optional system message and one user message) use it.
struct SemanticCacheConfig {
    bool enabled = false;
    std::string embedder = "ollama";
    std::string url = "http://localhost:11434";   // ollama only
    std::string model = "nomic-embed-text";       // ollama only
    int timeout_ms = 10000;                       // ollama only: the first call after a pause waits for the model to load
    int dimensions = 256;                         // hashing only
    double threshold = 0.92;
    std::string index = "brute_force";            // "brute_force" (exact) or "hnsw" (approximate, faster for very many entries)
    std::size_t capacity = 1000;
    int ttl_seconds = 600;
};

struct Config {
    std::string listen_host = "0.0.0.0";
    int listen_port = 8080;
    std::size_t max_body_bytes = 1048576;
    CacheConfig cache;
    BreakerConfig circuit_breaker;
    WalConfig wal;
    ServerConfig server;
    SafetyConfig safety;
    SemanticCacheConfig semantic_cache;
    std::vector<ProviderConfig> providers;
    std::vector<KeyConfig> keys;
};

// Parse and validate a JSON document. Throws ConfigError on any problem.
Config load_config_from_string(const std::string& json_text);

// Read a file and parse it. Throws ConfigError (also if the file is missing).
Config load_config_from_file(const std::string& path);

// Parses "8080" style text. Returns false unless it is a whole number 1-65535.
bool parse_port(const std::string& text, int& out);

// A short human-readable summary for the startup log. It deliberately leaves
// out key hashes and provider URLs so secrets never reach the logs.
std::string describe(const Config& config);

}  // namespace llmgate
