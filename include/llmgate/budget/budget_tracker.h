#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>

namespace llmgate {

class WriteAheadLog;

// Calendar time. Budgets reset at UTC midnight, which is a real-world
// boundary, so this is the one place where wall-clock time is correct
// (everything else uses the steady Clock from clock.h).
using WallTime = std::chrono::system_clock::time_point;
using WallClock = std::function<WallTime()>;

inline WallClock real_wall_clock() {
    return [] { return std::chrono::system_clock::now(); };
}

// Counts the tokens each API key has used today (UTC day).
//
//   can_spend()  - would this request still fit in the daily budget?
//   record()     - add the tokens a request really used
//   used_today() - how many tokens the key has used today
//
// When the UTC day changes, a key's counter starts again from zero. This
// happens lazily: each counter remembers which day it belongs to.
//
// can_spend() and record() are separate calls, so several requests that run
// at the same moment can each pass the check and together go slightly over
// the budget. The overshoot is bounded by the number of simultaneous
// requests, which is acceptable for a budget.
//
// Surviving a restart (optional): enable_persistence() attaches a write-ahead
// log. Every record() is then written to the log BEFORE the in-memory counter
// changes, and every `snapshot_every` records the whole state is written to a
// snapshot file and the log is emptied. At startup, recovery loads the snapshot
// and replays the log, so the counters come back as they were.
// If the disk fails, serving continues (a budget is not worth an outage) and
// persistence_errors() counts the failures.
//
// All methods are thread-safe.

// What recovery found; the app prints it at startup.
struct RecoveryReport {
    bool snapshot_loaded = false;
    bool snapshot_invalid = false;      // a snapshot file existed but failed its checks
    std::uint64_t snapshot_seq = 0;
    std::uint64_t wal_records_applied = 0;
    std::uint64_t wal_records_skipped = 0;   // already inside the snapshot, or unreadable
    std::uint64_t wal_bytes_discarded = 0;   // cut-off tail of a crashed write
    std::size_t keys = 0;                    // keys with usage today
};

class BudgetTracker {
public:
    explicit BudgetTracker(WallClock clock = real_wall_clock());

    bool can_spend(const std::string& key_id, long long estimated_tokens,
                   long long daily_budget) const;
    void record(const std::string& key_id, long long actual_tokens);
    long long used_today(const std::string& key_id) const;

    // Seconds until the next UTC midnight (always at least 1).
    long long seconds_until_reset() const;

    // Attaches the log (not owned; it must outlive the tracker), rebuilds the
    // counters from `snapshot_path` plus the log, and starts journaling.
    // Call once at startup, before serving. snapshot_every 0 = never automatically.
    RecoveryReport enable_persistence(WriteAheadLog& wal, std::string snapshot_path,
                                      std::uint64_t snapshot_every);

    // Writes a snapshot and empties the log. Throws std::runtime_error on disk errors.
    void snapshot();

    // Forces logged records onto the disk (called at shutdown).
    void flush();

    // How many times writing to the log or snapshot failed since start.
    std::uint64_t persistence_errors() const;

private:
    struct Usage {
        long long day = 0;   // days since 1970-01-01 (UTC)
        long long used = 0;
    };

    long long today() const;
    long long used_locked(const std::string& key_id, long long day) const;
    void apply_locked(const std::string& key_id, long long day, long long tokens);
    void snapshot_locked();

    WallClock clock_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Usage> usage_;

    // Persistence (all null/zero when it is not enabled).
    WriteAheadLog* wal_ = nullptr;
    std::string snapshot_path_;
    std::uint64_t snapshot_every_ = 0;
    std::uint64_t since_snapshot_ = 0;
    std::uint64_t last_seq_ = 0;
    std::uint64_t errors_ = 0;
};

}  // namespace llmgate
