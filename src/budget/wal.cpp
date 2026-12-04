#include "llmgate/budget/wal.h"
#include "llmgate/util/errno_text.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace llmgate {

namespace {

std::array<std::uint32_t, 256> make_crc_table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        table[i] = c;
    }
    return table;
}

[[noreturn]] void fail_errno(const std::string& what, const std::string& path) {
    throw std::runtime_error("wal: " + what + " " + path + ": " + errno_text(errno));
}

std::string hex8(std::uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08x", static_cast<unsigned>(v));
    return buf;
}

// Writes all bytes, handling interruptions and partial writes.
bool write_all(int fd, const char* data, std::size_t size) {
    while (size > 0) {
        const ssize_t n = ::write(fd, data, size);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        data += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

std::string directory_of(const std::string& path) {
    const auto slash = path.find_last_of('/');
    if (slash == std::string::npos) return ".";
    if (slash == 0) return "/";
    return path.substr(0, slash);
}

void fsync_directory(const std::string& dir) {
    const int fd = ::open(dir.c_str(), O_RDONLY);
    if (fd < 0) return;  // best effort: some systems do not allow it
    ::fsync(fd);
    ::close(fd);
}

// "W1 <crc> <seq> <len> <payload>" -> true and the parts, if the line is valid.
bool parse_record(const std::string& line, std::uint64_t& seq, std::string& payload) {
    if (line.compare(0, 3, "W1 ") != 0) return false;
    const std::size_t crc_end = line.find(' ', 3);
    if (crc_end != 11) return false;  // exactly 8 hex digits
    const std::string crc_text = line.substr(3, 8);
    for (char c : crc_text) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    const std::size_t seq_end = line.find(' ', crc_end + 1);
    if (seq_end == std::string::npos) return false;
    const std::size_t len_end = line.find(' ', seq_end + 1);
    if (len_end == std::string::npos) return false;

    const std::string seq_text = line.substr(crc_end + 1, seq_end - crc_end - 1);
    const std::string len_text = line.substr(seq_end + 1, len_end - seq_end - 1);
    if (seq_text.empty() || len_text.empty() || seq_text.size() > 19 || len_text.size() > 9) return false;
    for (char c : seq_text) if (c < '0' || c > '9') return false;
    for (char c : len_text) if (c < '0' || c > '9') return false;

    const std::uint64_t parsed_seq = std::stoull(seq_text);
    const std::size_t len = static_cast<std::size_t>(std::stoul(len_text));
    const std::string body = line.substr(len_end + 1);
    if (body.size() != len) return false;
    if (hex8(crc32(seq_text + " " + len_text + " " + body)) != crc_text) return false;

    seq = parsed_seq;
    payload = body;
    return true;
}

}  // namespace

std::uint32_t crc32(const std::string& data) {
    static const std::array<std::uint32_t, 256> table = make_crc_table();
    std::uint32_t c = 0xFFFFFFFFu;
    for (unsigned char byte : data) c = table[(c ^ byte) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

std::string to_string(FsyncPolicy policy) {
    switch (policy) {
        case FsyncPolicy::Always: return "always";
        case FsyncPolicy::Interval: return "interval";
        case FsyncPolicy::Never: return "never";
    }
    return "interval";
}

bool parse_fsync_policy(const std::string& text, FsyncPolicy& out) {
    if (text == "always") out = FsyncPolicy::Always;
    else if (text == "interval") out = FsyncPolicy::Interval;
    else if (text == "never") out = FsyncPolicy::Never;
    else return false;
    return true;
}

WriteAheadLog::WriteAheadLog(WalOptions options, Clock clock)
    : options_(std::move(options)), clock_(std::move(clock)), last_sync_(clock_()) {
    fd_ = ::open(options_.path.c_str(), O_RDWR | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
    if (fd_ < 0) fail_errno("cannot open", options_.path);
    struct stat st{};
    if (::fstat(fd_, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd_);
        fd_ = -1;
        throw std::runtime_error("wal: not a regular file: " + options_.path);
    }
    const off_t end = ::lseek(fd_, 0, SEEK_END);
    if (end < 0) fail_errno("cannot measure", options_.path);
    size_ = static_cast<std::uint64_t>(end);
}

WriteAheadLog::~WriteAheadLog() {
    if (fd_ >= 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (dirty_) ::fsync(fd_);
        ::close(fd_);
    }
}

ReplayResult WriteAheadLog::replay(const Apply& apply) {
    std::lock_guard<std::mutex> lock(mutex_);
    ReplayResult result;

    // Read the whole file (budget logs are small: they are cut at every snapshot).
    std::string data;
    {
        std::array<char, 65536> buffer;
        if (::lseek(fd_, 0, SEEK_SET) < 0) fail_errno("cannot rewind", options_.path);
        while (true) {
            const ssize_t n = ::read(fd_, buffer.data(), buffer.size());
            if (n < 0) {
                if (errno == EINTR) continue;
                fail_errno("cannot read", options_.path);
            }
            if (n == 0) break;
            data.append(buffer.data(), static_cast<std::size_t>(n));
        }
    }

    std::size_t pos = 0;
    std::size_t valid_end = 0;
    std::uint64_t previous_seq = 0;
    while (pos < data.size()) {
        const std::size_t newline = data.find('\n', pos);
        if (newline == std::string::npos) break;  // cut-off last record
        std::uint64_t seq = 0;
        std::string payload;
        if (!parse_record(data.substr(pos, newline - pos), seq, payload)) break;
        if (seq <= previous_seq) break;  // sequence numbers must keep growing
        apply(seq, payload);
        previous_seq = seq;
        ++result.records;
        result.last_seq = seq;
        pos = newline + 1;
        valid_end = pos;
    }

    if (valid_end < data.size()) {
        result.bytes_discarded = data.size() - valid_end;
        if (::ftruncate(fd_, static_cast<off_t>(valid_end)) != 0) fail_errno("cannot repair", options_.path);
        ::fsync(fd_);
    }
    size_ = valid_end;
    if (result.last_seq >= next_seq_) next_seq_ = result.last_seq + 1;
    return result;
}

std::uint64_t WriteAheadLog::append(const std::string& payload) {
    if (payload.find('\n') != std::string::npos) {
        throw std::invalid_argument("wal: a payload must not contain a newline");
    }
    std::lock_guard<std::mutex> lock(mutex_);

    const std::string seq_text = std::to_string(next_seq_);
    const std::string len_text = std::to_string(payload.size());
    const std::string line = "W1 " + hex8(crc32(seq_text + " " + len_text + " " + payload)) + " " +
                             seq_text + " " + len_text + " " + payload + "\n";

    if (!write_all(fd_, line.data(), line.size())) {
        const int saved = errno;
        // Remove whatever part of the record reached the file.
        if (::ftruncate(fd_, static_cast<off_t>(size_)) != 0) { /* nothing more we can do */ }
        errno = saved;
        fail_errno("cannot write", options_.path);
    }
    size_ += line.size();
    dirty_ = true;
    const std::uint64_t seq = next_seq_++;

    bool need_sync = false;
    if (options_.fsync == FsyncPolicy::Always) {
        need_sync = true;
    } else if (options_.fsync == FsyncPolicy::Interval) {
        need_sync = clock_() - last_sync_ >= options_.fsync_interval;
    }
    if (need_sync) sync_locked();
    return seq;
}

void WriteAheadLog::sync_locked() {
    if (::fsync(fd_) != 0) fail_errno("cannot sync", options_.path);
    dirty_ = false;
    last_sync_ = clock_();
}

void WriteAheadLog::sync() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (dirty_) sync_locked();
}

void WriteAheadLog::truncate() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (::ftruncate(fd_, 0) != 0) fail_errno("cannot truncate", options_.path);
    size_ = 0;
    sync_locked();
}

void WriteAheadLog::ensure_next_seq_at_least(std::uint64_t seq) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (seq > next_seq_) next_seq_ = seq;
}

std::uint64_t WriteAheadLog::next_seq() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return next_seq_;
}

std::uint64_t WriteAheadLog::size_bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return size_;
}

void write_file_atomically(const std::string& path, const std::string& contents) {
    const std::string temp = path + ".tmp";
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) fail_errno("cannot create", temp);
    if (!write_all(fd, contents.data(), contents.size()) || ::fsync(fd) != 0) {
        const int saved = errno;
        ::close(fd);
        ::unlink(temp.c_str());
        errno = saved;
        fail_errno("cannot write", temp);
    }
    ::close(fd);
    if (::rename(temp.c_str(), path.c_str()) != 0) {
        const int saved = errno;
        ::unlink(temp.c_str());
        errno = saved;
        fail_errno("cannot rename to", path);
    }
    fsync_directory(directory_of(path));
}

bool read_whole_file(const std::string& path, std::string& out) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    out.clear();
    std::array<char, 65536> buffer;
    while (true) {
        const ssize_t n = ::read(fd, buffer.data(), buffer.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (n == 0) break;
        out.append(buffer.data(), static_cast<std::size_t>(n));
    }
    ::close(fd);
    return true;
}

}  // namespace llmgate
