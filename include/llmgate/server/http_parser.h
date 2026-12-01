#pragma once

#include <cstddef>
#include <string>

#include "llmgate/server/http_types.h"

namespace llmgate {

// A small, strict HTTP/1.x request parser and response writer used by our own
// server. It is plain string-in, struct-out code with no sockets, so it is easy
// to test (including with random garbage).
//
// What is supported: request line, headers, bodies sized by Content-Length,
// keep-alive, "Expect: 100-continue". What is refused on purpose:
//   chunked request bodies (501), HTTP versions other than 1.0/1.1 (505),
//   anything malformed (400), oversized headers (431) or bodies (413).
// Being strict here is a security feature: sloppy parsers are how
// "request smuggling" attacks happen.

struct ParseLimits {
    std::size_t max_header_bytes = 16 * 1024;  // request line + all headers
    std::size_t max_body_bytes = 1024 * 1024;
    std::size_t max_headers = 100;
    std::size_t max_target_bytes = 8 * 1024;
};

enum class ParseStatus {
    Incomplete,  // need more bytes
    Complete,    // `request` is filled in, `consumed` bytes were used
    Error,       // answer with error_status / error_code / error_message, then close
};

struct ParsedRequest {
    HttpRequest request;
    bool keep_alive = true;
    bool http11 = true;  // false for HTTP/1.0 (which has no chunked responses)
    std::size_t consumed = 0;

    // Meaningful for Incomplete: the headers are in and the client is waiting for
    // "100 Continue" before it sends the body.
    bool expects_continue = false;

    int error_status = 0;
    std::string error_code;
    std::string error_message;
};

ParseStatus parse_http_request(const std::string& buffer, const ParseLimits& limits,
                               ParsedRequest& out);

// "OK", "Too Many Requests", ... ("Unknown" for codes we never send).
const char* reason_phrase(int status);

// The bytes to send: status line, headers (content-length and connection are
// always set by us), blank line, body. head_only drops the body but keeps the
// content-length, as HEAD requires. CR/LF inside header values are removed so a
// value can never inject extra headers.
std::string serialize_response(const HttpResponse& response, bool keep_alive, bool head_only = false);

// Streaming responses (no content-length; the body is sent piece by piece).
//   chunked = true  (HTTP/1.1): "transfer-encoding: chunked"; every piece is framed by
//                   encode_chunk() and the body ends with kFinalChunk.
//   chunked = false (HTTP/1.0): the pieces are sent as they are and the end of the body
//                   is the end of the connection, so keep_alive must be false.
std::string serialize_stream_head(const HttpResponse& response, bool keep_alive, bool chunked);

// "<hex length>\r\n<data>\r\n". Empty data gives "" (a zero-length chunk would end the body).
std::string encode_chunk(const std::string& data);

extern const char* const kFinalChunk;  // "0\r\n\r\n"

}  // namespace llmgate
