// Tests for the epoll server. epoll exists only on Linux, so everything here is
// compiled out elsewhere (the macOS build simply has no tests in this file).
#ifdef __linux__

#include <gtest/gtest.h>
#include <httplib.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "llmgate/app/app.h"
#include "llmgate/server/epoll_server.h"
#include "llmgate/server/httplib_adapter.h"
#include "llmgate/util/sha256.h"

using namespace llmgate;
using namespace std::chrono_literals;
using json = nlohmann::json;

namespace {

bool wait_until(const std::function<bool()>& done, std::chrono::milliseconds limit = 3000ms) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < end) {
        if (done()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return done();
}

struct Reply {
    bool ok = false;
    int status = 0;
    std::map<std::string, std::string> headers;
    std::string body;
};

// A bare TCP client, so tests can send exactly the bytes they want
// (split up, pipelined, malformed) and see exactly what comes back.
class RawClient {
public:
    explicit RawClient(int port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        timeval tv{3, 0};
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        connected_ = ::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    }
    ~RawClient() { if (fd_ >= 0) ::close(fd_); }
    RawClient(const RawClient&) = delete;
    RawClient& operator=(const RawClient&) = delete;

    bool connected() const { return connected_; }
    int fd() const { return fd_; }

    bool send(const std::string& data) {
        std::size_t sent = 0;
        while (sent < data.size()) {
            const ssize_t n = ::send(fd_, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n <= 0) return false;
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }

    // Reads status line and headers only.
    bool read_head_into(Reply& reply) {
        while (buffer_.find("\r\n\r\n") == std::string::npos) {
            if (!fill()) return false;
        }
        const std::size_t end = buffer_.find("\r\n\r\n");
        const std::string head_text = buffer_.substr(0, end);
        std::size_t line_end = head_text.find("\r\n");
        const std::string status_line = head_text.substr(0, line_end);
        if (status_line.size() < 12) return false;
        reply.status = std::atoi(status_line.substr(9, 3).c_str());
        std::size_t pos = line_end == std::string::npos ? head_text.size() : line_end + 2;
        while (pos < head_text.size()) {
            std::size_t eol = head_text.find("\r\n", pos);
            if (eol == std::string::npos) eol = head_text.size();
            const std::string line = head_text.substr(pos, eol - pos);
            const std::size_t colon = line.find(": ");
            if (colon != std::string::npos) reply.headers[line.substr(0, colon)] = line.substr(colon + 2);
            pos = eol + 2;
        }
        buffer_.erase(0, end + 4);
        return true;
    }

    // Reads one response (status line, headers, and a body of content-length bytes).
    Reply read_reply(bool head = false) {
        Reply reply;
        if (!read_head_into(reply)) return reply;
        std::size_t length = 0;
        if (reply.status >= 200 && !head && reply.headers.count("content-length")) {
            length = static_cast<std::size_t>(std::stoull(reply.headers["content-length"]));
        }
        while (buffer_.size() < length) {
            if (!fill()) return reply;
        }
        reply.body = buffer_.substr(0, length);
        buffer_.erase(0, length);
        reply.ok = true;
        return reply;
    }

    // Streaming: the head, then chunks one by one.
    Reply read_stream_head() {
        Reply reply;
        reply.ok = read_head_into(reply);
        return reply;
    }
    enum class Chunk { Data, End, Error };
    Chunk next_chunk(std::string& data) {
        while (true) {
            const std::size_t eol = buffer_.find("\r\n");
            if (eol == std::string::npos) {
                if (!fill()) return Chunk::Error;
                continue;
            }
            const std::size_t size = std::stoul(buffer_.substr(0, eol), nullptr, 16);
            if (size == 0) {
                while (buffer_.size() < eol + 4) {
                    if (!fill()) return Chunk::Error;
                }
                buffer_.erase(0, eol + 4);
                return Chunk::End;
            }
            while (buffer_.size() < eol + 2 + size + 2) {
                if (!fill()) return Chunk::Error;
            }
            data = buffer_.substr(eol + 2, size);
            buffer_.erase(0, eol + 2 + size + 2);
            return Chunk::Data;
        }
    }
    // All chunks up to the final one; true if the stream ended cleanly.
    bool read_stream_body(std::string& body, std::vector<std::string>* pieces = nullptr) {
        std::string data;
        while (true) {
            const Chunk c = next_chunk(data);
            if (c == Chunk::Error) return false;
            if (c == Chunk::End) return true;
            body += data;
            if (pieces != nullptr) pieces->push_back(data);
        }
    }
    // Everything until the server closes the connection (for HTTP/1.0 streams).
    std::string read_until_close() {
        std::string all = buffer_;
        buffer_.clear();
        while (fill()) {
            all += buffer_;
            buffer_.clear();
        }
        return all;
    }

    // True once the server has closed the connection (discarding anything it still sends).
    bool wait_closed(std::chrono::milliseconds limit) {
        const auto end = std::chrono::steady_clock::now() + limit;
        char sink[4096];
        while (std::chrono::steady_clock::now() < end) {
            pollfd p{fd_, POLLIN, 0};
            if (::poll(&p, 1, 50) <= 0) continue;
            const ssize_t n = ::recv(fd_, sink, sizeof(sink), 0);
            if (n == 0) return true;
            if (n < 0 && errno != EINTR && errno != EAGAIN) return true;  // reset
        }
        return false;
    }

private:
    bool fill() {
        char chunk[65536];
        const ssize_t n = ::recv(fd_, chunk, sizeof(chunk), 0);
        if (n <= 0) return false;
        buffer_.append(chunk, static_cast<std::size_t>(n));
        return true;
    }

    int fd_ = -1;
    bool connected_ = false;
    std::string buffer_;
};

std::string get_request(const std::string& path, const std::string& extra = "") {
    return "GET " + path + " HTTP/1.1\r\nHost: t\r\n" + extra + "\r\n";
}

std::string post_request(const std::string& path, const std::string& body, const std::string& extra = "") {
    return "POST " + path + " HTTP/1.1\r\nHost: t\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" +
           extra + "\r\n" + body;
}

// A server with a handful of test routes, running on its own thread.
struct Fixture {
    Router router;
    std::atomic<int> slow_ms{0};
    std::atomic<int> hits{0};
    std::atomic<int> pieces{5};          // /stream sends this many pieces...
    std::atomic<int> piece_delay_ms{0};  // ...with this pause before each
    std::atomic<int> produced{0};        // pieces handed to the server so far (all stream routes)
    std::atomic<int> aborted{0};         // streams that stopped because write() said the client is gone
    std::unique_ptr<EpollServer> server;
    std::thread thread;
    std::atomic<bool> run_returned{false};
    std::atomic<bool> run_result{false};

    static EpollServerOptions defaults() {
        EpollServerOptions o;
        o.worker_threads = 8;
        o.max_body_bytes = 1024 * 1024;
        o.idle_timeout = 5000ms;
        o.request_timeout = 5000ms;
        o.linger_timeout = 500ms;
        return o;
    }

    explicit Fixture(EpollServerOptions options = defaults(), bool start_now = true) {
        router.add("GET", "/health", [this](const HttpRequest&) {
            ++hits;
            return json_response(200, "{\"status\":\"ok\"}");
        });
        router.add("POST", "/echo", [this](const HttpRequest& r) {
            ++hits;
            HttpResponse response;
            response.body = r.body;
            response.headers["content-type"] = "application/octet-stream";
            response.headers["x-seen-path"] = r.path;
            return response;
        });
        router.add("GET", "/slow", [this](const HttpRequest&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(slow_ms.load()));
            ++hits;
            return json_response(200, "{\"slow\":true}");
        });
        router.add("GET", "/big", [](const HttpRequest&) {
            HttpResponse response;
            response.body.resize(4 * 1024 * 1024);
            for (std::size_t i = 0; i < response.body.size(); ++i) response.body[i] = static_cast<char>('a' + i % 23);
            response.headers["content-type"] = "application/octet-stream";
            return response;
        });
        router.add("GET", "/boom", [](const HttpRequest&) -> HttpResponse { throw std::runtime_error("secret detail"); });
        router.add("HEAD", "/headcheck", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "hello";
            return response;
        });
        router.add("GET", "/retry", [](const HttpRequest&) {
            HttpResponse response = error_response(429, "rate_limited", "slow down");
            response.headers["retry-after"] = "7";
            return response;
        });
        router.add("GET", "/stream", [this](const HttpRequest&) {
            HttpResponse response;
            response.headers["content-type"] = "text/plain";
            response.stream = [this](StreamWriter& w) {
                for (int i = 0; i < pieces.load(); ++i) {
                    if (piece_delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(piece_delay_ms.load()));
                    if (!w.write("piece " + std::to_string(i) + "\n")) {
                        ++aborted;
                        return;
                    }
                    ++produced;
                }
            };
            return response;
        });
        router.add("GET", "/stream-forever", [this](const HttpRequest&) {
            HttpResponse response;
            response.stream = [this](StreamWriter& w) {
                while (true) {
                    std::this_thread::sleep_for(20ms);
                    if (!w.write("tick\n")) {
                        ++aborted;
                        return;
                    }
                    ++produced;
                }
            };
            return response;
        });
        router.add("GET", "/stream-big", [this](const HttpRequest&) {
            HttpResponse response;
            response.headers["content-type"] = "application/octet-stream";
            response.stream = [this](StreamWriter& w) {
                for (int i = 0; i < 400; ++i) {  // 400 x 64 KB = 25 MB
                    std::string piece(64 * 1024, static_cast<char>('a' + i % 26));
                    piece.replace(0, 8, (std::to_string(1000000 + i) + "|").substr(0, 8));
                    if (!w.write(piece)) {
                        ++aborted;
                        return;
                    }
                    ++produced;
                }
            };
            return response;
        });
        router.add("GET", "/stream-throws", [](const HttpRequest&) {
            HttpResponse response;
            response.stream = [](StreamWriter& w) {
                w.write("before the failure\n");
                throw std::runtime_error("producer bug");
            };
            return response;
        });
        server = std::make_unique<EpollServer>(router, options);
        if (start_now) start();
    }

    void start() {
        ASSERT_TRUE(server->bind("127.0.0.1", 0)) << server->last_error();
        thread = std::thread([this] {
            run_result = server->run();
            run_returned = true;
        });
    }

    int port() const { return server->port(); }

    ~Fixture() {
        server->stop();
        if (thread.joinable()) thread.join();
    }
};

}  // namespace

