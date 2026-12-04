#include <gtest/gtest.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <nlohmann/json.hpp>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "llmgate/app/app.h"
#include "llmgate/budget/budget_tracker.h"
#include "llmgate/budget/wal.h"
#include "llmgate/util/errno_text.h"
#include "llmgate/config/config.h"
#include "llmgate/util/sha256.h"

using namespace llmgate;
using json = nlohmann::json;

namespace {

// A private temporary folder that is removed afterwards.
class TempDir {
public:
    TempDir() {
        char pattern[] = "/tmp/llmgate_wal_XXXXXX";
        const char* made = mkdtemp(pattern);
        path_ = made != nullptr ? made : "";
    }
    ~TempDir() {
        if (!path_.empty()) {
            const std::string command = "rm -rf '" + path_ + "'";
            if (std::system(command.c_str()) != 0) { /* leftovers in /tmp are harmless */ }
        }
    }
    std::string file(const std::string& name) const { return path_ + "/" + name; }
    const std::string& path() const { return path_; }

private:
    std::string path_;
};

std::string slurp(const std::string& path) {
    std::string out;
    read_whole_file(path, out);
    return out;
}

void spit(const std::string& path, const std::string& data) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << data;
}

WalOptions wal_options(const std::string& path, FsyncPolicy policy = FsyncPolicy::Never) {
    WalOptions o;
    o.path = path;
    o.fsync = policy;
    return o;
}

struct Replayed {
    std::vector<std::pair<std::uint64_t, std::string>> records;
    ReplayResult result;
};

Replayed replay_all(WriteAheadLog& wal) {
    Replayed r;
    r.result = wal.replay([&](std::uint64_t seq, const std::string& payload) {
        r.records.emplace_back(seq, payload);
    });
    return r;
}

// Builds one record by hand, exactly as the log writes it.
std::string raw_record(std::uint64_t seq, const std::string& payload) {
    const std::string seq_text = std::to_string(seq);
    const std::string len_text = std::to_string(payload.size());
    char crc[16];
    std::snprintf(crc, sizeof(crc), "%08x",
                  static_cast<unsigned>(crc32(seq_text + " " + len_text + " " + payload)));
    return std::string("W1 ") + crc + " " + seq_text + " " + len_text + " " + payload + "\n";
}

}  // namespace

// ======================= crc32 and settings =======================

TEST(Crc32, MatchesTheStandardCheckValue) {
    EXPECT_EQ(crc32("123456789"), 0xCBF43926u);
    EXPECT_EQ(crc32(""), 0u);
}

TEST(Crc32, ChangesWhenOneCharacterChanges) {
    EXPECT_NE(crc32("U 100 5 key"), crc32("U 100 6 key"));
}

TEST(FsyncPolicy, ParsesAndPrintsNames) {
    FsyncPolicy p = FsyncPolicy::Never;
    EXPECT_TRUE(parse_fsync_policy("always", p));
    EXPECT_EQ(p, FsyncPolicy::Always);
    EXPECT_TRUE(parse_fsync_policy("interval", p));
    EXPECT_EQ(p, FsyncPolicy::Interval);
    EXPECT_TRUE(parse_fsync_policy("never", p));
    EXPECT_EQ(p, FsyncPolicy::Never);
    EXPECT_FALSE(parse_fsync_policy("sometimes", p));
    EXPECT_EQ(to_string(FsyncPolicy::Always), "always");
}

// ======================= the log file =======================

TEST(WriteAheadLog, ReplaysRecordsInOrder) {
    TempDir dir;
    {
        WriteAheadLog wal(wal_options(dir.file("a.wal")));
        EXPECT_EQ(wal.append("first"), 1u);
        EXPECT_EQ(wal.append("second with spaces"), 2u);
        EXPECT_EQ(wal.append("third"), 3u);
    }
    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    Replayed r = replay_all(wal);
    ASSERT_EQ(r.records.size(), 3u);
    EXPECT_EQ(r.records[0], std::make_pair(std::uint64_t{1}, std::string("first")));
    EXPECT_EQ(r.records[1].second, "second with spaces");
    EXPECT_EQ(r.records[2].first, 3u);
    EXPECT_EQ(r.result.records, 3u);
    EXPECT_EQ(r.result.last_seq, 3u);
    EXPECT_EQ(r.result.bytes_discarded, 0u);
}

