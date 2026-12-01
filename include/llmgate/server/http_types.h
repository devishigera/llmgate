#pragma once

#include <functional>
#include <map>
#include <string>

namespace llmgate {

// Our own small request/response types. Handlers only use these, never
// httplib directly, so the same handlers can later run on the epoll server.
// Header names are stored in lower case ("content-type") so lookups are simple.
struct HttpRequest {
    std::string method;  // "GET", "POST", ...
    std::string path;    // "/v1/chat" (no query string)
    std::string body;
    std::map<std::string, std::string> headers;

    // Returns the header value, or "" if it is missing. `name` may be any case.
    std::string header(const std::string& name) const;
};

// Where a streamed body goes. The server implements it; a handler only calls write().
//   write() returns false once the client is gone (or the server is shutting the
//   connection down). The producer must then stop at once.
// It may block: a client that reads slowly makes write() wait, so a stream can
// never pile up unbounded data in memory.
class StreamWriter {
public:
    virtual ~StreamWriter() = default;
    virtual bool write(const std::string& data) = 0;
};

// Produces a streamed body by calling writer.write() any number of times.
// It runs on a server worker thread, after the status and headers were sent, and
// must not throw (the server ends the response if it does).
using StreamProducer = std::function<void(StreamWriter&)>;

struct HttpResponse {
    int status = 200;
    std::string body;
    std::map<std::string, std::string> headers;

    // If set, `body` is ignored: the status and headers go out first, then the
    // producer sends the body piece by piece (used for Server-Sent Events).
    StreamProducer stream;
};

std::string to_lower(const std::string& text);

// {"error":{"code":"...","message":"..."}} with Content-Type application/json.
// Every error in LLMGate uses this one format.
HttpResponse error_response(int status, const std::string& code, const std::string& message);

// A 200-style response with a JSON body.
HttpResponse json_response(int status, const std::string& json_text);

}  // namespace llmgate