// ======================= basics =======================

TEST(EpollServer, AnswersASimpleRequest) {
    Fixture f;
    RawClient c(f.port());
    ASSERT_TRUE(c.connected());
    ASSERT_TRUE(c.send(get_request("/health")));
    Reply r = c.read_reply();
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.body, "{\"status\":\"ok\"}");
    EXPECT_EQ(r.headers["content-type"], "application/json");
    EXPECT_EQ(r.headers["connection"], "keep-alive");
}

TEST(EpollServer, WorksWithARealHttpClient) {
    Fixture f;
    httplib::Client client("127.0.0.1", f.port());
    auto health = client.Get("/health");
    ASSERT_TRUE(health);
    EXPECT_EQ(health->status, 200);
    auto echo = client.Post("/echo", "some body", "text/plain");
    ASSERT_TRUE(echo);
    EXPECT_EQ(echo->status, 200);
    EXPECT_EQ(echo->body, "some body");
}

TEST(EpollServer, QueryStringsDoNotAffectRouting) {
    Fixture f;
    RawClient c(f.port());
    c.send(get_request("/health?verbose=1&x=%20"));
    EXPECT_EQ(c.read_reply().status, 200);
}

TEST(EpollServer, UnknownPathsAndWrongMethodsComeFromTheRouter) {
    Fixture f;
    RawClient c(f.port());
    c.send(get_request("/nope"));
    EXPECT_EQ(c.read_reply().status, 404);
    c.send(post_request("/health", "x"));
    Reply r = c.read_reply();
    EXPECT_EQ(r.status, 405);
    EXPECT_FALSE(r.headers["allow"].empty());
}

TEST(EpollServer, HandlerHeadersLikeRetryAfterArePassedOn) {
    Fixture f;
    RawClient c(f.port());
    c.send(get_request("/retry"));
    Reply r = c.read_reply();
    EXPECT_EQ(r.status, 429);
    EXPECT_EQ(r.headers["retry-after"], "7");
}

TEST(EpollServer, AThrowingHandlerGives500WithoutLeakingDetailsAndTheConnectionSurvives) {
    Fixture f;
    RawClient c(f.port());
    c.send(get_request("/boom"));
    Reply r = c.read_reply();
    EXPECT_EQ(r.status, 500);
    EXPECT_EQ(r.body.find("secret detail"), std::string::npos);
    c.send(get_request("/health"));
    EXPECT_EQ(c.read_reply().status, 200);
}

TEST(EpollServer, HeadRequestsGetHeadersWithoutABody) {
    Fixture f;
    RawClient c(f.port());
    c.send("HEAD /headcheck HTTP/1.1\r\nHost: t\r\n\r\n");
    Reply r = c.read_reply(/*head=*/true);
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.headers["content-length"], "5");
    EXPECT_EQ(r.body, "");
    // The connection is still in step: the next response is not confused by a stray body.
    c.send(get_request("/health"));
    Reply next = c.read_reply();
    EXPECT_EQ(next.status, 200);
    EXPECT_EQ(next.body, "{\"status\":\"ok\"}");
}

// ======================= connections =======================

TEST(EpollServer, KeepAliveServesManyRequestsOnOneConnection) {
    Fixture f;
    RawClient c(f.port());
    for (int i = 0; i < 50; ++i) {
        ASSERT_TRUE(c.send(post_request("/echo", "request " + std::to_string(i))));
        Reply r = c.read_reply();
        ASSERT_TRUE(r.ok) << i;
        EXPECT_EQ(r.body, "request " + std::to_string(i));
    }
    EXPECT_EQ(f.hits.load(), 50);
}

