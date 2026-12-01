#include <gtest/gtest.h>

#include <random>
#include <string>

#include "llmgate/server/http_parser.h"

using namespace llmgate;

namespace {

ParseStatus parse(const std::string& text, ParsedRequest& out, ParseLimits limits = {}) {
    return parse_http_request(text, limits, out);
}

std::string get(const std::string& path = "/health", const std::string& extra = "") {
    return "GET " + path + " HTTP/1.1\r\nHost: x\r\n" + extra + "\r\n";
}

std::string post(const std::string& path, const std::string& body, const std::string& extra = "") {
    return "POST " + path + " HTTP/1.1\r\nHost: x\r\nContent-Length: " + std::to_string(body.size()) +
           "\r\n" + extra + "\r\n" + body;
}

// Expects an error and checks its status.
void expect_error(const std::string& text, int status, ParseLimits limits = {}) {
    ParsedRequest r;
    ASSERT_EQ(parse(text, r, limits), ParseStatus::Error) << text;
    EXPECT_EQ(r.error_status, status) << text;
    EXPECT_FALSE(r.error_code.empty());
    EXPECT_FALSE(r.error_message.empty());
}

}  // namespace

// ======================= good requests =======================

TEST(HttpParser, ParsesASimpleGet) {
    ParsedRequest r;
    const std::string text = get("/health");
    ASSERT_EQ(parse(text, r), ParseStatus::Complete);
    EXPECT_EQ(r.request.method, "GET");
    EXPECT_EQ(r.request.path, "/health");
    EXPECT_EQ(r.request.body, "");
    EXPECT_EQ(r.request.headers.at("host"), "x");
    EXPECT_EQ(r.consumed, text.size());
    EXPECT_TRUE(r.keep_alive);
}

TEST(HttpParser, ParsesAPostWithABody) {
    ParsedRequest r;
    const std::string text = post("/v1/chat", "{\"a\":1}", "Content-Type: application/json\r\n");
    ASSERT_EQ(parse(text, r), ParseStatus::Complete);
    EXPECT_EQ(r.request.method, "POST");
    EXPECT_EQ(r.request.body, "{\"a\":1}");
    EXPECT_EQ(r.request.headers.at("content-type"), "application/json");
    EXPECT_EQ(r.consumed, text.size());
}

TEST(HttpParser, BodiesMayContainAnyBytes) {
    ParsedRequest r;
    const std::string body("a\r\n\r\nb\0c\xff", 9);
    ASSERT_EQ(parse(post("/x", body), r), ParseStatus::Complete);
    EXPECT_EQ(r.request.body, body);
}

TEST(HttpParser, StripsQueryStringAndFragmentFromThePath) {
    ParsedRequest r;
    ASSERT_EQ(parse(get("/v1/usage?x=1&y=2"), r), ParseStatus::Complete);
    EXPECT_EQ(r.request.path, "/v1/usage");
    ASSERT_EQ(parse(get("/a#frag"), r), ParseStatus::Complete);
    EXPECT_EQ(r.request.path, "/a");
}

TEST(HttpParser, HeaderNamesAreLowerCasedAndValuesTrimmed) {
    ParsedRequest r;
    ASSERT_EQ(parse(get("/", "X-Custom-Thing:   spaced value \t\r\nAUTHORIZATION: Bearer abc\r\n"), r),
              ParseStatus::Complete);
    EXPECT_EQ(r.request.headers.at("x-custom-thing"), "spaced value");
    EXPECT_EQ(r.request.headers.at("authorization"), "Bearer abc");
}

TEST(HttpParser, RepeatedHeadersAreJoined) {
    ParsedRequest r;
    ASSERT_EQ(parse(get("/", "Accept: a\r\nAccept: b\r\n"), r), ParseStatus::Complete);
    EXPECT_EQ(r.request.headers.at("accept"), "a, b");
}

