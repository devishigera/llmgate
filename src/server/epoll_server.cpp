#include "llmgate/server/epoll_server.h"
#include "llmgate/util/errno_text.h"

#ifdef __linux__

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <utility>

namespace llmgate {

namespace {
constexpr std::uint64_t kListenerId = 0;
constexpr std::uint64_t kWakeId = 1;
using Steady = std::chrono::steady_clock;
}  // namespace

// Shared by the event loop and the worker that runs a streaming handler.
struct EpollServer::StreamState {
    std::mutex mutex;
    std::condition_variable cv;
    std::size_t pending = 0;  // bytes queued for the client and not yet written to its socket
    bool closed = false;      // the connection is gone: the producer must stop
};

namespace {
template <typename StatePtr>
void mark_closed(const StatePtr& state) {
    if (!state) return;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->closed = true;
    }
    state->cv.notify_all();
}
}  // namespace

struct EpollServer::Conn {
    enum class State {
        Reading,     // waiting for (more of) a request
        Processing,  // a worker is running the handler; we are not listening
        Streaming,   // the handler is producing a streamed response; its pieces arrive over time
        Writing,     // sending the response
        Lingering,   // response sent, closing: waiting for the client to read it
    };

    int fd = -1;
    std::uint64_t id = 0;
    State state = State::Reading;
    std::uint32_t events = 0;  // what epoll currently watches for this socket

    std::string in;            // bytes received, not yet parsed
    std::string out;           // response being sent
    std::size_t out_pos = 0;
    bool close_after_write = false;
    bool linger_when_closing = false;
    bool head_request = false;
    bool sent_continue = false;
    std::shared_ptr<StreamState> stream;  // set while State::Streaming
    bool stream_ended = false;            // the handler has finished; `out` holds the last bytes

    Steady::time_point last_activity;
    Steady::time_point request_started;
    Steady::time_point linger_started;
};

EpollServer::EpollServer(const Router& router, EpollServerOptions options)
    : router_(router), options_(options) {
    limits_.max_body_bytes = options_.max_body_bytes;
    limits_.max_header_bytes = options_.max_header_bytes;
    if (options_.worker_threads == 0) options_.worker_threads = 1;

    // Created here (not in run()) so stop() works even before run() starts.
    wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ < 0) throw std::runtime_error(std::string("eventfd failed: ") + errno_text(errno));
}

EpollServer::~EpollServer() {
    if (listen_fd_ >= 0) ::close(listen_fd_);
    if (spare_fd_ >= 0) ::close(spare_fd_);
    if (epoll_fd_ >= 0) ::close(epoll_fd_);
    if (wake_fd_ >= 0) ::close(wake_fd_);
    for (auto& entry : conns_) {
        if (entry.second->fd >= 0) ::close(entry.second->fd);
    }
}

bool EpollServer::bind(const std::string& host, int port) {
    last_error_.clear();
    if (listen_fd_ >= 0) {
        last_error_ = "already bound";
        return false;
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    addrinfo* found = nullptr;
    const std::string service = std::to_string(port);
    const int rc = ::getaddrinfo(host.empty() ? nullptr : host.c_str(), service.c_str(), &hints, &found);
    if (rc != 0 || found == nullptr) {
        last_error_ = std::string("cannot resolve '") + host + "': " + ::gai_strerror(rc);
        return false;
    }

    int fd = ::socket(found->ai_family, found->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, found->ai_protocol);
    if (fd < 0) {
        last_error_ = std::string("socket: ") + errno_text(errno);
        ::freeaddrinfo(found);
        return false;
    }
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (::bind(fd, found->ai_addr, found->ai_addrlen) != 0 || ::listen(fd, options_.backlog) != 0) {
        last_error_ = std::string("cannot listen on ") + host + ":" + service + ": " + errno_text(errno);
        ::close(fd);
        ::freeaddrinfo(found);
        return false;
    }

    sockaddr_storage actual{};
    socklen_t length = sizeof(actual);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&actual), &length) == 0) {
        if (actual.ss_family == AF_INET) {
            port_ = ntohs(reinterpret_cast<sockaddr_in*>(&actual)->sin_port);
        } else if (actual.ss_family == AF_INET6) {
            port_ = ntohs(reinterpret_cast<sockaddr_in6*>(&actual)->sin6_port);
        }
    }
    ::freeaddrinfo(found);
    listen_fd_ = fd;
    return true;
}

void EpollServer::stop() {
    stop_requested_ = true;
    const std::uint64_t one = 1;
    // If the eventfd counter is full the loop is already awake, so ignoring failure is fine.
    if (::write(wake_fd_, &one, sizeof(one)) < 0) { /* already awake */ }
}