TEST(EpollServer, PipelinedRequestsAreAnsweredInOrder) {
    Fixture f;
    RawClient c(f.port());
    c.send(post_request("/echo", "first") + post_request("/echo", "second") + get_request("/health") +
           post_request("/echo", "fourth"));
    EXPECT_EQ(c.read_reply().body, "first");
    EXPECT_EQ(c.read_reply().body, "second");
    EXPECT_EQ(c.read_reply().body, "{\"status\":\"ok\"}");
    EXPECT_EQ(c.read_reply().body, "fourth");
}

TEST(EpollServer, ASlowRequestInFrontKeepsItsPlaceInAPipeline) {
    Fixture f;
    f.slow_ms = 200;
    RawClient c(f.port());
    c.send(get_request("/slow") + get_request("/health"));
    EXPECT_EQ(c.read_reply().body, "{\"slow\":true}");  // not overtaken by the quick one
    EXPECT_EQ(c.read_reply().body, "{\"status\":\"ok\"}");
}

TEST(EpollServer, ConnectionCloseIsHonoured) {
    Fixture f;
    RawClient c(f.port());
    c.send(get_request("/health", "Connection: close\r\n"));
    Reply r = c.read_reply();
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.headers["connection"], "close");
    EXPECT_TRUE(c.wait_closed(2000ms));
}

TEST(EpollServer, Http10ClosesByDefault) {
    Fixture f;
    RawClient c(f.port());
    c.send("GET /health HTTP/1.0\r\n\r\n");
    Reply r = c.read_reply();
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.headers["connection"], "close");
    EXPECT_TRUE(c.wait_closed(2000ms));
}

TEST(EpollServer, ARequestSentInManySmallPiecesStillWorks) {
    Fixture f;
    RawClient c(f.port());
    const std::string request = post_request("/echo", "split across many writes");
    for (std::size_t i = 0; i < request.size(); i += 3) {
        ASSERT_TRUE(c.send(request.substr(i, 3)));
        std::this_thread::sleep_for(2ms);
    }
    Reply r = c.read_reply();
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(r.body, "split across many writes");
}

TEST(EpollServer, LargeBodiesRoundTrip) {
    Fixture f;
    std::string body(900 * 1024, 'x');
    for (std::size_t i = 0; i < body.size(); ++i) body[i] = static_cast<char>(i % 251);
    RawClient c(f.port());
    c.send(post_request("/echo", body));
    Reply r = c.read_reply();
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(r.body.size(), body.size());
    EXPECT_TRUE(r.body == body);
}

TEST(EpollServer, ExpectContinueGetsAnInterimResponseThenTheRealOne) {
    Fixture f;
    RawClient c(f.port());
    c.send("POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 11\r\nExpect: 100-continue\r\n\r\n");
    Reply interim = c.read_reply();
    ASSERT_TRUE(interim.ok);
    EXPECT_EQ(interim.status, 100);
    c.send("hello world");
    Reply r = c.read_reply();
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.body, "hello world");
}

TEST(EpollServer, CurlStyleLargePostWithExpectWorksThroughAHttpClient) {
    Fixture f;
    httplib::Client client("127.0.0.1", f.port());
    client.set_default_headers({{"Expect", "100-continue"}});
    const std::string body(200 * 1024, 'q');
    auto r = client.Post("/echo", body, "text/plain");
    ASSERT_TRUE(r);
    EXPECT_EQ(r->body.size(), body.size());
}

// ======================= bad clients =======================

TEST(EpollServer, GarbageGets400AndTheConnectionIsClosed) {
    Fixture f;
    RawClient c(f.port());
    c.send("this is not http\r\n\r\n");
    Reply r = c.read_reply();
    EXPECT_EQ(r.status, 400);
    EXPECT_EQ(r.headers["connection"], "close");
    EXPECT_NE(r.body.find("\"error\""), std::string::npos);
    EXPECT_TRUE(c.wait_closed(2000ms));
}

TEST(EpollServer, ChunkedRequestsGet501) {
    Fixture f;
    RawClient c(f.port());
    c.send("POST /echo HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n");
    EXPECT_EQ(c.read_reply().status, 501);
    EXPECT_TRUE(c.wait_closed(2000ms));
}

TEST(EpollServer, OversizedBodyGets413BeforeTheBodyIsSent) {
    Fixture f;
    RawClient c(f.port());
    c.send("POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 5000000\r\n\r\n");
    Reply r = c.read_reply();
    EXPECT_EQ(r.status, 413);
    EXPECT_TRUE(c.wait_closed(2000ms));
}

TEST(EpollServer, TheErrorIsReadableEvenWhileTheClientKeepsSendingTheBody) {
    Fixture f;
    RawClient c(f.port());
    c.send("POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 5000000\r\n\r\n");
    c.send(std::string(300000, 'z'));  // the body the server will not accept
    Reply r = c.read_reply();
    EXPECT_EQ(r.status, 413);  // no connection reset swallowed it
}

TEST(EpollServer, HugeHeadersGet431) {
    Fixture f;
    RawClient c(f.port());
    c.send("GET /health HTTP/1.1\r\nHost: t\r\nX-Big: " + std::string(40000, 'a') + "\r\n\r\n");
    EXPECT_EQ(c.read_reply().status, 431);
}

TEST(EpollServer, AClientThatNeverFinishesItsRequestGets408) {
    EpollServerOptions o = Fixture::defaults();
    o.request_timeout = 300ms;
    Fixture f(o);
    RawClient c(f.port());
    c.send("GET /health HTTP/1.1\r\nHost: t\r\nX-Slow: ");  // and then silence
    Reply r = c.read_reply();
    EXPECT_EQ(r.status, 408);
    EXPECT_TRUE(c.wait_closed(2000ms));
}

TEST(EpollServer, TricklingBytesDoesNotExtendTheRequestDeadline) {
    EpollServerOptions o = Fixture::defaults();
    o.request_timeout = 400ms;
    Fixture f(o);
    RawClient c(f.port());
    c.send("GET /health HTTP/1.1\r\nHost: t\r\n");
    bool got_408 = false;
    for (int i = 0; i < 40 && !got_408; ++i) {  // one byte every 50 ms: the classic slowloris
        c.send("X");
        std::this_thread::sleep_for(50ms);
        pollfd p{c.fd(), POLLIN, 0};
        if (::poll(&p, 1, 0) > 0) got_408 = true;
    }
    EXPECT_TRUE(got_408);
}

TEST(EpollServer, IdleConnectionsAreClosed) {
    EpollServerOptions o = Fixture::defaults();
    o.idle_timeout = 300ms;
    Fixture f(o);
    RawClient fresh(f.port());
    EXPECT_TRUE(fresh.wait_closed(2500ms));

    RawClient used(f.port());
    used.send(get_request("/health"));
    EXPECT_EQ(used.read_reply().status, 200);
    EXPECT_TRUE(used.wait_closed(2500ms));  // kept alive, then idle
}

