#include "llmgate/server/http_parser.h"

#include <cstdio>

#include <algorithm>
#include <cctype>
#include <cstring>

namespace llmgate {

namespace {

bool is_token_char(unsigned char c) {
    if (std::isalnum(c)) return true;
    return c != 0 && std::strchr("!#$%&'*+-.^_`|~", c) != nullptr;
}

bool all_token_chars(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) {
        return is_token_char(static_cast<unsigned char>(c));
    });
}

bool has_bad_control_char(const std::string& s) {
    return std::any_of(s.begin(), s.end(), [](char ch) {
        const unsigned char c = static_cast<unsigned char>(ch);
        return c == 0 || (c < 0x20 && c != '\t') || c == 0x7f;
    });
}

std::string trim_spaces(const std::string& s) {
    std::size_t begin = 0, end = s.size();
    while (begin < end && (s[begin] == ' ' || s[begin] == '\t')) ++begin;
    while (end > begin && (s[end - 1] == ' ' || s[end - 1] == '\t')) --end;
    return s.substr(begin, end - begin);
}

// True if the comma-separated `value` contains `token` (case-insensitive).
bool has_token(const std::string& value, const std::string& token) {
    std::size_t pos = 0;
    while (pos <= value.size()) {
        std::size_t comma = value.find(',', pos);
        if (comma == std::string::npos) comma = value.size();
        if (to_lower(trim_spaces(value.substr(pos, comma - pos))) == token) return true;
        pos = comma + 1;
    }
    return false;
}

ParseStatus fail(ParsedRequest& out, int status, const char* code, const char* message) {
    out.error_status = status;
    out.error_code = code;
    out.error_message = message;
    return ParseStatus::Error;
}

}  // namespace

ParseStatus parse_http_request(const std::string& buffer, const ParseLimits& limits,
                               ParsedRequest& out) {
    out = ParsedRequest{};

    // 1. Do we have the whole header block yet?
    const std::size_t header_end = buffer.find("\r\n\r\n");
    if (header_end == std::string::npos) {
        if (buffer.size() > limits.max_header_bytes) {
            return fail(out, 431, "headers_too_large", "the request headers are too large");
        }
        return ParseStatus::Incomplete;
    }
    if (header_end + 4 > limits.max_header_bytes) {
        return fail(out, 431, "headers_too_large", "the request headers are too large");
    }
    const std::string head = buffer.substr(0, header_end);

    // 2. Request line: METHOD SP target SP HTTP/1.x
    const std::size_t line_end = head.find("\r\n");
    const std::string request_line = head.substr(0, line_end);
    const std::size_t sp1 = request_line.find(' ');
    const std::size_t sp2 = request_line.rfind(' ');
    if (sp1 == std::string::npos || sp2 == sp1) {
        return fail(out, 400, "bad_request", "malformed request line");
    }
    const std::string method = request_line.substr(0, sp1);
    const std::string target = request_line.substr(sp1 + 1, sp2 - sp1 - 1);
    const std::string version = request_line.substr(sp2 + 1);

    if (method.size() > 16 || !all_token_chars(method) ||
        !std::all_of(method.begin(), method.end(), [](char c) { return c >= 'A' && c <= 'Z'; })) {
        return fail(out, 400, "bad_request", "malformed request method");
    }
    if (target.empty() || target[0] != '/' || has_bad_control_char(target) ||
        target.find(' ') != std::string::npos) {
        return fail(out, 400, "bad_request", "malformed request target");
    }
    if (target.size() > limits.max_target_bytes) {
        return fail(out, 414, "uri_too_long", "the request target is too long");
    }
    if (version.size() != 8 || version.compare(0, 5, "HTTP/") != 0 || !std::isdigit(static_cast<unsigned char>(version[5])) ||
        version[6] != '.' || !std::isdigit(static_cast<unsigned char>(version[7]))) {
        return fail(out, 400, "bad_request", "malformed HTTP version");
    }
    if (version != "HTTP/1.1" && version != "HTTP/1.0") {
        return fail(out, 505, "version_not_supported", "only HTTP/1.0 and HTTP/1.1 are supported");
    }
    const bool http11 = version == "HTTP/1.1";

    // The path is what the router sees: no query string, no fragment, no decoding.
    out.request.method = method;
    out.request.path = target.substr(0, target.find_first_of("?#"));

    // 3. Headers
    std::size_t header_count = 0;
    std::size_t pos = line_end == std::string::npos ? head.size() : line_end + 2;
    while (pos < head.size()) {
        std::size_t eol = head.find("\r\n", pos);
        if (eol == std::string::npos) eol = head.size();
        const std::string line = head.substr(pos, eol - pos);
        pos = eol + 2;

        if (line.empty()) return fail(out, 400, "bad_request", "empty header line");
        if (line[0] == ' ' || line[0] == '\t') {
            return fail(out, 400, "bad_request", "folded header lines are not allowed");
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0) {
            return fail(out, 400, "bad_request", "malformed header line");
        }
        const std::string name = line.substr(0, colon);
        if (!all_token_chars(name)) {  // also rejects "Name : value" (space before the colon)
            return fail(out, 400, "bad_request", "malformed header name");
        }
        const std::string value = trim_spaces(line.substr(colon + 1));
        if (has_bad_control_char(value)) {
            return fail(out, 400, "bad_request", "illegal character in a header value");
        }
        if (++header_count > limits.max_headers) {
            return fail(out, 431, "headers_too_large", "too many request headers");
        }

        const std::string key = to_lower(name);
        auto existing = out.request.headers.find(key);
        if (existing == out.request.headers.end()) {
            out.request.headers[key] = value;
        } else if (key == "content-length") {
            if (existing->second != value) {
                return fail(out, 400, "bad_request", "conflicting content-length headers");
            }
        } else {
            existing->second += ", " + value;
        }
    }

    // 4. How long is the body?
    if (out.request.headers.count("transfer-encoding")) {
        if (out.request.headers.count("content-length")) {
            return fail(out, 400, "bad_request", "both transfer-encoding and content-length were sent");
        }
        return fail(out, 501, "not_implemented", "chunked request bodies are not supported; send a content-length");
    }
    std::size_t body_length = 0;
    auto cl = out.request.headers.find("content-length");
    if (cl != out.request.headers.end()) {
        const std::string& text = cl->second;
        if (text.empty() || text.size() > 18 ||
            !std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            return fail(out, 400, "bad_request", "invalid content-length");
        }
        body_length = static_cast<std::size_t>(std::stoull(text));
        if (body_length > limits.max_body_bytes) {
            return fail(out, 413, "payload_too_large", "the request body is too large");
        }
    }

    // 5. Connection handling
    std::string connection;
    auto conn = out.request.headers.find("connection");
    if (conn != out.request.headers.end()) connection = conn->second;
    out.http11 = http11;
    out.keep_alive = http11 ? !has_token(connection, "close") : has_token(connection, "keep-alive");

    // 6. Is the body here yet?
    const std::size_t total = header_end + 4 + body_length;
    if (buffer.size() < total) {
        auto expect = out.request.headers.find("expect");
        out.expects_continue = http11 && expect != out.request.headers.end() &&
                               to_lower(expect->second) == "100-continue";
        return ParseStatus::Incomplete;
    }
    out.request.body = buffer.substr(header_end + 4, body_length);
    out.consumed = total;
    return ParseStatus::Complete;
}

