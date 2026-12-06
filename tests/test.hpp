#pragma once
#include "common.hpp"
#include <cstdio>
#include <cmath>
#include <type_traits>
#include <utility>
#include <vector>
#include <string>

namespace oldbox::test {
struct TestCase { const char* name; void (*fn)(); };
std::vector<TestCase>& registry();
extern int failures;
void fail(const char* file, int line, const std::string& msg);

// Compare two values exactly as the built-in operator== would, but make the
// usual arithmetic conversions explicit.  This keeps the /W4 signed/unsigned
// mismatch warning (C4389) out of the test suite while preserving the
// comparison result the tests were written against (for example a -1 sentinel
// compared with 0xFFFFFFFFu).
template <typename A, typename B>
[[nodiscard]] constexpr bool equal_values(const A& a, const B& b) {
    if constexpr (std::is_integral_v<A> && std::is_integral_v<B>) {
        using Common = std::common_type_t<A, B>;
        return static_cast<Common>(a) == static_cast<Common>(b);
    } else {
        return a == b;
    }
}
}

#define TEST(name) \
    static void name(); \
    static bool reg_##name = ([] { oldbox::test::registry().push_back({#name, name}); return true; })(); \
    static void name()

#define CHECK(cond) do { if (!(cond)) oldbox::test::fail(__FILE__, __LINE__, #cond); } while (0)
#define CHECK_EQ(a,b) do { auto va=(a); auto vb=(b); if (!oldbox::test::equal_values(va, vb)) oldbox::test::fail(__FILE__, __LINE__, std::format("{} != {}", va, vb)); } while (0)
