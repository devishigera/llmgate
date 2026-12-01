#pragma once

#include <chrono>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace llmgate {

struct Message {
    std::string role;     // "system", "user" or "assistant"
    std::string content;
};

struct ChatRequest {
    std::string model;
    std::vector<Message> messages;
    int max_tokens = 256;
    bool stream = false;
};

struct Usage {
    int prompt_tokens = 0;
    int completion_tokens = 0;
    int total() const { return prompt_tokens + completion_tokens; }
};

struct ChatResponse {
    std::string model;
    std::string provider;  // which provider answered
    std::string content;
    Usage usage;
};

// Thrown by a provider when a call fails.
//   transient(): retrying (or trying another provider) could help,
//                for example a timeout or a 5xx answer.
//   timeout():   the call took longer than the allowed time.
class ProviderError : public std::runtime_error {
public:
    ProviderError(const std::string& message, bool transient, bool timeout = false)
        : std::runtime_error(message), transient_(transient), timeout_(timeout) {}

    bool transient() const { return transient_; }
    bool timeout() const { return timeout_; }

private:
    bool transient_;
    bool timeout_;
};

// Receives the pieces of a streamed answer, in order. Returns false to say
// "stop, nobody is listening any more" (the client disconnected).
using DeltaSink = std::function<bool(const std::string& text)>;

// Thrown by chat_stream() when the sink returned false. It is not a provider
// failure: the provider was healthy, the client left.
class StreamCancelled : public std::runtime_error {
public:
    StreamCancelled() : std::runtime_error("the client stopped listening") {}
};

// Thrown by ProviderRouter::chat_stream() when a provider fails AFTER some text
// was already sent to the client. Retrying or switching provider would repeat or
// scramble text the client already has, so the stream just ends with an error.
class StreamInterrupted : public std::runtime_error {
public:
    StreamInterrupted(const std::string& what, bool timeout)
        : std::runtime_error(what), timeout_(timeout) {}
    bool timeout() const { return timeout_; }

private:
    bool timeout_;
};

// Anything that can answer a chat request: a real model server or a fake.
class Provider {
public:
    virtual ~Provider() = default;
    virtual ChatResponse chat(const ChatRequest& request,
                              std::chrono::milliseconds timeout) = 0;

    // Like chat(), but gives the text to `on_delta` piece by piece while the model
    // is still writing. Returns the complete answer (all text, token counts) at the end.
    // Throws ProviderError on failure, StreamCancelled if on_delta returned false.
    // `timeout` is the longest the provider may stay silent, not the whole answer.
    // The default makes any provider streamable: it sends the whole answer as one piece.
    virtual ChatResponse chat_stream(const ChatRequest& request, std::chrono::milliseconds timeout,
                                     const DeltaSink& on_delta) {
        ChatResponse response = chat(request, timeout);
        if (!response.content.empty() && !on_delta(response.content)) throw StreamCancelled();
        return response;
    }

    virtual std::string name() const = 0;
};

}  // namespace llmgate
