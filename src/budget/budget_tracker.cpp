#include "llmgate/budget/budget_tracker.h"

#include <algorithm>
#include <cstdio>
#include <nlohmann/json.hpp>
#include <stdexcept>

#include "llmgate/budget/wal.h"

namespace llmgate {

namespace {
constexpr long long kSecondsPerDay = 24 * 60 * 60;
}

BudgetTracker::BudgetTracker(WallClock clock) : clock_(std::move(clock)) {}

long long BudgetTracker::today() const {
    const auto hours = std::chrono::duration_cast<std::chrono::hours>(clock_().time_since_epoch());
    return hours.count() / 24;
}

// Caller holds the mutex. A counter from an earlier day counts as zero.
long long BudgetTracker::used_locked(const std::string& key_id, long long day) const {
    auto it = usage_.find(key_id);
    if (it == usage_.end() || it->second.day != day) return 0;
    return it->second.used;
}

bool BudgetTracker::can_spend(const std::string& key_id, long long estimated_tokens,
                              long long daily_budget) const {
    const long long day = today();
    std::lock_guard<std::mutex> lock(mutex_);
    return used_locked(key_id, day) + std::max(0LL, estimated_tokens) <= daily_budget;
}

// Caller holds the mutex. Days only move forward: a record from an older day is ignored.
void BudgetTracker::apply_locked(const std::string& key_id, long long day, long long tokens) {
    Usage& u = usage_[key_id];
    if (day > u.day) {  // a new UTC day: start again from zero
        u.day = day;
        u.used = 0;
    }
    if (day == u.day) u.used += tokens;
}

void BudgetTracker::record(const std::string& key_id, long long actual_tokens) {
    if (actual_tokens <= 0) return;
    const long long day = today();
    std::lock_guard<std::mutex> lock(mutex_);

    // Write first, then count: this is what makes it a write-ahead log. If the
    // disk fails we keep serving (the counter below is still updated) and count the failure.
    bool logged = false;
    if (wal_ != nullptr) {
        try {
            last_seq_ = wal_->append("U " + std::to_string(day) + " " +
                                     std::to_string(actual_tokens) + " " + key_id);
            logged = true;
        } catch (const std::exception&) {
            ++errors_;
        }
    }
    apply_locked(key_id, day, actual_tokens);

    // Snapshot only AFTER the record is counted: the snapshot claims to contain
    // everything up to last_seq_, so this record must already be inside it.
    if (logged) {
        ++since_snapshot_;
        if (snapshot_every_ > 0 && since_snapshot_ >= snapshot_every_) {
            try {
                snapshot_locked();
            } catch (const std::exception&) {
                ++errors_;
            }
        }
    }
}

long long BudgetTracker::used_today(const std::string& key_id) const {
    const long long day = today();
    std::lock_guard<std::mutex> lock(mutex_);
    return used_locked(key_id, day);
}

long long BudgetTracker::seconds_until_reset() const {
    const auto seconds =
        std::chrono::duration_cast<std::chrono::seconds>(clock_().time_since_epoch()).count();
    return std::max(1LL, kSecondsPerDay - (seconds % kSecondsPerDay));
}

namespace {
constexpr const char* kSnapshotMagic = "LLMGATE-SNAPSHOT 1 ";

std::string crc_hex(const std::string& text) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08x", static_cast<unsigned>(crc32(text)));
    return buf;
}
}  // namespace

RecoveryReport BudgetTracker::enable_persistence(WriteAheadLog& wal, std::string snapshot_path,
                                                 std::uint64_t snapshot_every) {
    using json = nlohmann::json;
    std::lock_guard<std::mutex> lock(mutex_);
    RecoveryReport report;
    std::uint64_t snapshot_seq = 0;

    // 1. The snapshot: the full state as of some sequence number.
    std::string text;
    if (read_whole_file(snapshot_path, text)) {
        bool ok = false;
        const std::string magic = kSnapshotMagic;
        const std::size_t newline = text.find('\n');
        if (text.compare(0, magic.size(), magic) == 0 && newline != std::string::npos &&
            newline == magic.size() + 8) {
            const std::string expected_crc = text.substr(magic.size(), 8);
            std::string body = text.substr(newline + 1);
            if (!body.empty() && body.back() == '\n') body.pop_back();
            if (crc_hex(body) == expected_crc) {
                try {
                    const json doc = json::parse(body);
                    std::unordered_map<std::string, Usage> loaded;
                    for (const auto& e : doc.at("entries")) {
                        Usage u;
                        u.day = e.at("day").get<long long>();
                        u.used = e.at("used").get<long long>();
                        loaded[e.at("key").get<std::string>()] = u;
                    }
                    snapshot_seq = doc.at("last_seq").get<std::uint64_t>();
                    usage_ = std::move(loaded);
                    ok = true;
                } catch (const std::exception&) {
                    ok = false;
                }
            }
        }
        report.snapshot_loaded = ok;
        report.snapshot_invalid = !ok;
        report.snapshot_seq = snapshot_seq;
    }

    // 2. The log: everything that happened after the snapshot.
    const ReplayResult replayed = wal.replay([&](std::uint64_t seq, const std::string& payload) {
        if (seq <= snapshot_seq) {  // already inside the snapshot (see snapshot_locked)
            ++report.wal_records_skipped;
            return;
        }
        // payload: "U <day> <tokens> <key>"
        long long day = 0, tokens = 0;
        char key[256];
        if (std::sscanf(payload.c_str(), "U %lld %lld %255s", &day, &tokens, key) != 3 || tokens <= 0) {
            ++report.wal_records_skipped;
            return;
        }
        apply_locked(key, day, tokens);
        ++report.wal_records_applied;
    });
    report.wal_bytes_discarded = replayed.bytes_discarded;

    wal_ = &wal;
    snapshot_path_ = std::move(snapshot_path);
    snapshot_every_ = snapshot_every;
    last_seq_ = std::max(snapshot_seq, replayed.last_seq);
    since_snapshot_ = report.wal_records_applied;
    wal.ensure_next_seq_at_least(last_seq_ + 1);

    const long long day = today();
    for (const auto& entry : usage_) {
        if (entry.second.day == day) ++report.keys;
    }
    return report;
}

// Caller holds the mutex.
//
// Order matters for crash safety:
//   1. write the snapshot atomically (it records the last sequence number it contains)
//   2. empty the log
// A crash between 1 and 2 leaves the old log records in place, but on recovery
// every record with a sequence number <= the snapshot's is skipped, so nothing
// is counted twice.
void BudgetTracker::snapshot_locked() {
    using json = nlohmann::json;
    const long long day = today();
    json entries = json::array();
    for (const auto& entry : usage_) {
        if (entry.second.day != day) continue;  // yesterday's counters no longer matter
        entries.push_back({{"key", entry.first}, {"day", entry.second.day}, {"used", entry.second.used}});
    }
    const std::string body = json({{"version", 1}, {"last_seq", last_seq_}, {"entries", entries}}).dump();
    write_file_atomically(snapshot_path_, std::string(kSnapshotMagic) + crc_hex(body) + "\n" + body + "\n");
    wal_->truncate();
    since_snapshot_ = 0;
}

void BudgetTracker::snapshot() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (wal_ == nullptr) return;
    try {
        snapshot_locked();
    } catch (const std::exception&) {
        ++errors_;
        throw;
    }
}

void BudgetTracker::flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (wal_ == nullptr) return;
    try {
        wal_->sync();
    } catch (const std::exception&) {
        ++errors_;
        throw;
    }
}

std::uint64_t BudgetTracker::persistence_errors() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return errors_;
}

}  // namespace llmgate
