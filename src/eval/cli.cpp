#include "llmgate/eval/cli.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <ostream>
#include <set>
#include <sstream>

#include "llmgate/eval/http_sender.h"
#include "llmgate/eval/report.h"

namespace llmgate::eval {

namespace {

[[noreturn]] void bad(const std::string& message) { throw CliError(message); }

// "NAME=MODEL" or "NAME=MODEL@http://host:port"
TargetSpec parse_target(const std::string& text) {
    const auto eq = text.find('=');
    if (eq == std::string::npos || eq == 0) bad("--target must look like NAME=MODEL or NAME=MODEL@http://host:port (got \"" + text + "\")");
    TargetSpec t;
    t.name = text.substr(0, eq);
    std::string rest = text.substr(eq + 1);
    const auto at = rest.find("@http");
    if (at != std::string::npos) {
        t.url = rest.substr(at + 1);
        rest = rest.substr(0, at);
    }
    t.model = rest;
    if (t.model.empty()) bad("--target \"" + text + "\" has no model after the \"=\"");
    return t;
}

int parse_whole(const std::string& text, const std::string& option, int lo, int hi) {
    char* end = nullptr;
    errno = 0;
    const long v = std::strtol(text.c_str(), &end, 10);
    if (text.empty() || end == nullptr || *end != '\0' || errno != 0 || v < lo || v > hi) {
        bad(option + " must be a whole number from " + std::to_string(lo) + " to " + std::to_string(hi));
    }
    return static_cast<int>(v);
}

double parse_fraction(const std::string& text, const std::string& option) {
    char* end = nullptr;
    errno = 0;
    const double v = std::strtod(text.c_str(), &end);
    if (text.empty() || end == nullptr || *end != '\0' || errno != 0 || !(v >= 0 && v <= 1)) {
        bad(option + " must be a number from 0 to 1 (for example 0.8 for 80%)");
    }
    return v;
}

void check_url(const std::string& url, const std::string& what) {
    try {
        parse_gateway_url(url);
    } catch (const std::invalid_argument& e) {
        bad(what + ": " + e.what());
    }
}

bool write_file(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << text;
    return static_cast<bool>(out);
}

std::string progress_line(std::size_t done, std::size_t total, const std::string& target, const Attempt& a) {
    std::ostringstream s;
    s << "[" << done << "/" << total << "] " << target << "  " << a.case_id << "  ";
    if (a.passed()) s << "PASS";
    else if (a.answered) s << "FAIL";
    else s << "ERR " << a.http_status << " " << a.error_code;
    if (a.answered) s << "  " << static_cast<long long>(a.latency_ms) << " ms" << (a.cached ? " (cached)" : "");
    return s.str();
}

}  // namespace

CliOptions parse_cli(const std::vector<std::string>& args) {
    CliOptions o;
    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string arg = args[i];
        if (arg == "--help" || arg == "-h") {
            o.help = true;
            return o;
        }
        if (arg.rfind("--", 0) != 0) bad("unknown argument: " + arg);

        // --option value   or   --option=value
        std::string option = arg;
        std::string value;
        bool has_value = false;
        const auto eq = arg.find('=');
        if (eq != std::string::npos) {
            option = arg.substr(0, eq);
            value = arg.substr(eq + 1);
            has_value = true;
        }
        auto next = [&]() -> std::string {
            if (has_value) return value;
            if (i + 1 >= args.size()) bad(option + " needs a value");
            return args[++i];
        };

        if (option == "--dataset") o.dataset_path = next();
        else if (option == "--gateway") o.default_gateway = next();
        else if (option == "--key-env") o.key_env = next();
        else if (option == "--model") o.targets.push_back(TargetSpec{next(), "", ""});
        else if (option == "--target") o.targets.push_back(parse_target(next()));
        else if (option == "--tag") o.tags.push_back(next());
        else if (option == "--report") o.report_path = next();
        else if (option == "--json") o.json_path = next();
        else if (option == "--min-pass-rate") o.min_pass_rate = parse_fraction(next(), option);
        else if (option == "--timeout") o.timeout_seconds = parse_whole(next(), option, 1, 3600);
        else bad("unknown argument: " + option);

        // --model M is a target whose label and model are both M.
        if (option == "--model") {
            if (o.targets.back().name.empty()) bad("--model needs a model name");
            o.targets.back().model = o.targets.back().name;
        }
    }

