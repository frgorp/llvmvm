#pragma once

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

namespace llvmvm::test {

template <typename T>
inline std::string formatValue(const T& v) {
  if constexpr (std::is_enum_v<T>) {
    return std::to_string(static_cast<std::underlying_type_t<T>>(v));
  } else if constexpr (std::is_same_v<T, std::nullptr_t>) {
    return "nullptr";
  } else {
    std::ostringstream oss;
    oss << v;
    return oss.str();
  }
}

struct TestCase {
  std::string suite;
  std::string name;
  std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
  static std::vector<TestCase> cases;
  return cases;
}

inline int& currentFailures() {
  static int fails = 0;
  return fails;
}

struct TestRegistrar {
  TestRegistrar(const char* suite, const char* name, std::function<void()> fn) {
    registry().push_back({suite, name, std::move(fn)});
  }
};

struct FatalAssertionError {};

inline void reportFailure(const char* file, int line, const std::string& msg) {
  ++currentFailures();
  std::cerr << "  [FAIL] " << file << ":" << line << ": " << msg << "\n";
}

#define LLVMVM_TEST(suite, name)                                              \
  static void llvmvm_test_##suite##_##name();                                 \
  static ::llvmvm::test::TestRegistrar llvmvm_reg_##suite##_##name(           \
      #suite, #name, llvmvm_test_##suite##_##name);                           \
  static void llvmvm_test_##suite##_##name()

#define EXPECT_TRUE(cond)                                                     \
  do {                                                                        \
    if (!(cond)) {                                                            \
      ::llvmvm::test::reportFailure(__FILE__, __LINE__,                       \
                                    std::string("Expected true: ") + #cond);  \
    }                                                                         \
  } while (0)

#define EXPECT_FALSE(cond)                                                    \
  do {                                                                        \
    if ((cond)) {                                                             \
      ::llvmvm::test::reportFailure(__FILE__, __LINE__,                       \
                                    std::string("Expected false: ") + #cond); \
    }                                                                         \
  } while (0)

#define ASSERT_TRUE(cond)                                                     \
  do {                                                                        \
    if (!(cond)) {                                                            \
      ::llvmvm::test::reportFailure(__FILE__, __LINE__,                       \
                                    std::string("Asserted true: ") + #cond);  \
      throw ::llvmvm::test::FatalAssertionError{};                            \
    }                                                                         \
  } while (0)

#define ASSERT_FALSE(cond)                                                    \
  do {                                                                        \
    if ((cond)) {                                                             \
      ::llvmvm::test::reportFailure(__FILE__, __LINE__,                       \
                                    std::string("Asserted false: ") + #cond); \
      throw ::llvmvm::test::FatalAssertionError{};                            \
    }                                                                         \
  } while (0)

#define EXPECT_EQ(a, b)                                                       \
  do {                                                                        \
    auto _a = (a);                                                            \
    auto _b = (b);                                                            \
    if (!(_a == _b)) {                                                        \
      std::ostringstream _oss;                                                \
      _oss << "Expected " << #a << " == " << #b << " (got ["                  \
           << ::llvmvm::test::formatValue(_a) << "] vs ["                     \
           << ::llvmvm::test::formatValue(_b) << "])";                        \
      ::llvmvm::test::reportFailure(__FILE__, __LINE__, _oss.str());          \
    }                                                                         \
  } while (0)

#define ASSERT_EQ(a, b)                                                       \
  do {                                                                        \
    auto _a = (a);                                                            \
    auto _b = (b);                                                            \
    if (!(_a == _b)) {                                                        \
      std::ostringstream _oss;                                                \
      _oss << "Asserted " << #a << " == " << #b << " (got ["                  \
           << ::llvmvm::test::formatValue(_a) << "] vs ["                     \
           << ::llvmvm::test::formatValue(_b) << "])";                        \
      ::llvmvm::test::reportFailure(__FILE__, __LINE__, _oss.str());          \
      throw ::llvmvm::test::FatalAssertionError{};                            \
    }                                                                         \
  } while (0)

#define EXPECT_NE(a, b)                                                       \
  do {                                                                        \
    auto _a = (a);                                                            \
    auto _b = (b);                                                            \
    if (_a == _b) {                                                           \
      std::ostringstream _oss;                                                \
      _oss << "Expected " << #a << " != " << #b << " (both ["                 \
           << ::llvmvm::test::formatValue(_a) << "])";                        \
      ::llvmvm::test::reportFailure(__FILE__, __LINE__, _oss.str());          \
    }                                                                         \
  } while (0)

#define ASSERT_NE(a, b)                                                       \
  do {                                                                        \
    auto _a = (a);                                                            \
    auto _b = (b);                                                            \
    if (_a == _b) {                                                           \
      std::ostringstream _oss;                                                \
      _oss << "Asserted " << #a << " != " << #b << " (both ["                 \
           << ::llvmvm::test::formatValue(_a) << "])";                        \
      ::llvmvm::test::reportFailure(__FILE__, __LINE__, _oss.str());          \
      throw ::llvmvm::test::FatalAssertionError{};                            \
    }                                                                         \
  } while (0)

#define EXPECT_LT(a, b)                                                       \
  do {                                                                        \
    auto _a = (a);                                                            \
    auto _b = (b);                                                            \
    if (!(_a < _b)) {                                                         \
      std::ostringstream _oss;                                                \
      _oss << "Expected " << #a << " < " << #b << " (got ["                   \
           << ::llvmvm::test::formatValue(_a) << "] vs ["                     \
           << ::llvmvm::test::formatValue(_b) << "])";                        \
      ::llvmvm::test::reportFailure(__FILE__, __LINE__, _oss.str());          \
    }                                                                         \
  } while (0)

#define EXPECT_GT(a, b)                                                       \
  do {                                                                        \
    auto _a = (a);                                                            \
    auto _b = (b);                                                            \
    if (!(_a > _b)) {                                                         \
      std::ostringstream _oss;                                                \
      _oss << "Expected " << #a << " > " << #b << " (got ["                   \
           << ::llvmvm::test::formatValue(_a) << "] vs ["                     \
           << ::llvmvm::test::formatValue(_b) << "])";                        \
      ::llvmvm::test::reportFailure(__FILE__, __LINE__, _oss.str());          \
    }                                                                         \
  } while (0)

#define EXPECT_GE(a, b)                                                       \
  do {                                                                        \
    auto _a = (a);                                                            \
    auto _b = (b);                                                            \
    if (!(_a >= _b)) {                                                        \
      std::ostringstream _oss;                                                \
      _oss << "Expected " << #a << " >= " << #b << " (got ["                  \
           << ::llvmvm::test::formatValue(_a) << "] vs ["                     \
           << ::llvmvm::test::formatValue(_b) << "])";                        \
      ::llvmvm::test::reportFailure(__FILE__, __LINE__, _oss.str());          \
    }                                                                         \
  } while (0)

#define EXPECT_NEAR(a, b, eps)                                                \
  do {                                                                        \
    double _a = static_cast<double>(a);                                       \
    double _b = static_cast<double>(b);                                       \
    if (std::fabs(_a - _b) > (eps)) {                                         \
      std::ostringstream _oss;                                                \
      _oss << "Expected |" << #a << " - " << #b << "| <= " << (eps)           \
           << " (got " << _a << " vs " << _b << ")";                          \
      ::llvmvm::test::reportFailure(__FILE__, __LINE__, _oss.str());          \
    }                                                                         \
  } while (0)

#define EXPECT_OK(err_or_res)                                                 \
  do {                                                                        \
    const auto& _er = (err_or_res);                                           \
    if (!_er.ok()) {                                                          \
      ::llvmvm::test::reportFailure(                                          \
          __FILE__, __LINE__,                                                 \
          std::string("Expected OK for ") + #err_or_res);                     \
    }                                                                         \
  } while (0)

#define ASSERT_OK(err_or_res)                                                 \
  do {                                                                        \
    const auto& _er = (err_or_res);                                           \
    if (!_er.ok()) {                                                          \
      ::llvmvm::test::reportFailure(                                          \
          __FILE__, __LINE__,                                                 \
          std::string("Asserted OK for ") + #err_or_res);                     \
      throw ::llvmvm::test::FatalAssertionError{};                            \
    }                                                                         \
  } while (0)

inline int runAllTests(int argc, char** argv) {
  std::string filter;
  for (int i = 1; i < argc; ++i) {
    if (std::strncmp(argv[i], "--filter=", 9) == 0) {
      filter = argv[i] + 9;
    }
  }
  int passed = 0;
  int failed = 0;
  int skipped = 0;
  for (const auto& tc : registry()) {
    std::string full = tc.suite + "." + tc.name;
    if (!filter.empty() && full.find(filter) == std::string::npos) {
      ++skipped;
      continue;
    }
    std::cout << "[ RUN      ] " << full << "\n";
    int before = currentFailures();
    try {
      tc.fn();
    } catch (const FatalAssertionError&) {
      // Failure already recorded
    } catch (const std::exception& ex) {
      reportFailure(__FILE__, __LINE__,
                    std::string("Uncaught std::exception: ") + ex.what());
    } catch (...) {
      reportFailure(__FILE__, __LINE__, "Uncaught unknown exception");
    }
    if (currentFailures() == before) {
      std::cout << "[       OK ] " << full << "\n";
      ++passed;
    } else {
      std::cout << "[  FAILED  ] " << full << "\n";
      ++failed;
    }
  }
  std::cout << "========== Summary: " << passed << " passed, " << failed
            << " failed, " << skipped << " skipped ==========\n";
  return failed == 0 ? 0 : 1;
}

}  // namespace llvmvm::test

#define LLVMVM_TEST_MAIN()                                                    \
  int main(int argc, char** argv) {                                           \
    return ::llvmvm::test::runAllTests(argc, argv);                           \
  }