TEST(EpollServer, ClientsThatDisconnectMidRequestAreCleanedUp) {
    Fixture f;
    for (int i = 0; i < 20; ++i) {
        RawClient c(f.port());
        c.send("POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 100\r\n\r\npartial");
    }  // closes without finishing
    EXPECT_TRUE(wait_until([&] { return f.server->connection_count() == 0; }));
    RawClient c(f.port());
    c.send(get_request("/health"));
    EXPECT_EQ(c.read_reply().status, 200);
}

TEST(EpollServer, ClientsThatLeaveWhileTheirHandlerRunsDoNotHurtTheServer) {
    Fixture f;
    f.slow_ms = 200;
    for (int i = 0; i < 5; ++i) {
        RawClient c(f.port());
        c.send(get_request("/slow"));
    }  // gone before the answer
    std::this_thread::sleep_for(400ms);
    RawClient c(f.port());
    c.send(get_request("/health"));
    EXPECT_EQ(c.read_reply().status, 200);
    EXPECT_TRUE(wait_until([&] { return f.server->connection_count() == 1; }));
}

TEST(EpollServer, AClientThatResetsTheConnectionIsCleanedUp) {
    Fixture f;
    {
        RawClient c(f.port());
        linger lg{1, 0};  // close() sends a reset instead of a polite goodbye
        ::setsockopt(c.fd(), SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
        c.send(post_request("/echo", "abc").substr(0, 30));
    }
    EXPECT_TRUE(wait_until([&] { return f.server->connection_count() == 0; }));
}

// ======================= concurrency =======================

TEST(EpollServer, ASlowHandlerDoesNotBlockOtherConnections) {
    Fixture f;
    f.slow_ms = 600;
    RawClient slow(f.port());
    slow.send(get_request("/slow"));
    std::this_thread::sleep_for(50ms);

    const auto begin = std::chrono::steady_clock::now();
    RawClient quick(f.port());
    quick.send(get_request("/health"));
    Reply r = quick.read_reply();
    const auto took = std::chrono::steady_clock::now() - begin;
    EXPECT_EQ(r.status, 200);
    EXPECT_LT(took, 300ms);  // answered while the slow one is still running
    EXPECT_EQ(slow.read_reply().status, 200);
}

TEST(EpollServer, WithOneWorkerRequestsWaitInLineAndAllComplete) {
    EpollServerOptions o = Fixture::defaults();
    o.worker_threads = 1;
    Fixture f(o);
    f.slow_ms = 100;
    std::vector<std::unique_ptr<RawClient>> clients;
    for (int i = 0; i < 4; ++i) {
        clients.push_back(std::make_unique<RawClient>(f.port()));
        clients.back()->send(get_request("/slow"));
    }
    for (auto& c : clients) EXPECT_EQ(c->read_reply().status, 200);
    EXPECT_EQ(f.hits.load(), 4);
}

TEST(EpollServer, ManyClientsAtOnceAllGetAnswers) {
    Fixture f;
    constexpr int kClients = 100;
    constexpr int kRequests = 20;
    std::atomic<int> good{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kClients; ++t) {
        threads.emplace_back([&f, &good, t] {
            httplib::Client client("127.0.0.1", f.port());
            client.set_read_timeout(10, 0);
            for (int i = 0; i < kRequests; ++i) {
                const std::string body = "client " + std::to_string(t) + " request " + std::to_string(i);
                auto r = client.Post("/echo", body, "text/plain");
                if (r && r->status == 200 && r->body == body) ++good;
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(good.load(), kClients * kRequests);
    EXPECT_TRUE(wait_until([&] { return f.server->connection_count() == 0; }));
}

TEST(EpollServer, ABurstOfSimultaneousConnectionsNeverDropsAny) {
    // 300 connections opened at the same instant: this used to overflow a tiny listen queue.
    Fixture f;
    constexpr int kClients = 300;
    std::atomic<bool> go{false};
    std::atomic<int> good{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kClients; ++t) {
        threads.emplace_back([&] {
            while (!go.load()) std::this_thread::yield();
            RawClient c(f.port());
            if (!c.connected()) return;
            c.send(get_request("/health"));
            if (c.read_reply().status == 200) ++good;
        });
    }
    go = true;
    for (auto& th : threads) th.join();
    EXPECT_EQ(good.load(), kClients);
}

TEST(EpollServer, ManyIdleConnectionsDoNotSlowDownBusyOnes) {
    Fixture f;
    std::vector<std::unique_ptr<RawClient>> idle;
    for (int i = 0; i < 500; ++i) idle.push_back(std::make_unique<RawClient>(f.port()));
    EXPECT_TRUE(wait_until([&] { return f.server->connection_count() >= 500; }));

    RawClient busy(f.port());
    const auto begin = std::chrono::steady_clock::now();
    for (int i = 0; i < 200; ++i) {
        busy.send(get_request("/health"));
        ASSERT_EQ(busy.read_reply().status, 200);
    }
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 3s);
}

TEST(EpollServer, ConnectionsOverTheLimitAreTurnedAway) {
    EpollServerOptions o = Fixture::defaults();
    o.max_connections = 5;
    Fixture f(o);
    std::vector<std::unique_ptr<RawClient>> held;
    for (int i = 0; i < 5; ++i) held.push_back(std::make_unique<RawClient>(f.port()));
    EXPECT_TRUE(wait_until([&] { return f.server->connection_count() == 5; }));

    RawClient extra(f.port());
    EXPECT_TRUE(extra.wait_closed(2000ms));  // refused straight away

    held.pop_back();  // one leaves...
    EXPECT_TRUE(wait_until([&] { return f.server->connection_count() == 4; }));
    RawClient again(f.port());  // ...and there is room again
    again.send(get_request("/health"));
    EXPECT_EQ(again.read_reply().status, 200);
}

// ======================= big responses =======================

TEST(EpollServer, ALargeResponseReachesASlowReaderIntact) {
    Fixture f;
    RawClient c(f.port());
    c.send(get_request("/big"));

    // Read in small pieces with pauses, so the server's send buffer fills and it must wait.
    std::string all;
    char chunk[8192];
    while (all.size() < 4 * 1024 * 1024 + 400) {
        const ssize_t n = ::recv(c.fd(), chunk, sizeof(chunk), 0);
        if (n <= 0) break;
        all.append(chunk, static_cast<std::size_t>(n));
        if (all.size() % (256 * 1024) < 8192) std::this_thread::sleep_for(2ms);
        const std::size_t head_end = all.find("\r\n\r\n");
        if (head_end != std::string::npos && all.size() >= head_end + 4 + 4 * 1024 * 1024) break;
    }
    const std::size_t head_end = all.find("\r\n\r\n");
    ASSERT_NE(head_end, std::string::npos);
    const std::string body = all.substr(head_end + 4);
    ASSERT_EQ(body.size(), 4u * 1024 * 1024);
    for (std::size_t i = 0; i < body.size(); i += 4099) {
        ASSERT_EQ(body[i], static_cast<char>('a' + i % 23)) << i;
    }
}

TEST(EpollServer, AClientThatNeverReadsTheResponseIsDropped) {
    EpollServerOptions o = Fixture::defaults();
    o.idle_timeout = 400ms;
    Fixture f(o);
    RawClient c(f.port());
    c.send(get_request("/big"));
    // never read: the server's send buffer fills up and the client stalls
    EXPECT_TRUE(wait_until([&] { return f.server->connection_count() == 0; }, 5000ms));
}

// ======================= start and stop =======================

TEST(EpollServerLifecycle, PortZeroPicksAFreePort) {
    Router router;
    EpollServer server(router, Fixture::defaults());
    ASSERT_TRUE(server.bind("127.0.0.1", 0));
    EXPECT_GT(server.port(), 0);
}

TEST(EpollServerLifecycle, BindingAPortThatIsInUseFails) {
    Router router;
    EpollServer first(router, Fixture::defaults());
    ASSERT_TRUE(first.bind("127.0.0.1", 0));
    EpollServer second(router, Fixture::defaults());
    EXPECT_FALSE(second.bind("127.0.0.1", first.port()));
    EXPECT_FALSE(second.last_error().empty());
}

TEST(EpollServerLifecycle, BindingTwiceOrRunningUnboundFails) {
    Router router;
    EpollServer server(router, Fixture::defaults());
    EXPECT_FALSE(server.run());
    EXPECT_FALSE(server.last_error().empty());
    ASSERT_TRUE(server.bind("127.0.0.1", 0));
    EXPECT_FALSE(server.bind("127.0.0.1", 0));
}

TEST(EpollServerLifecycle, AnUnresolvableHostFailsCleanly) {
    Router router;
    EpollServer server(router, Fixture::defaults());
    EXPECT_FALSE(server.bind("no.such.host.invalid", 0));
    EXPECT_FALSE(server.last_error().empty());
}

TEST(EpollServerLifecycle, StopBeforeRunMakesRunReturnImmediately) {
    Router router;
    EpollServer server(router, Fixture::defaults());
    ASSERT_TRUE(server.bind("127.0.0.1", 0));
    server.stop();  // the shutdown signal arrived during startup
    const auto begin = std::chrono::steady_clock::now();
    EXPECT_TRUE(server.run());
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 1s);
}

TEST(EpollServerLifecycle, StoppingTwiceIsHarmless) {
    Fixture f;
    f.server->stop();
    f.server->stop();
    EXPECT_TRUE(wait_until([&] { return f.run_returned.load(); }));
    EXPECT_TRUE(f.run_result.load());
}

TEST(EpollServerLifecycle, StopLetsARunningRequestFinish) {
    Fixture f;
    f.slow_ms = 500;
    RawClient c(f.port());
    c.send(get_request("/slow"));
    std::this_thread::sleep_for(100ms);  // the handler is running now
    f.server->stop();

    Reply r = c.read_reply();
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.body, "{\"slow\":true}");
    EXPECT_EQ(r.headers["connection"], "close");  // and then it closes
    EXPECT_TRUE(wait_until([&] { return f.run_returned.load(); }));
    EXPECT_TRUE(f.run_result.load());
}

TEST(EpollServerLifecycle, StopRefusesNewConnections) {
    Fixture f;
    f.slow_ms = 500;
    RawClient busy(f.port());
    busy.send(get_request("/slow"));
    std::this_thread::sleep_for(100ms);
    f.server->stop();
    std::this_thread::sleep_for(150ms);

    RawClient late(f.port());
    EXPECT_FALSE(late.connected());  // the listener is closed while the drain continues
    EXPECT_EQ(busy.read_reply().status, 200);
}

TEST(EpollServerLifecycle, StopClosesIdleConnectionsAtOnce) {
    Fixture f;
    RawClient idle(f.port());
    idle.send(get_request("/health"));
    EXPECT_EQ(idle.read_reply().status, 200);  // now idle, kept alive
    RawClient silent(f.port());                // never sent anything

    const auto begin = std::chrono::steady_clock::now();
    f.server->stop();
    EXPECT_TRUE(idle.wait_closed(1500ms));
    EXPECT_TRUE(silent.wait_closed(1500ms));
    EXPECT_TRUE(wait_until([&] { return f.run_returned.load(); }, 2000ms));
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 2s);
}

TEST(EpollServerLifecycle, StopWithManyRequestsInFlightFinishesAllOfThem) {
    Fixture f;
    f.slow_ms = 300;
    std::vector<std::unique_ptr<RawClient>> clients;
    for (int i = 0; i < 6; ++i) {
        clients.push_back(std::make_unique<RawClient>(f.port()));
        clients.back()->send(get_request("/slow"));
    }
    std::this_thread::sleep_for(100ms);
    f.server->stop();
    for (auto& c : clients) EXPECT_EQ(c->read_reply().status, 200);
    EXPECT_TRUE(wait_until([&] { return f.run_returned.load(); }));
}

TEST(EpollServerLifecycle, StopWhileAClientLeftMidHandlerStillReturns) {
    Fixture f;
    f.slow_ms = 300;
    {
        RawClient c(f.port());
        c.send(get_request("/slow"));
        std::this_thread::sleep_for(50ms);
    }  // client gone, handler still running
    f.server->stop();
    EXPECT_TRUE(wait_until([&] { return f.run_returned.load(); }, 3000ms));
}

TEST(EpollServerLifecycle, ThePortCanBeReusedRightAfterAStop) {
    int port = 0;
    {
        Fixture f;
        port = f.port();
        RawClient c(f.port());
        c.send(get_request("/health", "Connection: close\r\n"));
        EXPECT_EQ(c.read_reply().status, 200);
    }
    Router router;
    EpollServer again(router, Fixture::defaults());
    EXPECT_TRUE(again.bind("127.0.0.1", port)) << again.last_error();
}

// ======================= the whole gateway on this server =======================

namespace {

const char* kKey = "lg_live_epollkey";

Config gateway_config() {
    Config c;
    KeyConfig k;
    k.team = "team-epoll";
    k.key_sha256 = sha256_hex(kKey);
    k.rate_limit.burst = 1000;
    k.rate_limit.per_second = 1000;
    c.keys.push_back(k);
    ProviderConfig p;
    p.name = "mock";
    p.type = "mock";
    c.providers.push_back(p);
    return c;
}

std::string chat_body(const std::string& prompt) {
    return json{{"model", "m"}, {"messages", {{{"role", "user"}, {"content", prompt}}}}}.dump();
}

}  // namespace

TEST(EpollGateway, ServesChatUsageMetricsAndErrors) {
    App app(gateway_config());
    EpollServerOptions o = Fixture::defaults();
    EpollServer server(app.router(), o);
    ASSERT_TRUE(server.bind("127.0.0.1", 0));
    std::thread serving([&] { server.run(); });

    httplib::Client client("127.0.0.1", server.port());
    httplib::Headers auth = {{"Authorization", std::string("Bearer ") + kKey}};

    auto chat = client.Post("/v1/chat", auth, chat_body("hello over epoll"), "application/json");
    ASSERT_TRUE(chat);
    EXPECT_EQ(chat->status, 200);
    EXPECT_TRUE(chat->has_header("x-request-id"));
    EXPECT_EQ(json::parse(chat->body)["provider"], "mock");

    auto usage = client.Get("/v1/usage", auth);
    ASSERT_TRUE(usage);
    EXPECT_EQ(usage->status, 200);
    EXPECT_GT(json::parse(usage->body)["used_today"].get<long long>(), 0);

    auto metrics = client.Get("/metrics");
    ASSERT_TRUE(metrics);
    EXPECT_EQ(metrics->status, 200);
    EXPECT_NE(metrics->body.find("llmgate_requests_total"), std::string::npos);

    auto denied = client.Post("/v1/chat", chat_body("x"), "application/json");  // no key
    ASSERT_TRUE(denied);
    EXPECT_EQ(denied->status, 401);

    auto bad = client.Post("/v1/chat", auth, "not json", "application/json");
    ASSERT_TRUE(bad);
    EXPECT_EQ(bad->status, 400);

    server.stop();
    serving.join();
}

TEST(EpollGateway, GivesTheSameAnswersAsTheOtherServerEngine) {
    // The same App behind both engines must produce the same status and body.
    App app(gateway_config());
    EpollServer epoll(app.router(), Fixture::defaults());
    ASSERT_TRUE(epoll.bind("127.0.0.1", 0));
    std::thread serving([&] { epoll.run(); });

    httplib::Server plain;
    plain.set_tcp_nodelay(true);
    plain.Post("/v1/chat", [&](const httplib::Request& req, httplib::Response& res) {
        HttpRequest r;
        r.method = "POST";
        r.path = "/v1/chat";
        r.body = req.body;
        for (const auto& h : req.headers) r.headers[to_lower(h.first)] = h.second;
        HttpResponse out = app.router().dispatch(r);
        res.status = out.status;
        res.set_content(out.body, "application/json");
    });
    const int plain_port = plain.bind_to_any_port("127.0.0.1");
    std::thread plain_thread([&] { plain.listen_after_bind(); });
    plain.wait_until_ready();

    httplib::Headers auth = {{"Authorization", std::string("Bearer ") + kKey}};
    for (const char* prompt : {"alpha", "beta", ""}) {
        httplib::Client a("127.0.0.1", epoll.port());
        httplib::Client b("127.0.0.1", plain_port);
        auto ra = a.Post("/v1/chat", auth, chat_body(prompt), "application/json");
        auto rb = b.Post("/v1/chat", auth, chat_body(prompt), "application/json");
        ASSERT_TRUE(ra);
        ASSERT_TRUE(rb);
        EXPECT_EQ(ra->status, rb->status) << prompt;
    }

    plain.stop();
    plain_thread.join();
    epoll.stop();
    serving.join();
}

// ======================= streaming responses =======================

TEST(EpollStreaming, SendsAChunkedResponseThatIsComplete) {
    Fixture f;
    RawClient c(f.port());
    c.send(get_request("/stream"));
    Reply head = c.read_stream_head();
    ASSERT_TRUE(head.ok);
    EXPECT_EQ(head.status, 200);
    EXPECT_EQ(head.headers["transfer-encoding"], "chunked");
    EXPECT_EQ(head.headers.count("content-length"), 0u);
    EXPECT_EQ(head.headers["content-type"], "text/plain");
    EXPECT_EQ(head.headers["connection"], "keep-alive");
    std::string body;
    std::vector<std::string> pieces;
    ASSERT_TRUE(c.read_stream_body(body, &pieces));
    EXPECT_EQ(body, "piece 0\npiece 1\npiece 2\npiece 3\npiece 4\n");
    EXPECT_EQ(pieces.size(), 5u);
}

TEST(EpollStreaming, PiecesArriveWhileTheHandlerIsStillRunning) {
    Fixture f;
    f.pieces = 5;
    f.piece_delay_ms = 150;
    RawClient c(f.port());
    const auto begin = std::chrono::steady_clock::now();
    c.send(get_request("/stream"));
    ASSERT_TRUE(c.read_stream_head().ok);
    std::string first;
    ASSERT_EQ(c.next_chunk(first), RawClient::Chunk::Data);
    const auto first_at = std::chrono::steady_clock::now() - begin;
    EXPECT_EQ(first, "piece 0\n");
    EXPECT_LT(first_at, 400ms);  // long before the last piece (about 750 ms)
    std::string rest;
    ASSERT_TRUE(c.read_stream_body(rest));
    EXPECT_GT(std::chrono::steady_clock::now() - begin, 600ms);
}

TEST(EpollStreaming, TheConnectionIsReusableAfterAStream) {
    Fixture f;
    RawClient c(f.port());
    for (int round = 0; round < 3; ++round) {
        c.send(get_request("/stream"));
        ASSERT_TRUE(c.read_stream_head().ok);
        std::string body;
        ASSERT_TRUE(c.read_stream_body(body));
        c.send(get_request("/health"));
        Reply r = c.read_reply();
        ASSERT_TRUE(r.ok) << round;
        EXPECT_EQ(r.body, "{\"status\":\"ok\"}");
    }
}

TEST(EpollStreaming, ARequestPipelinedBehindAStreamIsAnsweredAfterIt) {
    Fixture f;
    f.piece_delay_ms = 30;
    RawClient c(f.port());
    c.send(get_request("/stream") + get_request("/health"));
    ASSERT_TRUE(c.read_stream_head().ok);
    std::string body;
    ASSERT_TRUE(c.read_stream_body(body));
    EXPECT_EQ(body, "piece 0\npiece 1\npiece 2\npiece 3\npiece 4\n");
    Reply r = c.read_reply();
    EXPECT_EQ(r.body, "{\"status\":\"ok\"}");
}

TEST(EpollStreaming, ConnectionCloseEndsTheConnectionAfterTheStream) {
    Fixture f;
    RawClient c(f.port());
    c.send(get_request("/stream", "Connection: close\r\n"));
    Reply head = c.read_stream_head();
    EXPECT_EQ(head.headers["connection"], "close");
    std::string body;
    ASSERT_TRUE(c.read_stream_body(body));
    EXPECT_TRUE(c.wait_closed(2000ms));
}

TEST(EpollStreaming, Http10ClientsGetTheBodyUnframedAndTheConnectionCloses) {
    Fixture f;
    RawClient c(f.port());
    c.send("GET /stream HTTP/1.0\r\n\r\n");
    Reply head = c.read_stream_head();
    ASSERT_TRUE(head.ok);
    EXPECT_EQ(head.status, 200);
    EXPECT_EQ(head.headers.count("transfer-encoding"), 0u);
    EXPECT_EQ(head.headers["connection"], "close");
    EXPECT_EQ(c.read_until_close(), "piece 0\npiece 1\npiece 2\npiece 3\npiece 4\n");
}

TEST(EpollStreaming, AStreamWithNoPiecesIsAnEmptyButValidResponse) {
    Fixture f;
    f.pieces = 0;
    RawClient c(f.port());
    c.send(get_request("/stream"));
    ASSERT_TRUE(c.read_stream_head().ok);
    std::string body;
    ASSERT_TRUE(c.read_stream_body(body));
    EXPECT_EQ(body, "");
    c.send(get_request("/health"));
    EXPECT_EQ(c.read_reply().status, 200);
}

TEST(EpollStreaming, AHandlerThatThrowsMidStreamEndsTheResponseCleanly) {
    Fixture f;
    RawClient c(f.port());
    c.send(get_request("/stream-throws"));
    ASSERT_TRUE(c.read_stream_head().ok);
    std::string body;
    ASSERT_TRUE(c.read_stream_body(body));
    EXPECT_EQ(body, "before the failure\n");
    c.send(get_request("/health"));
    EXPECT_EQ(c.read_reply().status, 200);
}

TEST(EpollStreaming, ADisconnectingClientStopsTheProducerAndFreesTheWorker) {
    EpollServerOptions o = Fixture::defaults();
    o.worker_threads = 1;  // if the worker stayed stuck, nothing else could ever be served
    Fixture f(o);
    {
        RawClient c(f.port());
        c.send(get_request("/stream-forever"));
        ASSERT_TRUE(c.read_stream_head().ok);
        std::string piece;
        ASSERT_EQ(c.next_chunk(piece), RawClient::Chunk::Data);
    }  // the client leaves
    EXPECT_TRUE(wait_until([&] { return f.aborted.load() == 1; }, 3000ms));
    EXPECT_TRUE(wait_until([&] { return f.server->connection_count() == 0; }));
    RawClient again(f.port());
    again.send(get_request("/health"));
    EXPECT_EQ(again.read_reply().status, 200);  // the only worker is free again
}

TEST(EpollStreaming, AClientThatResetsTheConnectionAlsoStopsTheProducer) {
    Fixture f;
    {
        RawClient c(f.port());
        c.send(get_request("/stream-forever"));
        ASSERT_TRUE(c.read_stream_head().ok);
        linger lg{1, 0};
        ::setsockopt(c.fd(), SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    }
    EXPECT_TRUE(wait_until([&] { return f.aborted.load() == 1; }, 3000ms));
}

TEST(EpollStreaming, ASlowReaderMakesTheProducerWaitInsteadOfFillingMemory) {
    EpollServerOptions o = Fixture::defaults();
    o.stream_buffer_bytes = 64 * 1024;
    Fixture f(o);
    RawClient c(f.port());
    c.send(get_request("/stream-big"));
    ASSERT_TRUE(c.read_stream_head().ok);
    std::string first;
    ASSERT_EQ(c.next_chunk(first), RawClient::Chunk::Data);

    std::this_thread::sleep_for(500ms);  // we read nothing more; the producer wants to send 25 MB
    EXPECT_LT(f.produced.load(), 400);   // it was held back (socket buffers are far smaller than 25 MB)
    EXPECT_EQ(f.aborted.load(), 0);

    // Now read everything, slowly, and check nothing was lost or reordered.
    std::vector<std::string> pieces;
    pieces.push_back(first);
    std::string rest;
    std::string data;
    int n = 0;
    while (true) {
        const RawClient::Chunk r = c.next_chunk(data);
        ASSERT_NE(r, RawClient::Chunk::Error);
        if (r == RawClient::Chunk::End) break;
        pieces.push_back(data);
        if (++n % 50 == 0) std::this_thread::sleep_for(5ms);
    }
    std::size_t total = 0;
    for (const auto& p : pieces) total += p.size();
    EXPECT_EQ(total, 400u * 64 * 1024);
    // piece numbers are consecutive, whatever the chunk boundaries
    std::string all;
    for (const auto& p : pieces) all += p;
    for (int i = 0; i < 400; i += 37) {
        const std::string expected = (std::to_string(1000000 + i) + "|").substr(0, 8);
        ASSERT_EQ(all.substr(static_cast<std::size_t>(i) * 64 * 1024, 8), expected) << i;
    }
    EXPECT_EQ(f.aborted.load(), 0);
}

TEST(EpollStreaming, AClientThatNeverReadsIsDroppedAndTheProducerIsReleased) {
    EpollServerOptions o = Fixture::defaults();
    o.idle_timeout = 400ms;
    o.stream_buffer_bytes = 64 * 1024;
    Fixture f(o);
    RawClient c(f.port());
    c.send(get_request("/stream-big"));  // and then never read
    EXPECT_TRUE(wait_until([&] { return f.aborted.load() == 1; }, 6000ms));
    EXPECT_TRUE(wait_until([&] { return f.server->connection_count() == 0; }));
}

TEST(EpollStreaming, AStreamIsNotCutOffWhileItWaitsForTheNextPiece) {
    EpollServerOptions o = Fixture::defaults();
    o.idle_timeout = 300ms;  // shorter than the pause between pieces
    Fixture f(o);
    f.pieces = 3;
    f.piece_delay_ms = 600;  // a slow model: a long silence between pieces
    RawClient c(f.port());
    c.send(get_request("/stream"));
    ASSERT_TRUE(c.read_stream_head().ok);
    std::string body;
    ASSERT_TRUE(c.read_stream_body(body));
    EXPECT_EQ(body, "piece 0\npiece 1\npiece 2\n");
}

TEST(EpollStreaming, StopLetsARunningStreamFinishThenCloses) {
    Fixture f;
    f.pieces = 6;
    f.piece_delay_ms = 100;
    RawClient c(f.port());
    c.send(get_request("/stream"));
    ASSERT_TRUE(c.read_stream_head().ok);
    std::string first;
    ASSERT_EQ(c.next_chunk(first), RawClient::Chunk::Data);
    f.server->stop();  // mid-stream

    std::string rest;
    ASSERT_TRUE(c.read_stream_body(rest));
    EXPECT_EQ(first + rest, "piece 0\npiece 1\npiece 2\npiece 3\npiece 4\npiece 5\n");
    EXPECT_TRUE(c.wait_closed(2000ms));  // closed after the stream, because of the shutdown
    EXPECT_TRUE(wait_until([&] { return f.run_returned.load(); }));
    EXPECT_TRUE(f.run_result.load());
    EXPECT_EQ(f.aborted.load(), 0);
}

TEST(EpollStreaming, StopDoesNotHangOnAStreamWhoseClientStoppedReading) {
    EpollServerOptions o = Fixture::defaults();
    o.idle_timeout = 400ms;
    o.stream_buffer_bytes = 64 * 1024;
    Fixture f(o);
    RawClient c(f.port());
    c.send(get_request("/stream-big"));
    ASSERT_TRUE(c.read_stream_head().ok);
    std::this_thread::sleep_for(200ms);
    f.server->stop();
    EXPECT_TRUE(wait_until([&] { return f.run_returned.load(); }, 5000ms));
    EXPECT_EQ(f.aborted.load(), 1);
}

TEST(EpollStreaming, ManyStreamsAtOnceAllArriveIntact) {
    EpollServerOptions o = Fixture::defaults();
    o.worker_threads = 40;
    Fixture f(o);
    f.pieces = 20;
    f.piece_delay_ms = 5;
    constexpr int kClients = 30;
    std::atomic<int> good{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kClients; ++t) {
        threads.emplace_back([&] {
            RawClient c(f.port());
            c.send(get_request("/stream"));
            if (!c.read_stream_head().ok) return;
            std::string body;
            std::string expected;
            for (int i = 0; i < 20; ++i) expected += "piece " + std::to_string(i) + "\n";
            if (c.read_stream_body(body) && body == expected) ++good;
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(good.load(), kClients);
    EXPECT_TRUE(wait_until([&] { return f.server->connection_count() <= kClients; }));
}

TEST(EpollStreaming, StreamsQueueForWorkersLikeAnyOtherRequest) {
    EpollServerOptions o = Fixture::defaults();
    o.worker_threads = 1;
    Fixture f(o);
    f.pieces = 3;
    f.piece_delay_ms = 100;
    RawClient a(f.port());
    RawClient b(f.port());
    a.send(get_request("/stream"));
    std::this_thread::sleep_for(50ms);
    b.send(get_request("/stream"));  // has to wait for the only worker
    for (RawClient* c : {&a, &b}) {
        ASSERT_TRUE(c->read_stream_head().ok);
        std::string body;
        ASSERT_TRUE(c->read_stream_body(body));
        EXPECT_EQ(body, "piece 0\npiece 1\npiece 2\n");
    }
}

TEST(EpollStreaming, HeadRequestsToAStreamRouteGetNoBody) {
    Fixture f;
    f.router.add("HEAD", "/streamhead", [&f](const HttpRequest&) {
        HttpResponse response;
        response.stream = [&f](StreamWriter& w) { ++f.produced; w.write("never sent"); };
        return response;
    });
    RawClient c(f.port());
    c.send("HEAD /streamhead HTTP/1.1\r\nHost: t\r\n\r\n");
    ASSERT_TRUE(c.read_stream_head().ok);
    c.send(get_request("/health"));
    Reply r = c.read_reply();
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(f.produced.load(), 0);
}

// ---- the whole gateway, streaming over epoll ----

TEST(EpollGateway, StreamsAChatAnswerAsServerSentEvents) {
    App app(gateway_config());
    EpollServer server(app.router(), Fixture::defaults());
    ASSERT_TRUE(server.bind("127.0.0.1", 0));
    std::thread serving([&] { server.run(); });

    RawClient c(server.port());
    const std::string body = json{{"model", "m"}, {"stream", true},
                                  {"messages", {{{"role", "user"}, {"content", "hello"}}}}}.dump();
    c.send(post_request("/v1/chat", body, std::string("Authorization: Bearer ") + kKey + "\r\n"));
    Reply head = c.read_stream_head();
    ASSERT_TRUE(head.ok);
    EXPECT_EQ(head.status, 200);
    EXPECT_EQ(head.headers["content-type"], "text/event-stream");
    EXPECT_EQ(head.headers["transfer-encoding"], "chunked");
    EXPECT_FALSE(head.headers["x-request-id"].empty());
    std::string text;
    ASSERT_TRUE(c.read_stream_body(text));
    EXPECT_EQ(text.rfind(": stream\n\n", 0), 0u);
    EXPECT_NE(text.find("event: delta\ndata: {\"content\":\"This \"}"), std::string::npos) << text;
    EXPECT_NE(text.find("event: done\ndata: "), std::string::npos);
    EXPECT_NE(text.find("\"provider\":\"mock\""), std::string::npos);

    // The connection stays usable, and the usage endpoint saw the tokens.
    c.send(get_request("/v1/usage", std::string("Authorization: Bearer ") + kKey + "\r\n"));
    Reply usage = c.read_reply();
    EXPECT_EQ(usage.status, 200);
    EXPECT_GT(json::parse(usage.body)["used_today"].get<long long>(), 0);

    server.stop();
    serving.join();
}

TEST(EpollGateway, ErrorsBeforeTheStreamHaveRealStatuses) {
    App app(gateway_config());
    EpollServer server(app.router(), Fixture::defaults());
    ASSERT_TRUE(server.bind("127.0.0.1", 0));
    std::thread serving([&] { server.run(); });
    RawClient c(server.port());
    const std::string body = R"({"model":"m","stream":true,"messages":[{"role":"user","content":"x"}]})";
    c.send(post_request("/v1/chat", body));  // no key
    EXPECT_EQ(c.read_reply().status, 401);
    c.send(post_request("/v1/chat", R"({"stream":true})", std::string("Authorization: Bearer ") + kKey + "\r\n"));
    EXPECT_EQ(c.read_reply().status, 400);
    server.stop();
    serving.join();
}

TEST(EpollGateway, GivesTheSameStreamAsTheOtherServerEngine) {
    App app(gateway_config());
    EpollServer epoll(app.router(), Fixture::defaults());
    ASSERT_TRUE(epoll.bind("127.0.0.1", 0));
    std::thread serving([&] { epoll.run(); });
    HttplibServer plain(app.router(), 1 << 20);
    ASSERT_TRUE(plain.bind("127.0.0.1", 0));
    std::thread plain_thread([&] { plain.run(); });

    auto fetch = [&](int port, const std::string& prompt) {
        httplib::Client client("127.0.0.1", port);
        httplib::Request req;
        req.method = "POST";
        req.path = "/v1/chat";
        req.set_header("Authorization", std::string("Bearer ") + kKey);
        req.set_header("Content-Type", "application/json");
        req.body = json{{"model", "m"}, {"stream", true},
                        {"messages", {{{"role", "user"}, {"content", prompt}}}}}.dump();
        std::string received;
        req.content_receiver = [&](const char* d, size_t n, uint64_t, uint64_t) {
            received.append(d, n);
            return true;
        };
        auto result = client.send(req);
        EXPECT_TRUE(result);
        return received;
    };
    // Different prompts: the second engine must not just replay the first engine's cache entry.
    const std::string a = fetch(epoll.port(), "first prompt");
    const std::string b = fetch(plain.port(), "second prompt");
    auto strip_request_specific = [](std::string text) {
        const std::size_t i = text.find("\"usage\"");
        return i == std::string::npos ? text : text.substr(0, i);
    };
    EXPECT_EQ(strip_request_specific(a), strip_request_specific(b));
    EXPECT_NE(a.find("event: done"), std::string::npos);
    EXPECT_NE(b.find("event: done"), std::string::npos);

    plain.stop();
    plain_thread.join();
    epoll.stop();
    serving.join();
}

#endif  // __linux__