TEST(HttpParser, EmptyHeaderValueIsAllowed) {
    ParsedRequest r;
    ASSERT_EQ(parse(get("/", "X-Empty:\r\n"), r), ParseStatus::Complete);
    EXPECT_EQ(r.request.headers.at("x-empty"), "");
}

TEST(HttpParser, TheSameContentLengthTwiceIsFine) {
    ParsedRequest r;
    ASSERT_EQ(parse("POST /x HTTP/1.1\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\nhi", r),
              ParseStatus::Complete);
    EXPECT_EQ(r.request.body, "hi");
}

TEST(HttpParser, OnlyTheFirstOfSeveralPipelinedRequestsIsConsumed) {
    const std::string first = post("/a", "one");
    const std::string second = get("/b");
    ParsedRequest r;
    ASSERT_EQ(parse(first + second, r), ParseStatus::Complete);
    EXPECT_EQ(r.request.path, "/a");
    EXPECT_EQ(r.consumed, first.size());
    ASSERT_EQ(parse((first + second).substr(r.consumed), r), ParseStatus::Complete);
    EXPECT_EQ(r.request.path, "/b");
}

// ======================= keep-alive =======================

TEST(HttpParser, KeepAliveDefaultsFollowTheHttpVersion) {
    ParsedRequest r;
    ASSERT_EQ(parse("GET / HTTP/1.1\r\n\r\n", r), ParseStatus::Complete);
    EXPECT_TRUE(r.keep_alive);
    ASSERT_EQ(parse("GET / HTTP/1.0\r\n\r\n", r), ParseStatus::Complete);
    EXPECT_FALSE(r.keep_alive);
}

TEST(HttpParser, ConnectionHeaderOverridesTheDefault) {
    ParsedRequest r;
    ASSERT_EQ(parse("GET / HTTP/1.1\r\nConnection: close\r\n\r\n", r), ParseStatus::Complete);
    EXPECT_FALSE(r.keep_alive);
    ASSERT_EQ(parse("GET / HTTP/1.1\r\nConnection: Keep-Alive, Close\r\n\r\n", r), ParseStatus::Complete);
    EXPECT_FALSE(r.keep_alive);
    ASSERT_EQ(parse("GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n", r), ParseStatus::Complete);
    EXPECT_TRUE(r.keep_alive);
}

// ======================= incomplete input =======================

TEST(HttpParser, NeedsMoreBytesUntilTheHeadersEnd) {
    ParsedRequest r;
    EXPECT_EQ(parse("", r), ParseStatus::Incomplete);
    EXPECT_EQ(parse("GET /health HTTP/1.1\r\nHost: x\r\n", r), ParseStatus::Incomplete);
    EXPECT_EQ(parse("GET /health HTTP/1.1\r\nHost: x\r\n\r", r), ParseStatus::Incomplete);
}

TEST(HttpParser, NeedsMoreBytesUntilTheBodyIsComplete) {
    ParsedRequest r;
    const std::string full = post("/x", "0123456789");
    EXPECT_EQ(parse(full.substr(0, full.size() - 1), r), ParseStatus::Incomplete);
    EXPECT_EQ(parse(full, r), ParseStatus::Complete);
}

TEST(HttpParser, EveryPrefixOfAValidRequestIsIncompleteNeverAnError) {
    const std::string full = post("/v1/chat?x=1", "{\"model\":\"m\"}", "Authorization: Bearer k\r\nAccept: */*\r\n");
    for (std::size_t n = 0; n < full.size(); ++n) {
        ParsedRequest r;
        ASSERT_EQ(parse(full.substr(0, n), r), ParseStatus::Incomplete) << "prefix of " << n << " bytes";
    }
    ParsedRequest r;
    EXPECT_EQ(parse(full, r), ParseStatus::Complete);
}