TEST(WriteAheadLog, SequenceNumbersContinueAfterReopening) {
    TempDir dir;
    {
        WriteAheadLog wal(wal_options(dir.file("a.wal")));
        wal.append("a");
        wal.append("b");
    }
    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    replay_all(wal);
    EXPECT_EQ(wal.next_seq(), 3u);
    EXPECT_EQ(wal.append("c"), 3u);
}

TEST(WriteAheadLog, EmptyFileReplaysNothing) {
    TempDir dir;
    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    Replayed r = replay_all(wal);
    EXPECT_TRUE(r.records.empty());
    EXPECT_EQ(r.result.last_seq, 0u);
    EXPECT_EQ(wal.next_seq(), 1u);
}

TEST(WriteAheadLog, PayloadsWithNewlinesAreRejected) {
    TempDir dir;
    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    EXPECT_THROW(wal.append("two\nlines"), std::invalid_argument);
    EXPECT_EQ(wal.size_bytes(), 0u);
    EXPECT_EQ(wal.next_seq(), 1u);
}

TEST(WriteAheadLog, EmptyPayloadIsAValidRecord) {
    TempDir dir;
    {
        WriteAheadLog wal(wal_options(dir.file("a.wal")));
        wal.append("");
    }
    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    Replayed r = replay_all(wal);
    ASSERT_EQ(r.records.size(), 1u);
    EXPECT_EQ(r.records[0].second, "");
}

TEST(WriteAheadLog, ACutOffLastRecordIsRemoved) {
    TempDir dir;
    {
        WriteAheadLog wal(wal_options(dir.file("a.wal")));
        wal.append("one");
        wal.append("two");
        wal.append("three");
    }
    std::string data = slurp(dir.file("a.wal"));
    data.resize(data.size() - 6);  // the process died in the middle of record 3
    spit(dir.file("a.wal"), data);

    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    Replayed r = replay_all(wal);
    ASSERT_EQ(r.records.size(), 2u);
    EXPECT_EQ(r.records[1].second, "two");
    EXPECT_GT(r.result.bytes_discarded, 0u);

    // The file is clean again: new records follow the good ones.
    EXPECT_EQ(wal.append("four"), 3u);
    WriteAheadLog again(wal_options(dir.file("a.wal")));
    Replayed r2 = replay_all(again);
    ASSERT_EQ(r2.records.size(), 3u);
    EXPECT_EQ(r2.records[2].second, "four");
    EXPECT_EQ(r2.result.bytes_discarded, 0u);
}

TEST(WriteAheadLog, GarbageAtTheEndIsRemoved) {
    TempDir dir;
    {
        WriteAheadLog wal(wal_options(dir.file("a.wal")));
        wal.append("good");
    }
    spit(dir.file("a.wal"), slurp(dir.file("a.wal")) + "not a record at all\n");
    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    Replayed r = replay_all(wal);
    EXPECT_EQ(r.records.size(), 1u);
    EXPECT_EQ(r.result.bytes_discarded, std::string("not a record at all\n").size());
}

TEST(WriteAheadLog, ADamagedRecordStopsTheReplay) {
    TempDir dir;
    {
        WriteAheadLog wal(wal_options(dir.file("a.wal")));
        wal.append("alpha");
        wal.append("bravo");
        wal.append("charlie");
    }
    std::string data = slurp(dir.file("a.wal"));
    const std::size_t at = data.find("bravo");
    ASSERT_NE(at, std::string::npos);
    data[at] = 'X';  // one flipped character: the checksum no longer matches
    spit(dir.file("a.wal"), data);

    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    Replayed r = replay_all(wal);
    ASSERT_EQ(r.records.size(), 1u);  // everything from the damage onwards is dropped
    EXPECT_EQ(r.records[0].second, "alpha");
    EXPECT_GT(r.result.bytes_discarded, 0u);
}

TEST(WriteAheadLog, AWrongLengthIsNoticed) {
    TempDir dir;
    std::string record = raw_record(1, "hello");
    const std::size_t pos = record.find(" 5 ");
    ASSERT_NE(pos, std::string::npos);
    record.replace(pos, 3, " 9 ");
    spit(dir.file("a.wal"), record);
    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    EXPECT_TRUE(replay_all(wal).records.empty());
}

