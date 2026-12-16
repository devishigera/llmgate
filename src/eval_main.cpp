#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "llmgate/eval/cli.h"

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);

    llmgate::eval::CliOptions options;
    try {
        options = llmgate::eval::parse_cli(args);
    } catch (const llmgate::eval::CliError& e) {
        std::cerr << "error: " << e.what() << "\n\n" << llmgate::eval::cli_usage(argv[0]);
        return 2;
    }
    if (options.help) {
        std::cout << llmgate::eval::cli_usage(argv[0]);
        return 0;
    }

    const char* key = std::getenv(options.key_env.c_str());
    if (key == nullptr || *key == '\0') {
        std::cerr << "error: the environment variable " << options.key_env
                  << " is not set; it must hold an API key for the gateway\n";
        return 2;
    }
    return llmgate::eval::run_eval(options, llmgate::eval::http_sender_factory(key), std::cout, std::cerr);
}