// ---------------------------------------------------------------- workers

void EpollServer::submit(Job job) {
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        jobs_.push_back(std::move(job));
    }
    jobs_cv_.notify_one();
}

void EpollServer::post(Completion completion) {
    {
        std::lock_guard<std::mutex> lock(done_mutex_);
        done_.push_back(std::move(completion));
    }
    const std::uint64_t one = 1;
    if (::write(wake_fd_, &one, sizeof(one)) < 0) { /* the loop is already awake */ }
}

namespace {
// What a streaming handler writes to. write() queues the bytes for the event loop and
// returns false once the connection is gone. It blocks while the client is behind.
template <typename PostFn, typename StatePtr>
class QueueWriter : public StreamWriter {
public:
    QueueWriter(PostFn post, StatePtr state, bool chunked, std::size_t high_water)
        : post_(std::move(post)), state_(std::move(state)), chunked_(chunked), high_water_(high_water) {}

    bool write(const std::string& data) override {
        if (data.empty()) return true;
        std::string framed = chunked_ ? encode_chunk(data) : data;
        {
            std::unique_lock<std::mutex> lock(state_->mutex);
            state_->cv.wait(lock, [&] { return state_->closed || state_->pending < high_water_; });
            if (state_->closed) return false;
            state_->pending += framed.size();
        }
        post_(std::move(framed));
        return true;
    }

private:
    PostFn post_;
    StatePtr state_;
    bool chunked_;
    std::size_t high_water_;
};
}  // namespace

void EpollServer::run_stream(const Job& job, HttpResponse& response) {
    const bool chunked = job.http11;  // HTTP/1.0 has no chunked encoding: the body then ends when we close
    const bool keep_at_start = job.keep_alive && chunked && !draining_.load();
    auto state = std::make_shared<StreamState>();

    std::string head = serialize_stream_head(response, keep_at_start, chunked);
    state->pending = head.size();
    post(Completion{job.conn_id, std::move(head), keep_at_start, Completion::Kind::StreamHead, state});

    const std::uint64_t id = job.conn_id;
    auto send_chunk = [this, id, state](std::string bytes) {
        post(Completion{id, std::move(bytes), true, Completion::Kind::StreamChunk, state});
    };
    if (job.request.method != "HEAD") {
        QueueWriter<decltype(send_chunk), std::shared_ptr<StreamState>> writer(
            send_chunk, state, chunked, options_.stream_buffer_bytes);
        try {
            response.stream(writer);
        } catch (...) {  // NOLINT(bugprone-empty-catch)
            // A producer must not throw; if it does, the stream simply ends here.
        }
    }

    const bool keep_at_end = job.keep_alive && chunked && !draining_.load();
    post(Completion{id, chunked && job.request.method != "HEAD" ? std::string(kFinalChunk) : std::string(),
                    keep_at_end, Completion::Kind::StreamEnd, state});
}

void EpollServer::worker_loop() {
    while (true) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(jobs_mutex_);
            jobs_cv_.wait(lock, [this] { return workers_stop_ || !jobs_.empty(); });
            if (jobs_.empty()) return;  // stopping and nothing left to do
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }

        HttpResponse response;
        try {
            response = router_.dispatch(job.request);
        } catch (...) {
            response = error_response(500, "internal_error", "internal error");
        }
        if (response.stream) {
            run_stream(job, response);
            continue;
        }
        const bool keep_alive = job.keep_alive && !draining_.load();
        post(Completion{job.conn_id, serialize_response(response, keep_alive, job.request.method == "HEAD"),
                        keep_alive, Completion::Kind::Whole, nullptr});
    }
}

// ---------------------------------------------------------------- event loop

void EpollServer::set_events(Conn& conn, std::uint32_t events) {
    if (conn.events == events) return;
    epoll_event ev{};
    ev.events = events;
    ev.data.u64 = conn.id;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, conn.fd, &ev) == 0) conn.events = events;
}

void EpollServer::close_conn(std::uint64_t id) {
    auto it = conns_.find(id);
    if (it == conns_.end()) return;
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, it->second->fd, nullptr);
    ::close(it->second->fd);
    mark_closed(it->second->stream);  // a streaming handler learns on its next write()
    conns_.erase(it);
    connection_count_ = conns_.size();
}

