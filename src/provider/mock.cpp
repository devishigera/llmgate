#include "llmgate/provider/mock.h"

#include <thread>
#include <vector>

namespace llmgate {

int estimate_tokens(const std::string& text) {
    return static_cast<int>((text.size() + 3) / 4);
}

MockProvider::MockProvider(MockOptions options)
    : options_(std::move(options)), rng_(options_.seed) {}

void MockProvider::set_fail_next(int n) {
    std::lock_guard<std::mutex> lock(mutex_);
    options_.fail_next_n = n;
}

void MockProvider::set_fail_rate(double rate) {
    std::lock_guard<std::mutex> lock(mutex_);
    options_.fail_rate = rate;
}

void MockProvider::set_reply(const std::string& reply) {
    std::lock_guard<std::mutex> lock(mutex_);
    options_.canned_reply = reply;
}

void MockProvider::set_chunk_delay_ms(int ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    options_.chunk_delay_ms = ms;
}

void MockProvider::set_fail_after_chunks(int n) {
    std::lock_guard<std::mutex> lock(mutex_);
    options_.fail_after_chunks = n;
}

int MockProvider::cancelled_streams() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelled_;
}

int MockProvider::calls() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return calls_;
}

ChatResponse MockProvider::chat(const ChatRequest& request,
                                std::chrono::milliseconds timeout) {
    bool fail = false;
    int latency_ms = 0;
    std::string reply;
    {
        // Decide everything under the lock, then release it before sleeping
        // so a slow call never blocks other callers.
        std::lock_guard<std::mutex> lock(mutex_);
        ++calls_;
        latency_ms = options_.latency_ms;
        reply = options_.canned_reply;
        if (options_.fail_next_n > 0) {
            --options_.fail_next_n;
            fail = true;
        } else if (options_.fail_rate > 0.0) {
            std::uniform_real_distribution<double> dist(0.0, 1.0);
            fail = dist(rng_) < options_.fail_rate;
        }
    }

    if (latency_ms > 0) {
        // If the pretend latency is longer than the allowed time, wait only
        // for the allowed time and then report a timeout.
        const auto wait = std::chrono::milliseconds(latency_ms);
        if (wait > timeout) {
            std::this_thread::sleep_for(timeout);
            throw ProviderError(options_.name + ": timed out", /*transient=*/true,
                                /*timeout=*/true);
        }
        std::this_thread::sleep_for(wait);
    }

    if (fail) {
        throw ProviderError(options_.name + ": injected failure", /*transient=*/true);
    }

    ChatResponse response;
    response.model = request.model;
    response.provider = options_.name;
    response.content = reply;

    int prompt_tokens = 0;
    for (const auto& m : request.messages) prompt_tokens += estimate_tokens(m.content);
    response.usage.prompt_tokens = prompt_tokens;
    response.usage.completion_tokens = estimate_tokens(reply);
    return response;
}

namespace {
// "This is a reply" -> "This ", "is ", "a ", "reply"
std::vector<std::string> split_into_words(const std::string& text) {
    std::vector<std::string> pieces;
    std::string current;
    for (char c : text) {
        current.push_back(c);
        if (c == ' ') {
            pieces.push_back(current);
            current.clear();
        }
    }
    if (!current.empty()) pieces.push_back(current);
    return pieces;
}
}  // namespace

ChatResponse MockProvider::chat_stream(const ChatRequest& request, std::chrono::milliseconds timeout,
                                       const DeltaSink& on_delta) {
    int chunk_delay_ms = 0;
    int fail_after = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        chunk_delay_ms = options_.chunk_delay_ms;
        fail_after = options_.fail_after_chunks;
    }

    // chat() counts the call and applies the usual failure and latency rules,
    // all of which happen before the first piece is sent.
    ChatResponse whole = chat(request, timeout);

    int sent = 0;
    for (const std::string& piece : split_into_words(whole.content)) {
        if (fail_after >= 0 && sent >= fail_after) {
            throw ProviderError(options_.name + ": injected failure mid-stream", /*transient=*/true);
        }
        if (chunk_delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(chunk_delay_ms));
        if (!on_delta(piece)) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++cancelled_;
            throw StreamCancelled();
        }
        ++sent;
    }
    if (fail_after >= 0 && sent >= fail_after) {  // fail_after_chunks >= number of pieces: fail at the very end
        throw ProviderError(options_.name + ": injected failure mid-stream", /*transient=*/true);
    }
    return whole;
}

}  // namespace llmgate
