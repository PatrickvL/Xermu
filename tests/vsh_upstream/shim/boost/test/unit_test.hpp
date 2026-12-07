// Minimal Boost.Test stand-in for running upstream nv2a_vsh_cpu's exceptional-value tests
// without libboost-test-dev. Only the macros those tests use.
#pragma once
#include <cstdio>
#include <functional>
#include <sstream>
#include <string>
#include <vector>
namespace shim {
struct Case { std::string name; std::function<void()> fn; };
inline std::vector<Case>& cases() { static std::vector<Case> v; return v; }
inline int& failures() { static int f = 0; return f; }
inline int& checks() { static int c = 0; return c; }
inline std::string& prefix() { static std::string p; return p; }
struct Reg { Reg(const char* n, std::function<void()> f) { cases().push_back({prefix() + n, f}); } };
}
#define BOOST_AUTO_TEST_SUITE(name) namespace name {
#define BOOST_AUTO_TEST_SUITE_END() }
#define BOOST_AUTO_TEST_CASE(name) \
  static void name##_fn(); \
  static shim::Reg name##_reg(#name, name##_fn); \
  static void name##_fn()
#define SHIM_FAIL(msg) do { std::ostringstream _os; _os << msg; ++shim::failures(); \
  std::printf("  FAILURE %s:%d: %s\n", __FILE__, __LINE__, _os.str().c_str()); } while (0)
// BOOST_TEST(cond) or BOOST_TEST(cond, message-stream). The arity is picked
// with the EXPAND idiom, which MSVC's preprocessor also handles.
#define SHIM_EXPAND(x) x
#define SHIM_PICK(_1, _2, NAME, ...) NAME
#define SHIM_TEST_IMPL(cond, msg) do { ++shim::checks(); if (!(cond)) { SHIM_FAIL(#cond << " " << msg); } } while (0)
#define SHIM_TEST1(cond) SHIM_TEST_IMPL(cond, "")
#define SHIM_TEST2(cond, msg) SHIM_TEST_IMPL(cond, msg)
#define BOOST_TEST(...) SHIM_EXPAND(SHIM_PICK(__VA_ARGS__, SHIM_TEST2, SHIM_TEST1)(__VA_ARGS__))
#define BOOST_CHECK_MESSAGE(cond, ...) BOOST_TEST(cond, __VA_ARGS__)
#define BOOST_ERROR(...) do { SHIM_FAIL(__VA_ARGS__); } while (0)
#define BOOST_TEST_MESSAGE(...) do { std::ostringstream _os; _os << __VA_ARGS__; std::printf("%s\n", _os.str().c_str()); } while (0)
#define BOOST_TEST_CONTEXT(...) if (true)
#define BOOST_TEST_INFO(...) ((void)0)
#define BOOST_TEST_INFO_SCOPE(...) ((void)0)
#define BOOST_TEST_MODULE(...)