TEST(HttpParser, ExpectContinueIsReportedWhileTheBodyIsMissing) {
    ParsedRequest r;
    const std::string headers =
        "POST /x HTTP/1.1\r\nContent-Length: 10\r\nExpect: 100-continue\r\n\r\n";
    ASSERT_EQ(parse(headers, r), ParseStatus::Incomplete);
    EXPECT_TRUE(r.expects_continue);
    ASSERT_EQ(parse(headers + "0123456789", r), ParseStatus::Complete);
    EXPECT_FALSE(r.expects_continue);
    // Without the header there is nothing to acknowledge.
    ASSERT_EQ(parse("POST /x HTTP/1.1\r\nContent-Length: 10\r\n\r\n", r), ParseStatus::Incomplete);
    EXPECT_FALSE(r.expects_continue);
}

// ======================= bad requests =======================

TEST(HttpParser, RejectsMalformedRequestLines) {
    expect_error("GET\r\n\r\n", 400);
    expect_error("GET /x\r\n\r\n", 400);
    expect_error("GET  /x HTTP/1.1\r\n\r\n", 400);       // two spaces
    expect_error("get /x HTTP/1.1\r\n\r\n", 400);        // lower-case method
    expect_error("G@T /x HTTP/1.1\r\n\r\n", 400);
    expect_error("GET x HTTP/1.1\r\n\r\n", 400);         // target must start with /
    expect_error("GET http://host/x HTTP/1.1\r\n\r\n", 400);
    expect_error("GET /x HTTP/one\r\n\r\n", 400);
    expect_error("GET /x HTTP/1.11\r\n\r\n", 400);
    expect_error("GET /x\tHTTP/1.1\r\n\r\n", 400);
    expect_error("GET /a b HTTP/1.1\r\n\r\n", 400);
    expect_error(std::string("GET /a\0b HTTP/1.1\r\n\r\n", 21), 400);
    expect_error("\r\n\r\n", 400);
}

TEST(HttpParser, RejectsUnsupportedHttpVersions) {
    expect_error("GET /x HTTP/2.0\r\n\r\n", 505);
    expect_error("GET /x HTTP/0.9\r\n\r\n", 505);
    expect_error("GET /x HTTP/1.2\r\n\r\n", 505);
}

TEST(HttpParser, RejectsMalformedHeaders) {
    expect_error(get("/", "NoColonHere\r\n"), 400);
    expect_error(get("/", ": value\r\n"), 400);
    expect_error(get("/", "Bad Name: v\r\n"), 400);
    expect_error(get("/", "Name : v\r\n"), 400);         // space before the colon
    expect_error(get("/", "Name: v\r\n continued\r\n"), 400);   // folded line
    expect_error(get("/", "Name: v\r\n\tcontinued\r\n"), 400);
    expect_error(get("/", std::string("Name: a\0b\r\n", 11)), 400);
    expect_error(get("/", "Name: a\x01" "b\r\n"), 400);
    expect_error(get("/", "Name: a\x7f" "b\r\n"), 400);
}

TEST(HttpParser, BareLineFeedsAreNotAccepted) {
    ParsedRequest r;
    EXPECT_EQ(parse("GET / HTTP/1.1\nHost: x\n\n", r), ParseStatus::Incomplete);  // never "complete"
}

TEST(HttpParser, RejectsBadContentLengths) {
    expect_error("POST /x HTTP/1.1\r\nContent-Length: abc\r\n\r\n", 400);
    expect_error("POST /x HTTP/1.1\r\nContent-Length: -1\r\n\r\n", 400);
    expect_error("POST /x HTTP/1.1\r\nContent-Length: +5\r\n\r\n", 400);
    expect_error("POST /x HTTP/1.1\r\nContent-Length: 5 5\r\n\r\n", 400);
    expect_error("POST /x HTTP/1.1\r\nContent-Length:\r\n\r\n", 400);
    expect_error("POST /x HTTP/1.1\r\nContent-Length: 99999999999999999999\r\n\r\n", 400);
    expect_error("POST /x HTTP/1.1\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\n", 400);
}