void EpollServer::accept_new() {
    for (int accepted = 0; accepted < 256; ++accepted) {
        const int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno == EMFILE || errno == ENFILE) {
                // Out of file descriptors. Free the spare one, accept the waiting
                // connection and close it at once, so the listener does not keep
                // waking us for a connection we cannot take.
                if (spare_fd_ >= 0) {
                    ::close(spare_fd_);
                    const int shed = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (shed >= 0) ::close(shed);
                    spare_fd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
                }
            }
            return;  // EAGAIN (nothing waiting) or an error we cannot fix here
        }
        if (conns_.size() >= options_.max_connections) {
            ::close(fd);
            continue;
        }
        const int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        auto conn = std::make_unique<Conn>();
        conn->fd = fd;
        conn->id = next_id_++;
        conn->last_activity = Steady::now();
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.u64 = conn->id;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
            ::close(fd);
            continue;
        }
        conn->events = EPOLLIN;
        conns_[conn->id] = std::move(conn);
        connection_count_ = conns_.size();
    }
}

void EpollServer::send_best_effort(Conn& conn, const std::string& bytes) {
    // Used for tiny messages ("100 Continue"): if the socket buffer is full we just skip it.
    if (::send(conn.fd, bytes.data(), bytes.size(), MSG_NOSIGNAL) < 0) { /* the client will cope */ }
}