    if (o.dataset_path.empty()) bad("--dataset is required");
    if (o.targets.empty()) bad("give at least one --model or --target");
    if (o.key_env.empty()) bad("--key-env must name an environment variable");
    if (!o.default_gateway.empty()) check_url(o.default_gateway, "--gateway");

    std::set<std::string> names;
    for (const TargetSpec& t : o.targets) {
        if (!names.insert(t.name).second) bad("two targets are called \"" + t.name + "\"; labels must be different");
        if (t.url.empty() && o.default_gateway.empty()) {
            bad("target \"" + t.name + "\" has no gateway: give --gateway, or write NAME=MODEL@http://host:port");
        }
        if (!t.url.empty()) check_url(t.url, "target \"" + t.name + "\"");
    }
    return o;
}

std::string cli_usage(const std::string& program) {
    std::ostringstream s;
    s << "Usage: " << program << " --dataset <file> --gateway <url> --model <name> [--model <name> ...] [options]\n"
      << "\n"
      << "Sends every test case of the dataset to a running LLMGate, scores the answers and\n"
      << "prints a report. With several targets it compares them.\n"
      << "\n"
      << "  --dataset <file>        the dataset (JSON), required\n"
      << "  --gateway <url>         the gateway, for example http://localhost:8080\n"
      << "  --model <name>          a model to test; repeat it to compare several\n"
      << "  --target NAME=MODEL[@URL]  like --model, with your own label and optionally its own gateway\n"
      << "  --tag <tag>             only run cases that have this tag (repeatable)\n"
      << "  --report <file>         also write the Markdown report to a file\n"
      << "  --json <file>           also write the full results (with answers) as JSON\n"
      << "  --min-pass-rate <0-1>   exit with code 3 if any target is below this pass rate\n"
      << "  --timeout <seconds>     per request, default 60\n"
      << "  --key-env <NAME>        environment variable holding the API key, default LLMGATE_API_KEY\n"
      << "  --help                  show this message\n"
      << "\n"
      << "The API key is read from the environment, never from the command line.\n"
      << "Exit codes: 0 done, 1 a problem, 2 wrong command line, 3 pass rate below the minimum.\n";
    return s.str();
}

SenderFactory http_sender_factory(const std::string& api_key) {
    return [api_key](const TargetSpec& target, const CliOptions& options) {
        HttpSenderOptions h;
        h.url = target.url.empty() ? options.default_gateway : target.url;
        h.api_key = api_key;
        h.timeout_seconds = options.timeout_seconds;
        return make_http_sender(h);
    };
}

int run_eval(const CliOptions& options, const SenderFactory& make_sender, std::ostream& out,
             std::ostream& err) {
    Dataset dataset;
    try {
        dataset = load_dataset_from_file(options.dataset_path);
    } catch (const DatasetError& e) {
        err << "error: " << e.what() << "\n";
        return 1;
    }
    dataset = filter_by_tags(dataset, options.tags);
    if (dataset.cases.empty()) {
        err << "error: no test case has any of the requested tags\n";
        return 1;
    }

    std::vector<TargetResult> results;
    for (const TargetSpec& target : options.targets) {
        Sender sender;
        try {
            sender = make_sender(target, options);
        } catch (const std::exception& e) {
            err << "error: target \"" << target.name << "\": " << e.what() << "\n";
            return 1;
        }
        const std::string label = target.name;
        results.push_back(run_target(dataset, target.name, target.model, sender,
                                     [&err, label](std::size_t done, std::size_t total, const Attempt& a) {
                                         err << progress_line(done, total, label, a) << "\n";
                                     }));
    }

    const std::string markdown = render_markdown(dataset, results);
    out << markdown;

    int code = 0;
    if (!options.report_path.empty() && !write_file(options.report_path, markdown)) {
        err << "error: cannot write the report to \"" << options.report_path << "\"\n";
        code = 1;
    }
    if (!options.json_path.empty() && !write_file(options.json_path, render_json(dataset, results))) {
        err << "error: cannot write the JSON results to \"" << options.json_path << "\"\n";
        code = 1;
    }
    if (code != 0) return code;

    if (options.min_pass_rate >= 0) {
        for (const TargetResult& r : results) {
            const TargetSummary s = summarize(r);
            if (s.pass_rate < options.min_pass_rate) {
                char buf[160];
                std::snprintf(buf, sizeof buf, "pass rate of \"%s\" is %.1f%%, below the required %.1f%%\n",
                              r.name.c_str(), s.pass_rate * 100.0, options.min_pass_rate * 100.0);
                err << buf;
                code = 3;
            }
        }
    }
    return code;
}

}  // namespace llmgate::eval
