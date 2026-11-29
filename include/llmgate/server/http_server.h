#pragma once

#include <string>

namespace llmgate {

// What main() needs from an HTTP server, whichever engine is behind it
// (cpp-httplib's thread-per-connection server, or our own epoll server).
// The handlers never see this: they only see HttpRequest and HttpResponse.
class HttpServer {
public:
    virtual ~HttpServer() = default;

    // Opens the listening socket. Port 0 means "any free port" (see port()).
    // Returns false if it cannot (address in use, bad host...).
    virtual bool bind(const std::string& host, int port) = 0;

    // Serves requests until stop() is called, then returns true.
    // Returns false if serving failed. Call after a successful bind().
    virtual bool run() = 0;

    // Stops accepting new connections and lets running requests finish.
    // Safe to call from any thread, even before run() has started.
    virtual void stop() = 0;

    // The port actually in use (useful after bind(host, 0)).
    virtual int port() const = 0;
};

}  // namespace llmgate