TEST(HttpParser, RejectsChunkedBodiesAndTheSmugglingCombination) {
    expect_error("POST /x HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", 501);
    expect_error("POST /x HTTP/1.1\r\nTransfer-Encoding: gzip\r\n\r\n", 501);
    // Both headers at once is the classic request-smuggling trick: refuse outright.
    expect_error("POST /x HTTP/1.1\r\nContent-Length: 4\r\nTransfer-Encoding: chunked\r\n\r\nabcd", 400);
}

// ======================= limits =======================

TEST(HttpParser, EnforcesTheHeaderSizeLimit) {
    ParseLimits limits;
    limits.max_header_bytes = 200;
    expect_error(get("/", "X-Big: " + std::string(300, 'a') + "\r\n"), 431, limits);
    // Even before the headers end: do not wait for an endless header.
    expect_error("GET / HTTP/1.1\r\nX-Big: " + std::string(300, 'a'), 431, limits);
    ParsedRequest r;
    EXPECT_EQ(parse(get("/", "X-Small: a\r\n"), r, limits), ParseStatus::Complete);
}

TEST(HttpParser, EnforcesTheHeaderCountLimit) {
    ParseLimits limits;
    limits.max_headers = 5;
    std::string many;
    for (int i = 0; i < 6; ++i) many += "X-H" + std::to_string(i) + ": v\r\n";
    expect_error(get("/", many), 431, limits);
}

TEST(HttpParser, EnforcesTheTargetLengthLimit) {
    ParseLimits limits;
    limits.max_target_bytes = 50;
    expect_error(get("/" + std::string(100, 'a')), 414, limits);
}

TEST(HttpParser, RefusesAnOversizedBodyAsSoonAsTheHeaderSaysSo) {
    ParseLimits limits;
    limits.max_body_bytes = 100;
    // Only the headers have arrived: no need to wait for (or buffer) the body.
    expect_error("POST /x HTTP/1.1\r\nContent-Length: 101\r\n\r\n", 413, limits);
    ParsedRequest r;
    EXPECT_EQ(parse("POST /x HTTP/1.1\r\nContent-Length: 100\r\n\r\n", r, limits), ParseStatus::Incomplete);
}

// ======================= robustness =======================

TEST(HttpParser, RandomGarbageNeverCrashesAndAlwaysGivesASaneAnswer) {
    std::mt19937 rng(2026);
    const std::string pieces[] = {"GET ", "POST ", " /", "x", "?", "HTTP/1.1", "\r\n", "\r\n\r\n", ": ", "Content-Length: ",
                                  "5", "-", "Transfer-Encoding: chunked", "\t", " ", "\xff", std::string("\0", 1), "Expect: 100-continue"};
    for (int round = 0; round < 30000; ++round) {
        std::string text;
        const int parts = 1 + static_cast<int>(rng() % 12);
        for (int i = 0; i < parts; ++i) {
            if (rng() % 5 == 0) {
                text.push_back(static_cast<char>(rng() % 256));
            } else {
                text += pieces[rng() % (sizeof(pieces) / sizeof(pieces[0]))];
            }
        }
        ParsedRequest r;
        const ParseStatus status = parse(text, r);
        if (status == ParseStatus::Complete) {
            EXPECT_GT(r.consumed, 0u);
            EXPECT_LE(r.consumed, text.size());
        } else if (status == ParseStatus::Error) {
            EXPECT_GE(r.error_status, 400);
            EXPECT_LT(r.error_status, 600);
        }
    }
}

// ======================= the response writer =======================

TEST(SerializeResponse, WritesStatusLineHeadersAndBody) {
    HttpResponse response;
    response.status = 200;
    response.body = "hello";
    response.headers["content-type"] = "application/json";
    const std::string text = serialize_response(response, true);
    EXPECT_EQ(text.rfind("HTTP/1.1 200 OK\r\n", 0), 0u);
    EXPECT_NE(text.find("content-type: application/json\r\n"), std::string::npos);
    EXPECT_NE(text.find("content-length: 5\r\n"), std::string::npos);
    EXPECT_NE(text.find("connection: keep-alive\r\n"), std::string::npos);
    EXPECT_EQ(text.substr(text.size() - 9), "\r\n\r\nhello");
}