TEST(WriteAheadLog, SequenceNumbersMustKeepGrowing) {
    TempDir dir;
    spit(dir.file("a.wal"), raw_record(5, "a") + raw_record(5, "b") + raw_record(6, "c"));
    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    Replayed r = replay_all(wal);
    ASSERT_EQ(r.records.size(), 1u);  // the repeated 5 ends the replay
    EXPECT_EQ(r.records[0].second, "a");
}

TEST(WriteAheadLog, TruncateEmptiesTheFileButKeepsCounting) {
    TempDir dir;
    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    wal.append("a");
    wal.append("b");
    wal.truncate();
    EXPECT_EQ(wal.size_bytes(), 0u);
    EXPECT_EQ(slurp(dir.file("a.wal")), "");
    EXPECT_EQ(wal.append("c"), 3u);
}

TEST(WriteAheadLog, EnsureNextSeqOnlyMovesForward) {
    TempDir dir;
    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    wal.ensure_next_seq_at_least(10);
    EXPECT_EQ(wal.append("x"), 10u);
    wal.ensure_next_seq_at_least(3);
    EXPECT_EQ(wal.append("y"), 11u);
}

TEST(WriteAheadLog, FileIsPrivateToTheOwner) {
    TempDir dir;
    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    struct stat st{};
    ASSERT_EQ(stat(dir.file("a.wal").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
}

TEST(WriteAheadLog, ADeviceOrFolderIsNotAcceptedAsALog) {
    EXPECT_THROW(WriteAheadLog(wal_options("/dev/null")), std::runtime_error);
    TempDir dir;
    EXPECT_THROW(WriteAheadLog(wal_options(dir.path())), std::runtime_error);
}

TEST(WriteAheadLog, AMissingFolderIsAnErrorAtOpen) {
    EXPECT_THROW(WriteAheadLog(wal_options("/nonexistent_folder_for_llmgate/a.wal")), std::runtime_error);
}

TEST(WriteAheadLog, AllSyncPoliciesWork) {
    for (FsyncPolicy policy : {FsyncPolicy::Always, FsyncPolicy::Interval, FsyncPolicy::Never}) {
        TempDir dir;
        {
            WriteAheadLog wal(wal_options(dir.file("a.wal"), policy));
            for (int i = 0; i < 20; ++i) wal.append("record " + std::to_string(i));
            wal.sync();
        }
        WriteAheadLog wal(wal_options(dir.file("a.wal")));
        EXPECT_EQ(replay_all(wal).records.size(), 20u) << to_string(policy);
    }
}

TEST(WriteAheadLog, IntervalPolicyUsesTheInjectedClock) {
    TempDir dir;
    std::atomic<long long> now_ms{0};
    Clock clock = [&] { return TimePoint{} + std::chrono::milliseconds(now_ms.load()); };
    WalOptions o = wal_options(dir.file("a.wal"), FsyncPolicy::Interval);
    o.fsync_interval = std::chrono::milliseconds(100);
    WriteAheadLog wal(o, clock);
    wal.append("a");
    now_ms = 500;  // interval passed: this append syncs
    wal.append("b");
    wal.sync();
    WriteAheadLog again(wal_options(dir.file("a.wal")));
    EXPECT_EQ(replay_all(again).records.size(), 2u);
}

TEST(WriteAheadLog, ConcurrentAppendsAreAllKeptInOrder) {
    TempDir dir;
    {
        WriteAheadLog wal(wal_options(dir.file("a.wal")));
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&wal, t] {
                for (int i = 0; i < 500; ++i) wal.append("t" + std::to_string(t) + " #" + std::to_string(i));
            });
        }
        for (auto& th : threads) th.join();
    }
    WriteAheadLog wal(wal_options(dir.file("a.wal")));
    Replayed r = replay_all(wal);
    ASSERT_EQ(r.records.size(), 4000u);
    for (std::size_t i = 0; i < r.records.size(); ++i) EXPECT_EQ(r.records[i].first, i + 1);
    EXPECT_EQ(r.result.bytes_discarded, 0u);
}

// ======================= whole-file helpers =======================

TEST(AtomicFile, WritesReplacesAndLeavesNoTemporaryFile) {
    TempDir dir;
    write_file_atomically(dir.file("s.txt"), "first");
    EXPECT_EQ(slurp(dir.file("s.txt")), "first");
    write_file_atomically(dir.file("s.txt"), "second version");
    EXPECT_EQ(slurp(dir.file("s.txt")), "second version");
    std::string leftover;
    EXPECT_FALSE(read_whole_file(dir.file("s.txt.tmp"), leftover));
}