void EpollServer::on_readable(Conn& conn) {
    if (conn.state == Conn::State::Lingering) {
        // Only waiting for the client to finish; throw its data away.
        std::array<char, 4096> sink;
        while (true) {
            const ssize_t n = ::recv(conn.fd, sink.data(), sink.size(), 0);
            if (n > 0) continue;
            if (n < 0 && (errno == EINTR)) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            close_conn(conn.id);  // end of stream or an error
            return;
        }
    }
    if (conn.state != Conn::State::Reading) return;

    std::array<char, 16384> buffer;
    const std::uint64_t id = conn.id;
    for (int rounds = 0; rounds < 16; ++rounds) {
        const ssize_t n = ::recv(conn.fd, buffer.data(), buffer.size(), 0);
        if (n > 0) {
            if (conn.in.empty()) conn.request_started = Steady::now();
            conn.last_activity = Steady::now();
            conn.in.append(buffer.data(), static_cast<std::size_t>(n));
            // Never hold more than one request's worth plus a little: parse_buffered
            // answers 431/413 long before this matters, but a hard cap costs nothing.
            if (conn.in.size() > options_.max_header_bytes + options_.max_body_bytes + 65536) {
                start_error_response(conn, 413, "payload_too_large", "the request is too large");
                return;
            }
            if (static_cast<std::size_t>(n) < buffer.size()) break;
            continue;
        }
        if (n == 0) {  // the client closed its end
            close_conn(id);
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        close_conn(id);
        return;
    }
    parse_buffered(conn);
}

void EpollServer::parse_buffered(Conn& conn) {
    if (conn.state != Conn::State::Reading || conn.in.empty()) return;

    ParsedRequest parsed;
    switch (parse_http_request(conn.in, limits_, parsed)) {
        case ParseStatus::Incomplete:
            if (parsed.expects_continue && !conn.sent_continue) {
                conn.sent_continue = true;
                send_best_effort(conn, "HTTP/1.1 100 Continue\r\n\r\n");
            }
            return;
        case ParseStatus::Error:
            start_error_response(conn, parsed.error_status, parsed.error_code, parsed.error_message);
            return;
        case ParseStatus::Complete:
            break;
    }

    conn.in.erase(0, parsed.consumed);
    conn.sent_continue = false;
    if (!conn.in.empty()) conn.request_started = Steady::now();  // a pipelined request is already waiting
    conn.head_request = parsed.request.method == "HEAD";
    conn.state = Conn::State::Processing;
    set_events(conn, 0);  // not listening while the handler runs
    submit(Job{conn.id, std::move(parsed.request), parsed.keep_alive && !draining_.load(), parsed.http11});
}

void EpollServer::start_error_response(Conn& conn, int status, const std::string& code,
                                       const std::string& message) {
    conn.in.clear();
    conn.linger_when_closing = true;  // the client may still be sending: let it read the error first
    start_write(conn, serialize_response(error_response(status, code, message), false), true);
}

void EpollServer::append_out(Conn& conn, const std::string& bytes) {
    if (conn.out_pos >= conn.out.size()) {
        conn.out.clear();
        conn.out_pos = 0;
        conn.last_activity = Steady::now();  // the client's clock for "not reading" starts now
    } else if (conn.out_pos > 65536) {
        conn.out.erase(0, conn.out_pos);
        conn.out_pos = 0;
    }
    conn.out += bytes;
}

void EpollServer::release_stream_bytes(Conn& conn, std::size_t bytes) {
    if (!conn.stream) return;
    {
        std::lock_guard<std::mutex> lock(conn.stream->mutex);
        conn.stream->pending = conn.stream->pending > bytes ? conn.stream->pending - bytes : 0;
    }
    conn.stream->cv.notify_all();
}

void EpollServer::start_write(Conn& conn, std::string bytes, bool close_after) {
    conn.state = Conn::State::Writing;
    conn.out = std::move(bytes);
    conn.out_pos = 0;
    conn.close_after_write = close_after;
    conn.last_activity = Steady::now();
    try_write(conn);
}

void EpollServer::try_write(Conn& conn) {
    const std::uint64_t id = conn.id;
    while (conn.out_pos < conn.out.size()) {
        const ssize_t n = ::send(conn.fd, conn.out.data() + conn.out_pos, conn.out.size() - conn.out_pos,
                                 MSG_NOSIGNAL);
        if (n > 0) {
            conn.out_pos += static_cast<std::size_t>(n);
            conn.last_activity = Steady::now();
            release_stream_bytes(conn, static_cast<std::size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            set_events(conn, EPOLLOUT);  // wake us when the socket can take more
            return;
        }
        close_conn(id);  // the client is gone
        return;
    }
    if (conn.state == Conn::State::Streaming && !conn.stream_ended) {
        // Everything so far is on its way; wait for the handler's next piece.
        conn.out.clear();
        conn.out_pos = 0;
        set_events(conn, 0);
        return;
    }
    finish_response(conn);
}

void EpollServer::on_writable(Conn& conn) {
    if (conn.state == Conn::State::Writing || conn.state == Conn::State::Streaming) try_write(conn);
}

void EpollServer::finish_response(Conn& conn) {
    std::string().swap(conn.out);
    conn.out_pos = 0;
    conn.stream.reset();
    conn.stream_ended = false;

    if (conn.close_after_write || draining_.load()) {
        if (conn.linger_when_closing) {
            // Say "I am done sending", then wait briefly for the client to read what
            // we sent. Closing at once could reset the connection and destroy the
            // response before the client has seen it.
            ::shutdown(conn.fd, SHUT_WR);
            conn.state = Conn::State::Lingering;
            conn.linger_started = Steady::now();
            set_events(conn, EPOLLIN);
        } else {
            close_conn(conn.id);
        }
        return;
    }

    conn.state = Conn::State::Reading;
    conn.last_activity = Steady::now();
    set_events(conn, EPOLLIN);
    parse_buffered(conn);  // a pipelined request may already be in the buffer
}

void EpollServer::process_completions() {
    std::vector<Completion> finished;
    {
        std::lock_guard<std::mutex> lock(done_mutex_);
        finished.swap(done_);
    }
    for (auto& done : finished) {
        auto it = conns_.find(done.conn_id);
        if (it == conns_.end()) {
            mark_closed(done.stream);  // the client left; tell a streaming handler (a no-op for the rest)
            continue;
        }
        Conn& conn = *it->second;
        switch (done.kind) {
            case Completion::Kind::Whole:
                if (conn.state != Conn::State::Processing) break;
                start_write(conn, std::move(done.bytes), !done.keep_alive);
                break;
            case Completion::Kind::StreamHead:
                if (conn.state != Conn::State::Processing) {
                    mark_closed(done.stream);
                    break;
                }
                conn.state = Conn::State::Streaming;
                conn.stream = done.stream;
                conn.stream_ended = false;
                conn.close_after_write = !done.keep_alive;
                conn.out.clear();
                conn.out_pos = 0;
                conn.last_activity = Steady::now();
                append_out(conn, done.bytes);
                try_write(conn);
                break;
            case Completion::Kind::StreamChunk:
            case Completion::Kind::StreamEnd:
                if (conn.state != Conn::State::Streaming || conn.stream != done.stream) break;
                if (done.kind == Completion::Kind::StreamEnd) {
                    conn.stream_ended = true;
                    conn.close_after_write = !done.keep_alive;
                }
                append_out(conn, done.bytes);
                try_write(conn);
                break;
        }
    }
}

void EpollServer::sweep_timeouts() {
    const auto now = Steady::now();
    std::vector<std::uint64_t> to_close;
    std::vector<std::uint64_t> to_time_out;
    for (auto& entry : conns_) {
        Conn& c = *entry.second;
        switch (c.state) {
            case Conn::State::Reading:
                if (c.in.empty()) {
                    if (now - c.last_activity > options_.idle_timeout) to_close.push_back(c.id);
                } else if (now - c.request_started > options_.request_timeout) {
                    to_time_out.push_back(c.id);
                }
                break;
            case Conn::State::Writing:
                if (now - c.last_activity > options_.idle_timeout) to_close.push_back(c.id);
                break;
            case Conn::State::Lingering:
                if (now - c.linger_started > options_.linger_timeout) to_close.push_back(c.id);
                break;
            case Conn::State::Processing:
                break;  // the provider timeouts bound this
            case Conn::State::Streaming:
                // Waiting for the handler's next piece is fine (the provider timeout bounds it);
                // a client that is not reading what we already queued for it is not.
                if (c.out_pos < c.out.size() && now - c.last_activity > options_.idle_timeout) {
                    to_close.push_back(c.id);
                }
                break;
        }
    }
    for (auto id : to_close) close_conn(id);
    for (auto id : to_time_out) {
        auto it = conns_.find(id);
        if (it != conns_.end()) {
            start_error_response(*it->second, 408, "request_timeout", "the request was not completed in time");
        }
    }
}

void EpollServer::begin_drain() {
    draining_ = true;
    if (listen_fd_ >= 0) {
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, listen_fd_, nullptr);
        ::close(listen_fd_);  // new connections are now refused
        listen_fd_ = -1;
    }
    // Idle connections and half-received requests are dropped now; connections
    // whose request is running or being answered finish first (their responses
    // say "connection: close").
    std::vector<std::uint64_t> drop;
    for (auto& entry : conns_) {
        const auto state = entry.second->state;
        if (state == Conn::State::Reading || state == Conn::State::Lingering) drop.push_back(entry.first);
    }
    for (auto id : drop) close_conn(id);
}

bool EpollServer::run() {
    if (listen_fd_ < 0) {
        last_error_ = "run() called without a successful bind()";
        return false;
    }
    if (running_) return false;
    running_ = true;

    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) {
        last_error_ = std::string("epoll_create1: ") + errno_text(errno);
        return false;
    }
    spare_fd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);

    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = kListenerId;
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, listen_fd_, &ev);
    ev.data.u64 = kWakeId;
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wake_fd_, &ev);

    for (std::size_t i = 0; i < options_.worker_threads; ++i) {
        workers_.emplace_back([this] { worker_loop(); });
    }

    auto next_sweep = Steady::now();
    std::array<epoll_event, 256> events;
    while (true) {
        const int n = ::epoll_wait(epoll_fd_, events.data(), static_cast<int>(events.size()), 100);
        if (n < 0 && errno != EINTR) {
            last_error_ = std::string("epoll_wait: ") + errno_text(errno);
            break;
        }
        for (int i = 0; i < n; ++i) {
            const std::uint64_t id = events[i].data.u64;
            const std::uint32_t flags = events[i].events;
            if (id == kListenerId) {
                if (listen_fd_ >= 0) accept_new();
            } else if (id == kWakeId) {
                std::uint64_t counter = 0;
                if (::read(wake_fd_, &counter, sizeof(counter)) < 0) { /* nothing to read */ }
                process_completions();
            } else {
                auto it = conns_.find(id);
                if (it == conns_.end()) continue;  // closed earlier in this batch
                Conn& conn = *it->second;
                if (flags & (EPOLLERR | EPOLLHUP)) {
                    // A reset or a fully closed socket. (A mere half-close arrives as EPOLLIN + read() == 0.)
                    if (conn.state != Conn::State::Writing || !(flags & EPOLLOUT)) {
                        close_conn(id);
                        continue;
                    }
                }
                if (flags & EPOLLIN) {
                    on_readable(conn);
                    if (conns_.find(id) == conns_.end()) continue;
                }
                if (flags & EPOLLOUT) on_writable(conn);
            }
        }

        if (stop_requested_.load() && !draining_.load()) begin_drain();

        const auto now = Steady::now();
        if (now >= next_sweep) {
            sweep_timeouts();
            next_sweep = now + std::chrono::milliseconds(100);
        }
        if (draining_.load() && conns_.empty()) break;
    }

    // A streaming handler may be waiting for a slow client: tell them all the connections are going.
    for (auto& entry : conns_) mark_closed(entry.second->stream);

    // Stop the workers: they finish whatever handler is running, then exit.
    {
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        workers_stop_ = true;
    }
    jobs_cv_.notify_all();
    for (auto& worker : workers_) worker.join();
    workers_.clear();

    for (auto& entry : conns_) ::close(entry.second->fd);
    conns_.clear();
    connection_count_ = 0;
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    running_ = false;
    return last_error_.empty();
}

}  // namespace llmgate

#endif  // __linux__
