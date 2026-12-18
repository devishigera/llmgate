cmake_minimum_required(VERSION 3.20)
project(llmgate VERSION 0.1.0 LANGUAGES CXX)

if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

include(FetchContent)
FetchContent_Declare(httplib GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git GIT_TAG v0.18.3)
FetchContent_Declare(json URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz)
FetchContent_Declare(googletest URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.tar.gz)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(httplib json googletest)

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

add_library(llmgate_core
  src/health.cpp
  src/limiter/token_bucket.cpp
  src/config/config.cpp
  src/util/sha256.cpp
  src/auth/key_store.cpp
  src/provider/mock.cpp
  src/resilience/circuit_breaker.cpp
  src/server/http_types.cpp
  src/server/router.cpp
  src/handlers/chat_handler.cpp
  src/app/app.cpp
  src/provider/ollama.cpp
  src/budget/budget_tracker.cpp
  src/handlers/usage_handler.cpp
  src/provider/router.cpp
  src/metrics/metrics.cpp
  src/metrics/gateway_metrics.cpp
  src/util/logger.cpp
  src/util/shutdown.cpp
  src/budget/wal.cpp
  src/server/http_parser.cpp
  src/server/epoll_server.cpp
  src/safety/redactor.cpp
  src/eval/dataset.cpp
  src/eval/scoring.cpp
  src/eval/report.cpp
  src/eval/runner.cpp
  src/eval/http_sender.cpp
  src/eval/cli.cpp
  src/semantic/vector.cpp
  src/semantic/vector_index.cpp
  src/semantic/embedder.cpp
  src/semantic/ollama_embedder.cpp
  src/semantic/hnsw_index.cpp
  src/cache/semantic_cache.cpp
)
target_include_directories(llmgate_core PUBLIC include)
target_compile_options(llmgate_core PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(llmgate_core PUBLIC nlohmann_json::nlohmann_json OpenSSL::Crypto)
target_link_libraries(llmgate_core PRIVATE httplib::httplib Threads::Threads)

add_executable(llmgate src/main.cpp)
target_compile_options(llmgate PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(llmgate PRIVATE llmgate_core httplib::httplib Threads::Threads)

add_executable(llmgate_eval src/eval_main.cpp)
target_compile_options(llmgate_eval PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(llmgate_eval PRIVATE llmgate_core Threads::Threads)

add_executable(llmgate_index_bench src/index_bench_main.cpp)
target_compile_options(llmgate_index_bench PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(llmgate_index_bench PRIVATE llmgate_core Threads::Threads)

enable_testing()
add_executable(llmgate_tests
  tests/test_health.cpp
  tests/test_token_bucket.cpp
  tests/test_lru_cache.cpp
  tests/test_config.cpp
  tests/test_auth.cpp
  tests/test_mock_provider.cpp
  tests/test_circuit_breaker.cpp
  tests/test_router.cpp
  tests/test_chat_handler.cpp
  tests/test_app.cpp
  tests/test_integration.cpp
  tests/test_ollama_provider.cpp
  tests/test_budget.cpp
  tests/test_retry.cpp
  tests/test_provider_router.cpp
  tests/test_metrics.cpp
  tests/test_logging.cpp
  tests/test_shutdown.cpp
  tests/test_wal.cpp
  tests/test_http_parser.cpp
  tests/test_epoll_server.cpp
  tests/test_streaming.cpp
  tests/test_redactor.cpp
  tests/test_chat_safety.cpp
  tests/test_config_safety.cpp
  tests/test_eval_dataset.cpp
  tests/test_eval_scoring.cpp
  tests/test_eval_report.cpp
  tests/test_eval_runner.cpp
  tests/test_eval_cli.cpp
  tests/test_eval_http.cpp
  tests/test_semantic_vector.cpp
  tests/test_vector_index.cpp
  tests/test_embedder.cpp
  tests/test_ollama_embedder.cpp
  tests/test_semantic_cache.cpp
  tests/test_hnsw_index.cpp
  tests/test_chat_semantic.cpp
  tests/test_config_semantic.cpp
)
target_compile_definitions(llmgate_tests PRIVATE LLMGATE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(llmgate_tests PRIVATE llmgate_core httplib::httplib GTest::gtest_main Threads::Threads)

include(GoogleTest)
gtest_discover_tests(llmgate_tests)