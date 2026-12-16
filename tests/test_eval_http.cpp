#include <gtest/gtest.h>

#include <httplib.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

#include "llmgate/app/app.h"
#include "llmgate/eval/cli.h"
#include "llmgate/eval/http_sender.h"
#include "llmgate/server/httplib_adapter.h"
#include "llmgate/util/sha256.h"

using namespace llmgate;
using namespace llmgate::eval;
using std::chrono::milliseconds;

namespace {

const char* kKey = "lg_live_evalkey";

Config gateway_config(double burst = 1000, double per_second = 1000, long long daily_budget = 100000) {
    Config c;
    KeyConfig k;
    k.team = "eval-team";
    k.key_sha256 = sha256_hex(kKey);
    k.rate_limit.burst = burst;
    k.rate_limit.per_second = per_second;
    k.daily_token_budget = daily_budget;
    c.keys.push_back(k);
    ProviderConfig p;
    p.name = "mock";
    p.type = "mock";  // always answers "This is a mock reply."
    c.providers.push_back(p);
    return c;
}

// A real gateway on a free port, stopped at the end of the test.
class TestGateway {
public:
    explicit TestGateway(const Config& config) : app_(config) {
        install_router(server_, app_.router(), config.max_body_bytes);
        port_ = server_.bind_to_any_port("127.0.0.1");
        EXPECT_GT(port_, 0);
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
    }
    ~TestGateway() {
        server_.stop();
        if (thread_.joinable()) thread_.join();
    }
    TestGateway(const TestGateway&) = delete;
    TestGateway& operator=(const TestGateway&) = delete;

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }

private:
    App app_;
    httplib::Server server_;
    std::thread thread_;
    int port_ = 0;
};

TestCase make_case(const std::string& id, const std::string& prompt, const std::string& system = "") {
    TestCase tc;
    tc.id = id;
    tc.prompt = prompt;
    tc.system = system;
    tc.max_tokens = 32;
    Check c;
    c.type = CheckType::Contains;
    c.text = "mock reply";
    tc.checks.push_back(c);
    return tc;
}

HttpSenderOptions sender_options(const TestGateway& gw, const std::string& key = kKey) {
    HttpSenderOptions o;
    o.url = gw.url();
    o.api_key = key;
    o.timeout_seconds = 5;
    return o;
}

bool mentions(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

}  // namespace

// ---- URL parsing ----------------------------------------------------------------

TEST(EvalHttp, ParsesGatewayUrls) {
    GatewayAddress a = parse_gateway_url("http://localhost:8080");
    EXPECT_EQ(a.host, "localhost");
    EXPECT_EQ(a.port, 8080);
    EXPECT_EQ(parse_gateway_url("http://10.0.0.5:9000/").port, 9000);
    GatewayAddress d = parse_gateway_url("http://example.com");
    EXPECT_EQ(d.host, "example.com");
    EXPECT_EQ(d.port, 80);
}

TEST(EvalHttp, RejectsBadGatewayUrls) {
    for (const char* bad : {"https://h:1", "localhost:8080", "ftp://h", "http://", "http://h:0", "http://h:99999",
                            "http://h:abc", "http://:8080", "http://h:1/v1/chat", "http://bad url", "http://h@x:1"}) {
        EXPECT_THROW(parse_gateway_url(bad), std::invalid_argument) << bad;
    }
}

// ---- against a real gateway ---------------------------------------------------------

TEST(EvalHttp, GetsAnAnswerWithProviderTokensAndLatency) {
    TestGateway gw(gateway_config());
    Sender send = make_http_sender(sender_options(gw));
    SendResult r = send("any-model", make_case("c", "hello", "Be brief."));
    ASSERT_TRUE(r.answered);
    EXPECT_EQ(r.http_status, 200);
    EXPECT_EQ(r.content, "This is a mock reply.");
    EXPECT_EQ(r.provider, "mock");
    EXPECT_FALSE(r.cached);
    EXPECT_GT(r.tokens, 0);
    EXPECT_GT(r.latency_ms, 0);
}

TEST(EvalHttp, SecondIdenticalRequestIsReportedAsCached) {
    TestGateway gw(gateway_config());
    Sender send = make_http_sender(sender_options(gw));
    EXPECT_FALSE(send("m", make_case("c", "same question")).cached);
    EXPECT_TRUE(send("m", make_case("c", "same question")).cached);
}

TEST(EvalHttp, WrongKeyIsNotAnswered) {
    TestGateway gw(gateway_config());
    Sender send = make_http_sender(sender_options(gw, "lg_live_wrong"));
    SendResult r = send("m", make_case("c", "hello"));
    EXPECT_FALSE(r.answered);
    EXPECT_EQ(r.http_status, 401);
    EXPECT_EQ(r.error_code, "unauthorized");
}