TEST(AtomicFile, MissingFileReadsAsFalse) {
    std::string out;
    EXPECT_FALSE(read_whole_file("/nonexistent_folder_for_llmgate/x", out));
}

TEST(AtomicFile, WritingIntoAMissingFolderThrows) {
    EXPECT_THROW(write_file_atomically("/nonexistent_folder_for_llmgate/x", "data"), std::runtime_error);
}

// ======================= budgets that survive a restart =======================

namespace {

// A clock the test moves by hand: whole days since 1970 (UTC).
struct TestDay {
    std::atomic<long long> day{20000};
    WallClock clock() {
        return [this] { return WallTime{} + std::chrono::hours(24 * day.load()) + std::chrono::hours(5); };
    }
};

// One "run" of the gateway's budget code: open the log, recover, serve.
struct BudgetRun {
    WriteAheadLog wal;
    BudgetTracker tracker;
    RecoveryReport report;

    BudgetRun(const TempDir& dir, TestDay& day, std::uint64_t snapshot_every = 0)
        : wal(wal_options(dir.file("budget.wal"))), tracker(day.clock()) {
        report = tracker.enable_persistence(wal, dir.file("budget.wal.snapshot"), snapshot_every);
    }
};

}  // namespace

TEST(BudgetPersistence, UsageSurvivesARestart) {
    TempDir dir;
    TestDay day;
    {
        BudgetRun run(dir, day);
        run.tracker.record("key-a", 100);
        run.tracker.record("key-b", 50);
        run.tracker.record("key-a", 20);
    }
    BudgetRun run(dir, day);
    EXPECT_EQ(run.tracker.used_today("key-a"), 120);
    EXPECT_EQ(run.tracker.used_today("key-b"), 50);
    EXPECT_EQ(run.report.wal_records_applied, 3u);
    EXPECT_FALSE(run.report.snapshot_loaded);
    EXPECT_EQ(run.report.keys, 2u);
}

TEST(BudgetPersistence, ANewDeploymentStartsAtZero) {
    TempDir dir;
    TestDay day;
    BudgetRun run(dir, day);
    EXPECT_EQ(run.tracker.used_today("anyone"), 0);
    EXPECT_EQ(run.report.keys, 0u);
}

TEST(BudgetPersistence, RestartAfterManySnapshotsKeepsEverything) {
    TempDir dir;
    TestDay day;
    {
        BudgetRun run(dir, day, /*snapshot_every=*/3);
        for (int i = 0; i < 10; ++i) run.tracker.record("key-a", 10);
        run.tracker.record("key-b", 7);
        EXPECT_LT(run.wal.size_bytes(), 400u);  // the log was emptied several times
    }
    BudgetRun run(dir, day, 3);
    EXPECT_EQ(run.tracker.used_today("key-a"), 100);
    EXPECT_EQ(run.tracker.used_today("key-b"), 7);
    EXPECT_TRUE(run.report.snapshot_loaded);
    run.tracker.record("key-a", 1);
    EXPECT_EQ(run.tracker.used_today("key-a"), 101);
}

TEST(BudgetPersistence, ACrashBetweenSnapshotAndLogResetDoesNotCountTwice) {
    TempDir dir;
    TestDay day;
    std::string log_before_snapshot;
    {
        BudgetRun run(dir, day);
        run.tracker.record("key-a", 100);
        run.tracker.record("key-a", 50);
        run.wal.sync();
        log_before_snapshot = slurp(dir.file("budget.wal"));
        run.tracker.snapshot();  // writes the snapshot, then empties the log
    }
    // Pretend the process died right after the snapshot was written but before the
    // log was emptied: the old log records are still in the file.
    spit(dir.file("budget.wal"), log_before_snapshot);

    BudgetRun run(dir, day);
    EXPECT_EQ(run.tracker.used_today("key-a"), 150);  // not 300
    EXPECT_TRUE(run.report.snapshot_loaded);
    EXPECT_EQ(run.report.wal_records_skipped, 2u);
    EXPECT_EQ(run.report.wal_records_applied, 0u);
}

