#pragma once

#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hermes::test {

struct Case {
    std::string name;
    std::function<void()> run;
};

inline std::vector<Case>& cases() {
    static std::vector<Case> registered;
    return registered;
}

struct Registration {
    Registration(std::string name, std::function<void()> run) {
        cases().push_back(Case{std::move(name), std::move(run)});
    }
};

inline void require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

inline int run_all() {
    int failures = 0;
    for (const Case& test_case : cases()) {
        try {
            test_case.run();
            std::cout << "[PASS] " << test_case.name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "[FAIL] " << test_case.name << ": " << error.what() << '\n';
        }
    }
    std::cout << cases().size() << " tests, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}

} // namespace hermes::test

#define HERMES_TEST(name) \
    static void name(); \
    static const ::hermes::test::Registration name##_registration(#name, name); \
    static void name()

#define HERMES_REQUIRE(condition) \
    ::hermes::test::require((condition), #condition)

#define HERMES_REQUIRE_EQ(actual, expected) \
    ::hermes::test::require((actual) == (expected), #actual " == " #expected)
