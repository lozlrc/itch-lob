// Strict numeric arguments. strtoul and friends turn "junk" into 0 and "-1"
// into the largest unsigned value, so a typo in a risk limit could silently
// switch the limit off. These accept a complete, in-range number or fail.
#pragma once

#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace lob::cli {

template <class Int>
inline bool parse_int(const char* s, Int& out) {
    const char* end = s + std::strlen(s);
    Int v{};
    const auto [p, ec] = std::from_chars(s, end, v);
    if (ec != std::errc{} || p != end) return false;
    out = v;
    return true;
}

inline bool parse_finite(const char* s, double& out) {
    char* end = nullptr;
    errno = 0;
    const double v = std::strtod(s, &end);
    if (end == s || *end != '\0' || errno == ERANGE || !std::isfinite(v)) return false;
    out = v;
    return true;
}

[[noreturn]] inline void bad_value(const char* flag, const char* value) {
    std::fprintf(stderr, "%s: invalid value '%s'\n", flag, value);
    std::exit(2);
}

template <class Int>
inline void need_int(const char* flag, const char* value, Int& out) {
    if (!parse_int(value, out)) bad_value(flag, value);
}

}  // namespace lob::cli