TEST(BudgetPersistence, RecordsAfterASnapshotAreAppliedOnTopOfIt) {
    TempDir dir;
    TestDay day;
    {
        BudgetRun run(dir, day);
        run.tracker.record("key-a", 100);
        run.tracker.snapshot();
        run.tracker.record("key-a", 5);
        run.tracker.record("key-c", 9);
    }
    BudgetRun run(dir, day);
    EXPECT_EQ(run.tracker.used_today("key-a"), 105);
    EXPECT_EQ(run.tracker.used_today("key-c"), 9);
    EXPECT_EQ(run.report.wal_records_applied, 2u);
}

TEST(BudgetPersistence, ACutOffRecordAfterACrashLosesOnlyThatRecord) {
    TempDir dir;
    TestDay day;
    {
        BudgetRun run(dir, day);
        run.tracker.record("key-a", 100);
        run.tracker.record("key-a", 200);
        run.tracker.record("key-a", 400);
    }
    std::string data = slurp(dir.file("budget.wal"));
    data.resize(data.size() - 4);
    spit(dir.file("budget.wal"), data);
    {
        BudgetRun run(dir, day);
        EXPECT_EQ(run.tracker.used_today("key-a"), 300);
        EXPECT_GT(run.report.wal_bytes_discarded, 0u);
        run.tracker.record("key-a", 1);
    }
    BudgetRun run(dir, day);
    EXPECT_EQ(run.tracker.used_today("key-a"), 301);
    EXPECT_EQ(run.report.wal_bytes_discarded, 0u);
}

TEST(BudgetPersistence, ANewDayStartsAtZeroAfterARestart) {
    TempDir dir;
    TestDay day;
    {
        BudgetRun run(dir, day);
        run.tracker.record("key-a", 100);
    }
    day.day += 1;  // the gateway restarts the next day
    BudgetRun run(dir, day);
    EXPECT_EQ(run.tracker.used_today("key-a"), 0);
    run.tracker.record("key-a", 5);
    EXPECT_EQ(run.tracker.used_today("key-a"), 5);
}

TEST(BudgetPersistence, YesterdaysRecordsNeverLeakIntoToday) {
    TempDir dir;
    TestDay day;
    {
        BudgetRun run(dir, day);
        run.tracker.record("key-a", 100);  // day 20000
        day.day += 1;
        run.tracker.record("key-a", 7);    // day 20001
    }
    BudgetRun run(dir, day);  // restarts on day 20001
    EXPECT_EQ(run.tracker.used_today("key-a"), 7);
}

TEST(BudgetPersistence, SnapshotsDropOldDays) {
    TempDir dir;
    TestDay day;
    {
        BudgetRun run(dir, day);
        run.tracker.record("old-key", 100);
        day.day += 1;
        run.tracker.record("new-key", 3);
        run.tracker.snapshot();
    }
    BudgetRun run(dir, day);
    EXPECT_EQ(run.report.keys, 1u);
    EXPECT_EQ(run.tracker.used_today("old-key"), 0);
    EXPECT_EQ(run.tracker.used_today("new-key"), 3);
}

TEST(BudgetPersistence, AGarbageSnapshotIsReportedAndIgnored) {
    TempDir dir;
    TestDay day;
    {
        BudgetRun run(dir, day);
        run.tracker.record("key-a", 11);
    }
    spit(dir.file("budget.wal.snapshot"), "this is not a snapshot\n");
    BudgetRun run(dir, day);
    EXPECT_TRUE(run.report.snapshot_invalid);
    EXPECT_FALSE(run.report.snapshot_loaded);
    EXPECT_EQ(run.tracker.used_today("key-a"), 11);  // the log still counts
}

TEST(BudgetPersistence, ADamagedSnapshotFailsItsChecksum) {
    TempDir dir;
    TestDay day;
    {
        BudgetRun run(dir, day);
        run.tracker.record("key-a", 500);
        run.tracker.snapshot();
    }
    std::string snap = slurp(dir.file("budget.wal.snapshot"));
    const std::size_t at = snap.find("500");
    ASSERT_NE(at, std::string::npos);
    snap[at] = '9';
    spit(dir.file("budget.wal.snapshot"), snap);
    BudgetRun run(dir, day);
    EXPECT_TRUE(run.report.snapshot_invalid);
    EXPECT_NE(run.tracker.used_today("key-a"), 900);  // the tampered number is not trusted
}

