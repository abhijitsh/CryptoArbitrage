// Minimal test harness. No dependencies, so the test suite builds the moment
// the compiler does. Swapped for doctest later if it ever needs more than this.
#pragma once

#include <cstdio>
#include <string>

namespace t {

inline int checks = 0;
inline int failures = 0;
inline const char* current = "";

inline void begin(const char* name) {
    current = name;
    std::printf("  %-42s", name);
    std::fflush(stdout);
}

inline void end() {
    std::printf("\n");
}

inline void fail(const char* file, int line, const char* expr, const std::string& detail) {
    ++failures;
    std::printf("\n    FAIL %s:%d\n      %s\n", file, line, expr);
    if (!detail.empty()) std::printf("      %s\n", detail.c_str());
}

#define CHECK(expr)                                                       \
    do {                                                                  \
        ++::t::checks;                                                    \
        if (!(expr)) ::t::fail(__FILE__, __LINE__, #expr, "");            \
    } while (0)

#define CHECK_MSG(expr, detail)                                           \
    do {                                                                  \
        ++::t::checks;                                                    \
        if (!(expr)) ::t::fail(__FILE__, __LINE__, #expr, (detail));      \
    } while (0)

#define CHECK_EQ(a, b)                                                    \
    do {                                                                  \
        ++::t::checks;                                                    \
        auto _a = (a); auto _b = (b);                                     \
        if (!(_a == _b)) {                                                \
            ::t::fail(__FILE__, __LINE__, #a " == " #b,                   \
                      "got " + std::to_string(_a) +                       \
                      ", expected " + std::to_string(_b));                \
        }                                                                 \
    } while (0)

inline int report() {
    std::printf("\n%s  %d checks, %d failures\n",
                failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
}

}  // namespace t