const char* reason_phrase(int status) {
    switch (status) {
        case 100: return "Continue";
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 413: return "Payload Too Large";
        case 414: return "URI Too Long";
        case 415: return "Unsupported Media Type";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        case 505: return "HTTP Version Not Supported";
        default: return "Unknown";
    }
}

namespace {
std::string without_line_breaks(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (char c : value) {
        if (c != '\r' && c != '\n') out.push_back(c);
    }
    return out;
}
}  // namespace

std::string serialize_response(const HttpResponse& response, bool keep_alive, bool head_only) {
    std::string out;
    out.reserve(response.body.size() + 256);
    out += "HTTP/1.1 " + std::to_string(response.status) + " " + reason_phrase(response.status) + "\r\n";

    bool has_content_type = false;
    for (const auto& header : response.headers) {
        const std::string name = to_lower(without_line_breaks(header.first));
        if (name == "content-length" || name == "connection" || name == "transfer-encoding") continue;
        if (name == "content-type") has_content_type = true;
        out += name + ": " + without_line_breaks(header.second) + "\r\n";
    }
    if (!has_content_type && !response.body.empty()) out += "content-type: text/plain\r\n";
    out += "content-length: " + std::to_string(response.body.size()) + "\r\n";
    out += keep_alive ? "connection: keep-alive\r\n" : "connection: close\r\n";
    out += "\r\n";
    if (!head_only) out += response.body;
    return out;
}

const char* const kFinalChunk = "0\r\n\r\n";

std::string serialize_stream_head(const HttpResponse& response, bool keep_alive, bool chunked) {
    std::string out;
    out += "HTTP/1.1 " + std::to_string(response.status) + " " + reason_phrase(response.status) + "\r\n";
    bool has_content_type = false;
    for (const auto& header : response.headers) {
        const std::string name = to_lower(without_line_breaks(header.first));
        if (name == "content-length" || name == "connection" || name == "transfer-encoding") continue;
        if (name == "content-type") has_content_type = true;
        out += name + ": " + without_line_breaks(header.second) + "\r\n";
    }
    if (!has_content_type) out += "content-type: application/octet-stream\r\n";
    if (chunked) out += "transfer-encoding: chunked\r\n";
    out += (keep_alive && chunked) ? "connection: keep-alive\r\n" : "connection: close\r\n";
    out += "\r\n";
    return out;
}

std::string encode_chunk(const std::string& data) {
    if (data.empty()) return std::string();
    char size[24];
    std::snprintf(size, sizeof(size), "%zx", data.size());
    std::string out = size;
    out += "\r\n";
    out += data;
    out += "\r\n";
    return out;
}

}  // namespace llmgate