TEST(BudgetPersistence, SnapshotFileIsPrivate) {
    TempDir dir;
    TestDay day;
    BudgetRun run(dir, day);
    run.tracker.record("key-a", 1);
    run.tracker.snapshot();
    struct stat st{};
    ASSERT_EQ(stat(dir.file("budget.wal.snapshot").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
}

TEST(BudgetPersistence, SnapshotAndFlushDoNothingWithoutALog) {
    BudgetTracker tracker;
    tracker.record("key-a", 5);
    EXPECT_NO_THROW(tracker.snapshot());
    EXPECT_NO_THROW(tracker.flush());
    EXPECT_EQ(tracker.persistence_errors(), 0u);
    EXPECT_EQ(tracker.used_today("key-a"), 5);
}

TEST(BudgetPersistence, ADiskThatRefusesWritesDoesNotStopServing) {
    TempDir dir;
    TestDay day;
    WriteAheadLog wal(wal_options(dir.file("budget.wal")));
    BudgetTracker tracker(day.clock());
    tracker.enable_persistence(wal, dir.file("budget.wal.snapshot"), 0);

    // Simulate a full disk: the process may not grow a file beyond 50 bytes.
    struct rlimit old_limit{};
    ASSERT_EQ(getrlimit(RLIMIT_FSIZE, &old_limit), 0);
    auto previous_handler = signal(SIGXFSZ, SIG_IGN);
    struct rlimit tiny = old_limit;
    tiny.rlim_cur = 50;
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &tiny), 0);

    tracker.record("key-a", 10);  // fits in the file
    tracker.record("key-a", 5);   // refused by the "disk"
    tracker.record("key-a", 3);   // refused again

    setrlimit(RLIMIT_FSIZE, &old_limit);
    signal(SIGXFSZ, previous_handler);

    EXPECT_EQ(tracker.used_today("key-a"), 18);   // the budget still counts in memory
    EXPECT_EQ(tracker.persistence_errors(), 2u);  // and the failures are visible

    // The failed writes left no half-written record behind.
    WriteAheadLog again(wal_options(dir.file("budget.wal")));
    Replayed r = replay_all(again);
    EXPECT_EQ(r.records.size(), 1u);
    EXPECT_EQ(r.result.bytes_discarded, 0u);
}

TEST(BudgetPersistence, ManyThreadsRecordingAcrossSnapshotsLoseNothing) {
    TempDir dir;
    TestDay day;
    {
        BudgetRun run(dir, day, /*snapshot_every=*/25);
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&run, t] {
                for (int i = 0; i < 250; ++i) run.tracker.record("key-" + std::to_string(t % 3), 2);
            });
        }
        for (auto& th : threads) th.join();
        EXPECT_EQ(run.tracker.persistence_errors(), 0u);
    }
    BudgetRun run(dir, day, 25);
    long long total = 0;
    for (int k = 0; k < 3; ++k) total += run.tracker.used_today("key-" + std::to_string(k));
    EXPECT_EQ(total, 8 * 250 * 2);
}

// ======================= a real crash =======================

// The child process records usage as fast as it can and reports each finished
// record through a pipe. The parent kills it with SIGKILL (no cleanup code runs,
// like a crash or power-off of the process) at a random moment, then recovers.
// Every record the child reported must be back; at most one extra may be there.
TEST(CrashRecovery, KillingTheProcessLosesNoAcknowledgedUsage) {
    std::mt19937 rng(12345);
    for (int round = 0; round < 8; ++round) {
        TempDir dir;
        int fds[2];
        ASSERT_EQ(pipe(fds), 0);
        const pid_t pid = fork();
        ASSERT_GE(pid, 0);
        if (pid == 0) {
            close(fds[0]);
            WallClock fixed = [] { return WallTime{} + std::chrono::hours(24 * 20000 + 5); };
            WriteAheadLog wal(wal_options(dir.file("budget.wal"), FsyncPolicy::Interval));
            BudgetTracker tracker(fixed);
            tracker.enable_persistence(wal, dir.file("budget.wal.snapshot"), /*snapshot_every=*/40);
            for (;;) {
                tracker.record("key", 1);
                if (write(fds[1], "x", 1) != 1) _exit(1);
            }
        }
        close(fds[1]);

        const long long kill_after = 100 + static_cast<long long>(rng() % 1500);
        long long acked = 0;
        char byte;
        while (acked < kill_after && read(fds[0], &byte, 1) == 1) ++acked;
        kill(pid, SIGKILL);
        int status = 0;
        waitpid(pid, &status, 0);
        while (read(fds[0], &byte, 1) == 1) ++acked;  // acknowledgements still in the pipe
        close(fds[0]);

        TestDay day;  // day 20000, matching the child's fixed clock
        BudgetRun run(dir, day, 40);
        const long long recovered = run.tracker.used_today("key");
        EXPECT_GE(recovered, acked) << "round " << round;
        EXPECT_LE(recovered, acked + 1) << "round " << round;
    }
}