TEST(SerializeResponse, ConnectionCloseIsAnnounced) {
    HttpResponse response;
    const std::string text = serialize_response(response, false);
    EXPECT_NE(text.find("connection: close\r\n"), std::string::npos);
    EXPECT_EQ(text.find("keep-alive"), std::string::npos);
}

TEST(SerializeResponse, KeepsExtraHeadersLikeRetryAfter) {
    HttpResponse response = error_response(429, "rate_limited", "slow down");
    response.headers["retry-after"] = "3";
    const std::string text = serialize_response(response, true);
    EXPECT_EQ(text.rfind("HTTP/1.1 429 Too Many Requests\r\n", 0), 0u);
    EXPECT_NE(text.find("retry-after: 3\r\n"), std::string::npos);
    EXPECT_NE(text.find("content-type: application/json"), std::string::npos);
}

TEST(SerializeResponse, OurOwnLengthAndConnectionHeadersWin) {
    HttpResponse response;
    response.body = "abc";
    response.headers["content-length"] = "999";
    response.headers["connection"] = "upgrade";
    response.headers["transfer-encoding"] = "chunked";
    const std::string text = serialize_response(response, true);
    EXPECT_NE(text.find("content-length: 3\r\n"), std::string::npos);
    EXPECT_EQ(text.find("999"), std::string::npos);
    EXPECT_EQ(text.find("upgrade"), std::string::npos);
    EXPECT_EQ(text.find("chunked"), std::string::npos);
}

TEST(SerializeResponse, LineBreaksInHeaderValuesCannotInjectHeaders) {
    HttpResponse response;
    response.headers["x-thing"] = "a\r\nset-cookie: stolen=1";
    const std::string text = serialize_response(response, true);
    EXPECT_EQ(text.find("\r\nset-cookie"), std::string::npos);
    EXPECT_NE(text.find("x-thing: aset-cookie: stolen=1\r\n"), std::string::npos);
}

TEST(SerializeResponse, HeadKeepsTheLengthButDropsTheBody) {
    HttpResponse response;
    response.body = "hello";
    const std::string text = serialize_response(response, true, /*head_only=*/true);
    EXPECT_NE(text.find("content-length: 5\r\n"), std::string::npos);
    EXPECT_EQ(text.substr(text.size() - 4), "\r\n\r\n");
    EXPECT_EQ(text.find("hello"), std::string::npos);
}

TEST(SerializeResponse, AnEmptyBodyHasLengthZero) {
    HttpResponse response;
    response.status = 204;
    const std::string text = serialize_response(response, true);
    EXPECT_EQ(text.rfind("HTTP/1.1 204 No Content\r\n", 0), 0u);
    EXPECT_NE(text.find("content-length: 0\r\n"), std::string::npos);
}

TEST(SerializeResponse, ReasonPhrasesCoverTheStatusesWeSend) {
    for (int status : {200, 400, 401, 404, 405, 408, 413, 429, 431, 500, 501, 502, 504, 505}) {
        EXPECT_STRNE(reason_phrase(status), "Unknown") << status;
    }
    EXPECT_STREQ(reason_phrase(799), "Unknown");
}

TEST(SerializeResponse, OutputCanBeReadBackByTheRequestStyleRules) {
    // A response is not a request, but the framing is the same: headers, blank line, body.
    HttpResponse response;
    response.body = std::string(10000, 'x');
    const std::string text = serialize_response(response, true);
    const std::size_t split = text.find("\r\n\r\n");
    ASSERT_NE(split, std::string::npos);
    EXPECT_EQ(text.size() - (split + 4), 10000u);
}

