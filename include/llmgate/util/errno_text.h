#pragma once
// The text for an errno value, safe to call from several threads at once.
// (std::strerror may share one buffer between threads on some systems.)

#include <cerrno>
#include <cstring>
#include <string>

namespace llmgate {

namespace detail {
// glibc (Linux) has a strerror_r that returns the text...
inline const char* strerror_text(const char* result, const char* /*buffer*/) { return result; }
// ...while the POSIX version (macOS) returns a status and fills the buffer.
inline const char* strerror_text(int /*status*/, const char* buffer) { return buffer; }
}  // namespace detail

inline std::string errno_text(int error) {
    char buffer[128];
    buffer[0] = '\0';
    return detail::strerror_text(::strerror_r(error, buffer, sizeof(buffer)), buffer);
}

}  // namespace llmgate