// ======================= configuration and the app =======================

namespace {

const char* kKey = "lg_live_persistkey";

std::string config_json(const std::string& wal_section) {
    return std::string(R"({"providers":[{"name":"mock","type":"mock","priority":1}],)") + wal_section +
           R"("keys":[{"team":"t","key_sha256":")" + sha256_hex(kKey) +
           R"(","rate_limit":{"burst":1000,"per_second":1000},"daily_token_budget":100000}]})";
}

HttpRequest usage_request() {
    HttpRequest r;
    r.method = "GET";
    r.path = "/v1/usage";
    r.headers["authorization"] = std::string("Bearer ") + kKey;
    return r;
}

HttpRequest chat_request(const std::string& prompt) {
    HttpRequest r;
    r.method = "POST";
    r.path = "/v1/chat";
    r.headers["authorization"] = std::string("Bearer ") + kKey;
    r.body = json{{"model", "m"}, {"messages", {{{"role", "user"}, {"content", prompt}}}}}.dump();
    return r;
}

long long used_today(App& app) {
    return json::parse(app.router().dispatch(usage_request()).body)["used_today"].get<long long>();
}

Config wal_config(const TempDir& dir, const std::string& extra = "") {
    return load_config_from_string(config_json(R"("wal":{"path":")" + dir.file("budget.wal") + "\"" + extra + "},"));
}

}  // namespace

TEST(WalConfig, IsOffByDefault) {
    Config c = load_config_from_string(config_json(""));
    EXPECT_TRUE(c.wal.path.empty());
}

TEST(WalConfig, ReadsAllFieldsAndKeepsDefaults) {
    Config c = load_config_from_string(config_json(R"("wal":{"path":"data/b.wal"},)"));
    EXPECT_EQ(c.wal.path, "data/b.wal");
    EXPECT_EQ(c.wal.fsync, "interval");
    EXPECT_EQ(c.wal.fsync_interval_ms, 100);
    EXPECT_EQ(c.wal.snapshot_every_records, 1000);

    Config d = load_config_from_string(config_json(
        R"("wal":{"path":"x","fsync":"always","fsync_interval_ms":5,"snapshot_every_records":7},)"));
    EXPECT_EQ(d.wal.fsync, "always");
    EXPECT_EQ(d.wal.fsync_interval_ms, 5);
    EXPECT_EQ(d.wal.snapshot_every_records, 7);
}

TEST(WalConfig, RejectsBadValuesWithTheFieldName) {
    auto message = [](const std::string& section) {
        try {
            load_config_from_string(config_json(section));
        } catch (const ConfigError& e) {
            return std::string(e.what());
        }
        return std::string();
    };
    EXPECT_NE(message(R"("wal":{},)").find("wal.path"), std::string::npos);
    EXPECT_NE(message(R"("wal":{"path":""},)").find("wal.path"), std::string::npos);
    EXPECT_NE(message(R"("wal":{"path":"x","fsync":"sometimes"},)").find("wal.fsync"), std::string::npos);
    EXPECT_NE(message(R"("wal":{"path":"x","fsync_interval_ms":0},)").find("wal.fsync_interval_ms"), std::string::npos);
    EXPECT_NE(message(R"("wal":{"path":"x","snapshot_every_records":0},)").find("wal.snapshot_every_records"), std::string::npos);
    EXPECT_NE(message(R"("wal":{"path":"x","fsnyc":"always"},)").find("fsnyc"), std::string::npos);
    EXPECT_NE(message(R"("wal":"data/b.wal",)").find("wal must be an object"), std::string::npos);
}

TEST(WalConfig, TheStartupSummaryMentionsItButNothingSecret) {
    Config c = load_config_from_string(config_json(R"("wal":{"path":"data/b.wal"},)"));
    const std::string text = describe(c);
    EXPECT_NE(text.find("wal path=data/b.wal"), std::string::npos);
    EXPECT_EQ(text.find(sha256_hex(kKey)), std::string::npos);
}

