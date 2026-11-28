#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include "llmgate/util/clock.h"

namespace llmgate {

// CRC-32 (the same checksum zip and PNG use). Detects damaged or half-written
// records; it is not a defence against someone who edits the file on purpose.
std::uint32_t crc32(const std::string& data);

// How hard the log tries to get data onto the disk.
//   Always   fsync after every record: a power cut loses nothing that was acknowledged.
//   Interval fsync at most once per interval: a power cut can lose the last
//            interval of records (default 100 ms). A mere process crash loses nothing,
//            because the operating system already holds the written bytes.
//   Never    leave it to the operating system.
enum class FsyncPolicy { Always, Interval, Never };

std::string to_string(FsyncPolicy policy);
bool parse_fsync_policy(const std::string& text, FsyncPolicy& out);

struct WalOptions {
    std::string path;
    FsyncPolicy fsync = FsyncPolicy::Interval;
    std::chrono::milliseconds fsync_interval{100};
};

struct ReplayResult {
    std::uint64_t records = 0;          // valid records read
    std::uint64_t last_seq = 0;         // sequence number of the last valid record (0 if none)
    std::uint64_t bytes_discarded = 0;  // bytes after the last valid record, now cut off
};

// An append-only file of records (the "write-ahead log").
//
// Each record is one text line:   W1 <crc32> <seq> <length> <payload>
//   seq     counts up by one for every record, forever, even across restarts
//   length  is the payload size, so a cut-off record is noticed
//   crc32   covers "<seq> <length> <payload>", so a damaged record is noticed
//
// Crash behaviour: if the process dies while writing, the file ends with a
// partial record. replay() stops at the first record that does not check out
// and cuts the file back to the last good one, so the log is clean again.
//
// Typical use:  open -> replay() once -> append() for every event.
// All methods are thread-safe.
class WriteAheadLog {
public:
    // Opens (or creates, with permissions 0600) the file. Throws std::runtime_error.
    explicit WriteAheadLog(WalOptions options, Clock clock = real_clock());
    ~WriteAheadLog();
    WriteAheadLog(const WriteAheadLog&) = delete;
    WriteAheadLog& operator=(const WriteAheadLog&) = delete;

    using Apply = std::function<void(std::uint64_t seq, const std::string& payload)>;

    // Reads every valid record from the start, in order. Call before append().
    // Throws std::runtime_error if the file cannot be read.
    ReplayResult replay(const Apply& apply);

    // Adds one record; returns its sequence number. The payload must not
    // contain a newline. Throws std::runtime_error if the disk write fails
    // (the file is cut back so no half record is left behind).
    std::uint64_t append(const std::string& payload);

    // Forces everything written so far onto the disk.
    void sync();

    // Empties the file (used after a snapshot). Sequence numbers keep counting.
    void truncate();

    // The next record gets at least this sequence number.
    void ensure_next_seq_at_least(std::uint64_t seq);

    std::uint64_t next_seq() const;
    std::uint64_t size_bytes() const;
    const std::string& path() const { return options_.path; }

private:
    void sync_locked();

    WalOptions options_;
    Clock clock_;
    mutable std::mutex mutex_;
    int fd_ = -1;
    std::uint64_t next_seq_ = 1;
    std::uint64_t size_ = 0;
    bool dirty_ = false;
    TimePoint last_sync_;
};

// Whole-file helpers for snapshots.
// write_file_atomically: writes a temporary file, fsyncs it, renames it over
// the target and fsyncs the folder, so a crash leaves either the old file or
// the new one, never half of each. Throws std::runtime_error.
void write_file_atomically(const std::string& path, const std::string& contents);

// Returns false if the file does not exist or cannot be read.
bool read_whole_file(const std::string& path, std::string& out);

}  // namespace llmgate
