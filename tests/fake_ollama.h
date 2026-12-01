#pragma once

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// A tiny fake Ollama server for tests. It listens on a free local port and
// answers POST /api/chat the way a test tells it to.
class FakeOllama {
public:
    // What the next answers look like. Change these between calls if needed.
    int status = 200;
    std::string reply_body =
        R"({"model":"fake","message":{"role":"assistant","content":"hello from fake ollama"},)"
        R"("done":true,"prompt_eval_count":11,"eval_count":7})";
    int delay_ms = 0;

    // Streaming ("stream": true in the request). If stream_lines is not empty the answer is
    // these lines (each sent with a trailing newline unless it is the last and
    // stream_final_newline is false), one by one, with stream_delay_ms before each.
    std::vector<std::string> stream_lines;
    int stream_delay_ms = 0;
    bool stream_final_newline = true;

    FakeOllama() {
        server_.Post("/api/chat", [this](const httplib::Request& req, httplib::Response& res) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                last_body_ = req.body;
                last_content_type_ = req.get_header_value("Content-Type");
                ++calls_;
            }
            if (delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            if (status == 200 && !stream_lines.empty() && req.body.find("\"stream\":true") != std::string::npos) {
                const auto lines = stream_lines;
                res.set_chunked_content_provider(
                    "application/x-ndjson", [this, lines](size_t, httplib::DataSink& sink) {
                        for (size_t i = 0; i < lines.size(); ++i) {
                            if (stream_delay_ms > 0) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(stream_delay_ms));
                            }
                            std::string line = lines[i];
                            if (i + 1 < lines.size() || stream_final_newline) line += "\n";
                            if (!sink.write(line.data(), line.size())) {
                                ++client_left_;  // the gateway hung up on us
                                return false;
                            }
                        }
                        sink.done();
                        return true;
                    });
                return;
            }
            res.status = status;
            res.set_content(reply_body, "application/json");
        });
        port_ = server_.bind_to_any_port("127.0.0.1");
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }

    ~FakeOllama() { stop(); }

    void stop() {
        server_.stop();
        if (thread_.joinable()) thread_.join();
    }

    int port() const { return port_; }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }

    std::string last_body() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_body_;
    }
    std::string last_content_type() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_content_type_;
    }
    int calls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return calls_;
    }
    // How many streamed answers were cut off because the client hung up.
    int client_left() const { return client_left_.load(); }

private:
    httplib::Server server_;
    std::thread thread_;
    int port_ = 0;
    mutable std::mutex mutex_;
    std::string last_body_;
    std::string last_content_type_;
    int calls_ = 0;
    std::atomic<int> client_left_{0};
};