TEST(AppWal, BudgetsSurviveAGracefulRestart) {
    TempDir dir;
    long long before = 0;
    {
        App app(wal_config(dir));
        EXPECT_EQ(app.router().dispatch(chat_request("hello there")).status, 200);
        before = used_today(app);
        EXPECT_GT(before, 0);
        app.shutdown();
    }
    App app(wal_config(dir));
    EXPECT_EQ(used_today(app), before);
}

TEST(AppWal, BudgetsSurviveACrashWithoutShutdown) {
    TempDir dir;
    long long before = 0;
    {
        App app(wal_config(dir));
        app.router().dispatch(chat_request("first question"));
        app.router().dispatch(chat_request("second question"));
        before = used_today(app);
        // no shutdown(): the process "crashes"
    }
    App app(wal_config(dir));
    EXPECT_EQ(used_today(app), before);
}

TEST(AppWal, ARestartedGatewayStillEnforcesTheBudget) {
    TempDir dir;
    const std::string wal_section = R"("wal":{"path":")" + dir.file("budget.wal") + R"("},)";
    long long used = 0;
    {
        App app(load_config_from_string(config_json(wal_section)));  // a roomy budget
        EXPECT_EQ(app.router().dispatch(chat_request("a prompt long enough to cost a few tokens")).status, 200);
        used = used_today(app);
        ASSERT_GT(used, 0);
    }
    // After the restart the budget is exactly what was already used: nothing is left.
    json doc = json::parse(config_json(wal_section));
    doc["keys"][0]["daily_token_budget"] = used;
    App app(load_config_from_string(doc.dump()));
    EXPECT_EQ(used_today(app), used);
    EXPECT_EQ(app.router().dispatch(chat_request("a different prompt so the cache cannot answer")).status, 429);
}

TEST(AppWal, StartupNotesDescribeWhatWasRecovered) {
    TempDir dir;
    {
        App app(wal_config(dir));
        app.router().dispatch(chat_request("hello"));
    }
    App app(wal_config(dir));
    bool found = false;
    for (const auto& note : app.notes()) {
        if (note.find("budget log: recovered 1 key(s)") != std::string::npos) found = true;
    }
    EXPECT_TRUE(found);
}

TEST(AppWal, AnUnusableLogPathStopsStartup) {
    Config c = load_config_from_string(config_json(R"("wal":{"path":"/nonexistent_folder_for_llmgate/b.wal"},)"));
    EXPECT_THROW(App app(c), std::runtime_error);
}

TEST(AppWal, MetricsShowLogErrorsOnlyWhenTheLogIsOn) {
    TempDir dir;
    HttpRequest metrics;
    metrics.method = "GET";
    metrics.path = "/metrics";

    App with(wal_config(dir));
    EXPECT_NE(with.router().dispatch(metrics).body.find("llmgate_budget_wal_errors 0"), std::string::npos);

    App without(load_config_from_string(config_json("")));
    EXPECT_EQ(without.router().dispatch(metrics).body.find("llmgate_budget_wal_errors"), std::string::npos);
}

TEST(AppWal, ShutdownWithoutALogIsHarmless) {
    App app(load_config_from_string(config_json("")));
    EXPECT_NO_THROW(app.shutdown());
}

TEST(AppWal, ShutdownLeavesAnEmptyLogAndASnapshot) {
    TempDir dir;
    {
        App app(wal_config(dir));
        app.router().dispatch(chat_request("hello"));
        app.shutdown();
    }
    EXPECT_EQ(slurp(dir.file("budget.wal")), "");
    EXPECT_NE(slurp(dir.file("budget.wal.snapshot")).find("LLMGATE-SNAPSHOT 1 "), std::string::npos);
}

TEST(ErrnoText, GivesTheMessageForAnErrorNumber) {
    EXPECT_EQ(errno_text(ENOENT), "No such file or directory");
    EXPECT_FALSE(errno_text(EACCES).empty());
}

TEST(ErrnoText, UnknownNumbersStillGiveSomeText) {
    EXPECT_FALSE(errno_text(99999).empty());
}

TEST(ErrnoText, WorksFromManyThreadsAtOnce) {
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 2000; ++i) {
                if (errno_text(ENOENT) != "No such file or directory") ++wrong;
                if (errno_text(EACCES) != "Permission denied") ++wrong;
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(wrong.load(), 0);
}
