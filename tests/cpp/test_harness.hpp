#pragma once

#include <cmath>
#include <iostream>
#include <string>

namespace opendof::test {

inline int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                      \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE(" #cond ")\n"; \
            ++opendof::test::g_failures;                                                       \
        }                                                                                      \
    } while (0)

#define EXPECT_EQ(a, b)                                                                        \
    do {                                                                                       \
        auto _va = (a);                                                                        \
        auto _vb = (b);                                                                        \
        if (!(_va == _vb)) {                                                                   \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ(" #a ", " #b  \
                      << ") got [" << _va << "] vs [" << _vb << "]\n";                         \
            ++opendof::test::g_failures;                                                       \
        }                                                                                      \
    } while (0)

#define EXPECT_NEAR(a, b, eps)                                                                 \
    do {                                                                                       \
        double _va = static_cast<double>(a);                                                   \
        double _vb = static_cast<double>(b);                                                   \
        if (std::fabs(_va - _vb) > (eps)) {                                                    \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_NEAR(" #a ", " #b \
                      << ") got [" << _va << "] vs [" << _vb << "]\n";                         \
            ++opendof::test::g_failures;                                                       \
        }                                                                                      \
    } while (0)

inline int report_and_exit(const char* suite_name) {
    if (g_failures == 0) {
        std::cout << "[PASS] " << suite_name << "\n";
        return 0;
    }
    std::cerr << "[FAILED] " << suite_name << " (" << g_failures << " assertion failures)\n";
    return 1;
}

}  // namespace opendof::test
