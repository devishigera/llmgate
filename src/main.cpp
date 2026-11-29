#include <httplib.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>

#include "llmgate/app/app.h"
#include "llmgate/config/config.h"
#include "llmgate/server/epoll_server.h"
#include "llmgate/server/http_server.h"
#include "llmgate/server/httplib_adapter.h"
#include "llmgate/util/logger.h"
#include "llmgate/util/shutdown.h"

namespace {

void print_usage(const char* program) {
    std::cerr << "Usage: " << program << " [--config <path>]\n"
              << "  --config <path>   load settings from a JSON file\n"
              << "  --help            show this message\n"
              << "Environment: LLMGATE_PORT overrides the listen port.\n"
              << "             LLMGATE_LOG_LEVEL is debug, info (default), warn, error or off.\n"
              << "             LLMGATE_SHUTDOWN_SECONDS (default 10) is how long to wait for\n"
              << "             running requests after SIGTERM or SIGINT before forcing exit.\n"
              << "Request logs are JSON lines on stdout; startup messages go to stderr.\n";
}

}  // namespace

int main(int argc, char** argv) {
    // 1. Command-line arguments
    std::string config_path;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        }
        if (arg == "--config") {
            if (i + 1 >= argc) {
                std::cerr << "error: --config needs a path\n";
                return 2;
            }
            config_path = argv[++i];
        } else if (arg.rfind("--config=", 0) == 0) {
            config_path = arg.substr(std::string("--config=").size());
        } else {
            std::cerr << "error: unknown argument: " << arg << "\n";
            print_usage(argv[0]);
            return 2;
        }
    }

    // 2. Load the configuration (defaults if no file was given)
    llmgate::Config config;
    if (!config_path.empty()) {
        try {
            config = llmgate::load_config_from_file(config_path);
        } catch (const llmgate::ConfigError& e) {
            std::cerr << e.what() << "\n";
            return 1;
        }
    } else {
        std::cerr << "note: no --config given, only /health will work\n";
    }

    // 3. LLMGATE_PORT overrides the port from the file
    if (const char* env_port = std::getenv("LLMGATE_PORT")) {
        int port = 0;
        if (!llmgate::parse_port(env_port, port)) {
            std::cerr << "error: LLMGATE_PORT must be a number from 1 to 65535\n";
            return 2;
        }
        config.listen_port = port;
    }

    // 4. Log level (LLMGATE_LOG_LEVEL). Request logs are JSON lines on stdout.
    llmgate::LogLevel log_level = llmgate::LogLevel::Info;
    if (const char* env_level = std::getenv("LLMGATE_LOG_LEVEL")) {
        if (!llmgate::parse_log_level(env_level, log_level)) {
            std::cerr << "error: LLMGATE_LOG_LEVEL must be debug, info, warn, error or off\n";
            return 2;
        }
    }
    llmgate::Logger logger(std::cout, log_level);

    // 4b. How long running requests get to finish after SIGTERM/SIGINT.
    int shutdown_seconds = 10;
    if (const char* env_wait = std::getenv("LLMGATE_SHUTDOWN_SECONDS")) {
        int value = 0;
        if (!llmgate::parse_port(env_wait, value) || value > 3600) {
            std::cerr << "error: LLMGATE_SHUTDOWN_SECONDS must be a number from 1 to 3600\n";
            return 2;
        }
        shutdown_seconds = value;
    }

    // Human-readable startup messages go to stderr, so stdout holds only JSON lines.
    std::cerr << llmgate::describe(config);

    // 5. Build the gateway and connect it to the HTTP server
    std::unique_ptr<llmgate::App> app_holder;
    try {
        app_holder = std::make_unique<llmgate::App>(config, llmgate::real_clock(), llmgate::real_wall_clock(),
                                                    llmgate::real_sleeper(), &logger);
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
    llmgate::App& app = *app_holder;
    for (const auto& note : app.notes()) std::cerr << "startup: " << note << "\n";

    // Pick the HTTP engine (config "server.backend"). Handlers and routes are the
    // same either way: they only see HttpRequest and HttpResponse.
    std::unique_ptr<llmgate::HttpServer> server;
    if (config.server.backend == "epoll") {
#ifdef __linux__
        llmgate::EpollServerOptions options;
        options.worker_threads = static_cast<std::size_t>(config.server.worker_threads);
        options.max_connections = static_cast<std::size_t>(config.server.max_connections);
        options.max_body_bytes = config.max_body_bytes;
        options.idle_timeout = std::chrono::seconds(config.server.idle_timeout_seconds);
        options.request_timeout = std::chrono::seconds(config.server.request_timeout_seconds);
        server = std::make_unique<llmgate::EpollServer>(app.router(), options);
#else
        std::cerr << "error: server.backend \"epoll\" needs Linux (epoll is a Linux feature); "
                     "use \"httplib\" on this system\n";
        return 2;
#endif
    } else {
        server = std::make_unique<llmgate::HttplibServer>(app.router(), config.max_body_bytes);
    }

    // 6. Graceful shutdown. The guard must exist before any server thread starts.
    //    First SIGTERM/SIGINT: stop accepting, let running requests finish (with a
    //    deadline). Second signal: give up waiting and exit at once.
    std::atomic<long long> shutdown_began_ms{0};
    const auto steady_ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    llmgate::ShutdownDeadline deadline(std::chrono::seconds(shutdown_seconds), [&logger, shutdown_seconds] {
        logger.error("shutdown_timeout", {{"waited_seconds", shutdown_seconds}});
        std::cerr << "shutdown: requests did not finish in time, exiting\n";
        std::_Exit(1);
    });
    llmgate::ShutdownGuard guard(
        {SIGTERM, SIGINT},
        [&](int signal_number) {
            logger.info("shutdown_started", {{"signal", llmgate::signal_name(signal_number)},
                                             {"wait_seconds", shutdown_seconds}});
            shutdown_began_ms = steady_ms();
            deadline.start();
            server->stop();
        },
        [&logger](int signal_number) {
            logger.warn("shutdown_forced", {{"signal", llmgate::signal_name(signal_number)}});
            std::_Exit(130);
        });

    if (!server->bind(config.listen_host, config.listen_port)) {
        std::cerr << "Failed to listen on " << config.listen_host << ":"
                  << config.listen_port << std::endl;
        return 1;
    }
    std::cerr << "LLMGate listening on " << config.listen_host << ":" << config.listen_port
              << std::endl;
    logger.info("listening", {{"host", config.listen_host}, {"port", config.listen_port},
                              {"backend", config.server.backend}});

    const bool served = server->run();
    app.shutdown();  // flush the budget log and write a final snapshot
    deadline.cancel();

    if (guard.triggered()) {
        logger.info("shutdown_complete", {{"signal", llmgate::signal_name(guard.signal_received())},
                                          {"drain_ms", steady_ms() - shutdown_began_ms.load()}});
        std::cerr << "LLMGate stopped" << std::endl;
        return 0;
    }
    if (!served) {
        std::cerr << "Server stopped unexpectedly" << std::endl;
        return 1;
    }
    return 0;
}
