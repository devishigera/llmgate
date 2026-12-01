#pragma once

// The event-driven HTTP server. epoll is a Linux kernel feature, so this whole
// file is empty on other systems (macOS runs the cpp-httplib server instead).
#ifdef __linux__

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "llmgate/server/http_parser.h"
#include "llmgate/server/http_server.h"
#include "llmgate/server/router.h"

namespace llmgate {

struct EpollServerOptions {
    // Handlers run on this many worker threads. This is also the number of
    // requests that can be INSIDE a handler at once (for LLMGate: waiting for a
    // provider); further requests wait in line. Connections themselves are not
    // limited by this number.
    std::size_t worker_threads = 64;
    std::size_t max_connections = 10000;
    std::size_t max_body_bytes = 1024 * 1024;
    std::size_t max_header_bytes = 16 * 1024;
    // A connection that is waiting between requests, or not reading our response,
    // is closed after this long.
    std::chrono::milliseconds idle_timeout{30000};
    // A request must arrive completely within this long of its first byte
    // (defence against clients that send one byte at a time, "slowloris").
    std::chrono::milliseconds request_timeout{10000};
    // After an error response we wait this long for the client to read it
    // before the connection is dropped.
    std::chrono::milliseconds linger_timeout{1000};
    int backlog = 1024;
    // A streaming handler that writes faster than its client reads is made to wait once
    // this many bytes are queued for that client (so memory use stays bounded).
    std::size_t stream_buffer_bytes = 256 * 1024;
};

// How it works (read this first):
//
//  * ONE event-loop thread (the one that calls run()) owns every socket. It uses
//    epoll_wait() to learn which of thousands of connections can be read or
//    written without blocking, accepts new ones, collects bytes, and parses
//    requests. It never runs a handler, so it is never stuck behind a slow one.
//  * A complete request is handed to a pool of WORKER threads, which run the
//    handler (the part that may take seconds: calling the LLM provider).
//  * When a worker has the response it queues it and pokes the event loop through
//    an eventfd; the event loop writes it to the socket.
//
// Sockets are non-blocking and epoll is level-triggered: "tell me for as long as
// there is data". That is simpler and safer than edge-triggered, which loses data
// if you forget to read until EAGAIN.
//
// A connection handles one request at a time: while a handler runs we stop
// listening to that connection, so pipelined requests wait in its buffer.
//
// Streaming responses (Server-Sent Events): the worker that runs the handler stays with
// the request for as long as the stream lasts and sends each piece to the event loop
// through the same completion queue. A client that reads slowly makes the worker wait
// (stream_buffer_bytes); a client that disconnects makes the worker's next write() fail,
// which lets the handler stop. A stream therefore occupies one worker for its whole life:
// size worker_threads for the number of answers being written at the same time.
class EpollServer : public HttpServer {
public:
    EpollServer(const Router& router, EpollServerOptions options);
    ~EpollServer() override;
    EpollServer(const EpollServer&) = delete;
    EpollServer& operator=(const EpollServer&) = delete;

    bool bind(const std::string& host, int port) override;
    bool run() override;
    void stop() override;
    int port() const override { return port_; }

    // Why the last bind()/run() failed (empty if it did not).
    const std::string& last_error() const { return last_error_; }

    // Open connections right now (for tests and diagnostics; approximate when called from another thread).
    std::size_t connection_count() const { return connection_count_.load(); }

private:
    struct Conn;
    struct StreamState;  // shared between the event loop and the worker running a streaming handler
    struct Job {
        std::uint64_t conn_id;
        HttpRequest request;
        bool keep_alive;
        bool http11;
    };
    struct Completion {
        enum class Kind { Whole, StreamHead, StreamChunk, StreamEnd };
        std::uint64_t conn_id;
        std::string bytes;
        bool keep_alive;
        Kind kind = Kind::Whole;
        std::shared_ptr<StreamState> stream;
    };

    // event loop
    void accept_new();
    void on_readable(Conn& conn);
    void on_writable(Conn& conn);
    void parse_buffered(Conn& conn);
    void start_error_response(Conn& conn, int status, const std::string& code, const std::string& message);
    void start_write(Conn& conn, std::string bytes, bool close_after);
    void try_write(Conn& conn);
    void finish_response(Conn& conn);
    void process_completions();
    void sweep_timeouts();
    void begin_drain();
    void set_events(Conn& conn, std::uint32_t events);
    void close_conn(std::uint64_t id);
    void send_best_effort(Conn& conn, const std::string& bytes);
    void append_out(Conn& conn, const std::string& bytes);
    void release_stream_bytes(Conn& conn, std::size_t bytes);

    // workers
    void worker_loop();
    void submit(Job job);
    void post(Completion completion);  // hand bytes to the event loop and wake it
    void run_stream(const Job& job, HttpResponse& response);

    const Router& router_;
    EpollServerOptions options_;
    ParseLimits limits_;

    int epoll_fd_ = -1;
    int wake_fd_ = -1;
    int listen_fd_ = -1;
    int spare_fd_ = -1;  // reserved so we can still accept when we run out of file descriptors
    int port_ = 0;
    std::string last_error_;

    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> draining_{false};
    std::atomic<std::size_t> connection_count_{0};
    bool running_ = false;

    std::unordered_map<std::uint64_t, std::unique_ptr<Conn>> conns_;
    std::uint64_t next_id_ = 2;  // 0 = listener, 1 = wake-up eventfd

    std::mutex jobs_mutex_;
    std::condition_variable jobs_cv_;
    std::deque<Job> jobs_;
    bool workers_stop_ = false;
    std::vector<std::thread> workers_;

    std::mutex done_mutex_;
    std::vector<Completion> done_;
};

}  // namespace llmgate

#endif  // __linux__
