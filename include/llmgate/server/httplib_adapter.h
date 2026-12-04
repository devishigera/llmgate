#pragma once

#include <httplib.h>

#include <chrono>
#include <cstddef>
#include <thread>

#include "llmgate/server/http_server.h"
#include "llmgate/server/router.h"

namespace llmgate {

// Connects an httplib server to our Router. httplib only sees plain
// requests; every decision is made by the Router and the handlers.
// Bodies larger than `max_body_bytes` are refused by httplib with 413.
// The router must outlive the server.
inline void install_router(httplib::Server& server, const Router& router,
                           std::size_t max_body_bytes) {
    server.set_payload_max_length(max_body_bytes);
    server.set_tcp_nodelay(true);

    auto handle = [&router](const httplib::Request& req, httplib::Response& res) {
        HttpRequest request;
        request.method = req.method;
        request.path = req.path;
        request.body = req.body;
        for (const auto& header : req.headers) {
            request.headers[to_lower(header.first)] = header.second;
        }

        const HttpResponse response = router.dispatch(request);

        res.status = response.status;
        std::string content_type = "text/plain";
        for (const auto& header : response.headers) {
            if (header.first == "content-type") {
                content_type = header.second;
            } else {
                res.set_header(header.first, header.second);
            }
        }

        if (response.stream) {
            // httplib calls this once the status and headers are out. We run the producer in
            // one go (it writes as it likes), then say we are done.
            StreamProducer producer = response.stream;
            res.set_chunked_content_provider(content_type, [producer](std::size_t, httplib::DataSink& sink) {
                struct SinkWriter : StreamWriter {
                    explicit SinkWriter(httplib::DataSink& s) : sink(s) {}
                    bool write(const std::string& data) override {
                        if (data.empty()) return true;
                        return sink.write(data.data(), data.size());  // false: the client is gone
                    }
                    httplib::DataSink& sink;
                } writer(sink);
                try {
                    producer(writer);
                } catch (...) {  // NOLINT(bugprone-empty-catch)
                    // A producer must not throw; if it does, the stream simply ends.
                }
                sink.done();
                return true;
            });
            return;
        }
        res.set_content(response.body, content_type);
    };

    // Catch every path and method so the Router can answer 404 and 405 itself.
    server.Get(".*", handle);
    server.Post(".*", handle);
    server.Put(".*", handle);
    server.Delete(".*", handle);
    server.Patch(".*", handle);
    server.Options(".*", handle);
}

// Stops the server, waiting briefly if it has not started listening yet.
// (httplib ignores stop() before listen() has begun, so a signal that arrives
// during startup would otherwise be lost and the server would run forever.)
// Existing requests are allowed to finish; new connections are refused.
inline void stop_server_when_running(httplib::Server& server,
                                     std::chrono::milliseconds max_wait = std::chrono::seconds(5)) {
    const auto give_up = std::chrono::steady_clock::now() + max_wait;
    while (!server.is_running() && std::chrono::steady_clock::now() < give_up) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    server.stop();
}

// The cpp-httplib engine behind the common HttpServer interface.
class HttplibServer : public HttpServer {
public:
    HttplibServer(const Router& router, std::size_t max_body_bytes) {
        install_router(server_, router, max_body_bytes);
    }

    bool bind(const std::string& host, int port) override {
        if (port == 0) {
            const int chosen = server_.bind_to_any_port(host);
            if (chosen < 0) return false;
            port_ = chosen;
            return true;
        }
        if (!server_.bind_to_port(host, port)) return false;
        port_ = port;
        return true;
    }
    bool run() override { return server_.listen_after_bind(); }
    void stop() override { stop_server_when_running(server_); }
    int port() const override { return port_; }

private:
    httplib::Server server_;
    int port_ = 0;
};

}  // namespace llmgate