// ---- streaming responses -----------------------------------------------------

TEST(StreamHead, ChunkedHeadHasNoContentLength) {
    HttpResponse r;
    r.headers["content-type"] = "text/event-stream";
    r.headers["content-length"] = "99";       // must be dropped
    r.headers["Transfer-Encoding"] = "gzip";  // must be replaced
    const std::string head = serialize_stream_head(r, true, true);
    EXPECT_EQ(head.rfind("HTTP/1.1 200 OK\r\n", 0), 0u);
    EXPECT_NE(head.find("content-type: text/event-stream\r\n"), std::string::npos);
    EXPECT_NE(head.find("transfer-encoding: chunked\r\n"), std::string::npos);
    EXPECT_NE(head.find("connection: keep-alive\r\n"), std::string::npos);
    EXPECT_EQ(head.find("content-length"), std::string::npos);
    EXPECT_EQ(head.find("gzip"), std::string::npos);
    EXPECT_EQ(head.substr(head.size() - 4), "\r\n\r\n");
}

TEST(StreamHead, Http10HeadIsNotChunkedAndCloses) {
    HttpResponse r;
    r.headers["content-type"] = "text/event-stream";
    const std::string head = serialize_stream_head(r, /*keep_alive=*/true, /*chunked=*/false);
    EXPECT_EQ(head.find("transfer-encoding"), std::string::npos);
    EXPECT_NE(head.find("connection: close\r\n"), std::string::npos);  // the end of the body is the close
}

TEST(StreamHead, KeepAliveFalseSaysClose) {
    HttpResponse r;
    EXPECT_NE(serialize_stream_head(r, false, true).find("connection: close\r\n"), std::string::npos);
}

TEST(StreamHead, HeaderValuesCannotInjectHeaders) {
    HttpResponse r;
    r.headers["x-note"] = "a\r\nset-cookie: evil=1";
    const std::string head = serialize_stream_head(r, true, true);
    EXPECT_EQ(head.find("\r\nset-cookie"), std::string::npos);
}

TEST(StreamHead, ErrorStatusesGetTheirReasonPhrase) {
    HttpResponse r;
    r.status = 502;
    EXPECT_EQ(serialize_stream_head(r, true, true).rfind("HTTP/1.1 502 Bad Gateway\r\n", 0), 0u);
}

TEST(EncodeChunk, FramesDataWithItsHexLength) {
    EXPECT_EQ(encode_chunk("hello"), "5\r\nhello\r\n");
    EXPECT_EQ(encode_chunk(std::string(255, 'x')), "ff\r\n" + std::string(255, 'x') + "\r\n");
    EXPECT_EQ(encode_chunk(std::string(4096, 'y')).substr(0, 6), "1000\r\n");
}

TEST(EncodeChunk, EmptyDataGivesNothingBecauseAZeroChunkWouldEndTheBody) {
    EXPECT_EQ(encode_chunk(""), "");
}

TEST(EncodeChunk, DataContainingCrLfIsFramedByLengthNotByContent) {
    const std::string data = "a\r\n0\r\n\r\nb";
    EXPECT_EQ(encode_chunk(data), "9\r\n" + data + "\r\n");
}

TEST(EncodeChunk, FinalChunkIsZeroAndABlankLine) {
    EXPECT_EQ(std::string(kFinalChunk), "0\r\n\r\n");
}

TEST(ParseRequest, RemembersWhetherTheClientSpokeHttp10) {
    ParsedRequest p;
    ASSERT_EQ(parse_http_request("GET / HTTP/1.0\r\n\r\n", ParseLimits{}, p), ParseStatus::Complete);
    EXPECT_FALSE(p.http11);
    ParsedRequest q;
    ASSERT_EQ(parse_http_request("GET / HTTP/1.1\r\nHost: x\r\n\r\n", ParseLimits{}, q), ParseStatus::Complete);
    EXPECT_TRUE(q.http11);
}