TEST(EvalHttp, UnreachableGatewayGivesStatusZero) {
    HttpSenderOptions o;
    o.url = "http://127.0.0.1:1";  // nothing listens here
    o.api_key = kKey;
    o.timeout_seconds = 2;
    SendResult r = make_http_sender(o)("m", make_case("c", "hello"));
    EXPECT_FALSE(r.answered);
    EXPECT_EQ(r.http_status, 0);
    EXPECT_FALSE(r.error_code.empty());
}

TEST(EvalHttp, InvalidUrlIsRejectedWhenTheSenderIsBuilt) {
    HttpSenderOptions o;
    o.url = "https://h:1";
    EXPECT_THROW(make_http_sender(o), std::invalid_argument);
}

TEST(EvalHttp, RateLimitedRequestsAreRetriedAfterTheWait) {
    // One token, refilled every 0.5 s. The second request is refused with retry-after 1.
    TestGateway gw(gateway_config(/*burst=*/1, /*per_second=*/2));
    HttpSenderOptions o = sender_options(gw);
    std::vector<long long> waits;
    o.sleeper = [&](milliseconds wait) {
        waits.push_back(wait.count());
        std::this_thread::sleep_for(wait);  // really wait: the bucket refills meanwhile
    };
    Sender send = make_http_sender(o);
    ASSERT_TRUE(send("m", make_case("a", "first")).answered);
    SendResult second = send("m", make_case("b", "second"));
    EXPECT_TRUE(second.answered);
    ASSERT_EQ(waits.size(), 1u);
    EXPECT_EQ(waits[0], 1000);
}

TEST(EvalHttp, GivesUpAfterTheConfiguredNumberOfRetries) {
    TestGateway gw(gateway_config(/*burst=*/1, /*per_second=*/0.001));
    HttpSenderOptions o = sender_options(gw);
    o.max_rate_limit_retries = 2;
    int sleeps = 0;
    o.sleeper = [&](milliseconds) { ++sleeps; };  // do not really wait: the bucket stays empty
    Sender send = make_http_sender(o);
    ASSERT_TRUE(send("m", make_case("a", "first")).answered);
    SendResult r = send("m", make_case("b", "second"));
    EXPECT_FALSE(r.answered);
    EXPECT_EQ(r.http_status, 429);
    EXPECT_EQ(r.error_code, "rate_limited");
    EXPECT_EQ(sleeps, 2);
}

TEST(EvalHttp, BudgetExceededIsNotRetried) {
    // A budget of 1 token: the first request uses it up, the second is refused until midnight UTC.
    TestGateway gw(gateway_config(1000, 1000, /*daily_budget=*/1));
    HttpSenderOptions o = sender_options(gw);
    int sleeps = 0;
    o.sleeper = [&](milliseconds) { ++sleeps; };
    Sender send = make_http_sender(o);
    ASSERT_TRUE(send("m", make_case("a", "first")).answered);
    SendResult r = send("m", make_case("b", "second"));
    EXPECT_FALSE(r.answered);
    EXPECT_EQ(r.http_status, 429);
    EXPECT_EQ(r.error_code, "budget_exceeded");
    EXPECT_EQ(sleeps, 0);
}

// ---- the whole tool against a real gateway ------------------------------------------

TEST(EvalHttp, EndToEndRunThroughTheCommandLineCode) {
    TestGateway gw(gateway_config());

    const std::string path = (std::filesystem::temp_directory_path() /
                              ("llmgate_eval_e2e_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
                                 .string();
    std::ofstream(path) << R"({"name":"e2e","cases":[
      {"id":"passes","prompt":"say anything","checks":[{"type":"contains","value":"mock reply"}]},
      {"id":"fails","prompt":"say Paris","checks":[{"type":"contains","value":"Paris"}]}]})";

    CliOptions o = parse_cli({"--dataset", path, "--gateway", gw.url(), "--model", "model-a", "--target",
                              "second=model-b", "--timeout", "5"});
    std::ostringstream out, err;
    const int code = run_eval(o, http_sender_factory(kKey), out, err);
    std::remove(path.c_str());

    EXPECT_EQ(code, 0);
    EXPECT_TRUE(mentions(out.str(), "# Evaluation report: e2e"));
    EXPECT_TRUE(mentions(out.str(), "| model-a | model-a | 1/2 | 50.0% | 0 | 0 |"));
    EXPECT_TRUE(mentions(out.str(), "| second | model-b | 1/2 | 50.0% | 0 | 0 |"));
    EXPECT_TRUE(mentions(out.str(), "`fails`: expected contains \"Paris\""));
    EXPECT_TRUE(mentions(out.str(), "All targets agree on every case."));
    EXPECT_TRUE(mentions(err.str(), "[2/2] second  fails  FAIL"));
    EXPECT_FALSE(mentions(out.str() + err.str(), kKey));  // the key never appears in any output
}
