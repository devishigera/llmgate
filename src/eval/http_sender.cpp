#include "llmgate/eval/http_sender.h"

#include <httplib.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <thread>

#include "llmgate/config/config.h"

namespace llmgate::eval {

namespace {

using json = nlohmann::json;

constexpr int kMaxWaitSeconds = 30;  // never wait longer than this for one retry

std::string request_body(const std::string& model, const TestCase& tc) {
    json messages = json::array();
    if (!tc.system.empty()) messages.push_back({{"role", "system"}, {"content", tc.system}});
    messages.push_back({{"role", "user"}, {"content", tc.prompt}});
    return json{{"model", model}, {"messages", messages}, {"max_tokens", tc.max_tokens}}.dump();
}

// Fills `out` from a 200 answer. Returns false if the body is not what LLMGate sends.
bool read_answer(const std::string& body, SendResult& out) {
    const json j = json::parse(body, nullptr, /*allow_exceptions=*/false);
    if (!j.is_object()) return false;
    auto content = j.find("content");
    if (content == j.end() || !content->is_string()) return false;
    out.content = content->get<std::string>();
    if (auto p = j.find("provider"); p != j.end() && p->is_string()) out.provider = p->get<std::string>();
    if (auto c = j.find("cached"); c != j.end() && c->is_boolean()) out.cached = c->get<bool>();
    if (auto u = j.find("usage"); u != j.end() && u->is_object()) {
        auto t = u->find("total_tokens");
        if (t != u->end() && t->is_number_integer()) out.tokens = t->get<long long>();
    }
    return true;
}

std::string error_code_of(const std::string& body) {
    const json j = json::parse(body, nullptr, /*allow_exceptions=*/false);
    if (!j.is_object()) return "";
    auto e = j.find("error");
    if (e == j.end() || !e->is_object()) return "";
    auto code = e->find("code");
    return code != e->end() && code->is_string() ? code->get<std::string>() : "";
}

int retry_after_seconds(const httplib::Response& res) {
    const std::string v = res.get_header_value("retry-after");
    int seconds = 1;
    if (!v.empty() && std::all_of(v.begin(), v.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }) &&
        v.size() < 6) {
        seconds = std::stoi(v);
    }
    return std::min(kMaxWaitSeconds, std::max(1, seconds));
}

}  // namespace

GatewayAddress parse_gateway_url(const std::string& url) {
    const std::string scheme = "http://";
    if (url.rfind(scheme, 0) != 0) {
        throw std::invalid_argument("gateway URL must start with http:// (got \"" + url +
                                    "\"); https is not supported");
    }
    std::string rest = url.substr(scheme.size());
    if (!rest.empty() && rest.back() == '/') rest.pop_back();
    if (rest.empty() || rest.find('/') != std::string::npos) {
        throw std::invalid_argument("gateway URL must look like http://host:port (got \"" + url + "\")");
    }
    GatewayAddress address;
    const auto colon = rest.rfind(':');
    address.host = colon == std::string::npos ? rest : rest.substr(0, colon);
    const bool host_ok =
        !address.host.empty() && std::all_of(address.host.begin(), address.host.end(), [](unsigned char c) {
            return std::isalnum(c) != 0 || c == '.' || c == '-' || c == '_';
        });
    if (!host_ok) {
        throw std::invalid_argument("gateway URL has an invalid host name (got \"" + url + "\")");
    }
    if (colon != std::string::npos && !parse_port(rest.substr(colon + 1), address.port)) {
        throw std::invalid_argument("gateway URL must look like http://host:port with a port from 1 to 65535 "
                                    "(got \"" + url + "\")");
    }
    return address;
}

Sender make_http_sender(const HttpSenderOptions& options) {
    const GatewayAddress address = parse_gateway_url(options.url);
    const HttpSenderOptions opts = options;

    return [address, opts](const std::string& model, const TestCase& tc) {
        const std::string body = request_body(model, tc);
        httplib::Headers headers;
        headers.emplace("Authorization", "Bearer " + opts.api_key);

        SendResult result;
        for (int attempt = 0;; ++attempt) {
            httplib::Client client(address.host, address.port);
            client.set_connection_timeout(std::min(10, opts.timeout_seconds));
            client.set_read_timeout(opts.timeout_seconds);
            client.set_write_timeout(opts.timeout_seconds);

            const auto started = std::chrono::steady_clock::now();
            const httplib::Result res = client.Post("/v1/chat", headers, body, "application/json");
            result = SendResult{};
            result.latency_ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();

            if (!res) {  // could not connect, or timed out
                result.error_code = httplib::to_string(res.error());
                return result;
            }
            result.http_status = res->status;
            if (res->status == 200) {
                if (read_answer(res->body, result)) {
                    result.answered = true;
                } else {
                    result.error_code = "bad_response";
                }
                return result;
            }
            result.error_code = error_code_of(res->body);
            if (res->status == 429 && result.error_code == "rate_limited" &&
                attempt < opts.max_rate_limit_retries) {
                const std::chrono::milliseconds wait(1000LL * retry_after_seconds(*res));
                if (opts.sleeper) opts.sleeper(wait);
                else std::this_thread::sleep_for(wait);
                continue;
            }
            return result;
        }
    };
}

}  // namespace llmgate::eval
