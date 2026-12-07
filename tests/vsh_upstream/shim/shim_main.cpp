#include <boost/test/unit_test.hpp>
int main() {
  int bad = 0;
  for (auto& c : shim::cases()) {
    int before = shim::failures();
    c.fn();
    bool ok = shim::failures() == before;
    if (!ok) bad++;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", c.name.c_str());
  }
  std::printf("cases=%zu failing=%d checks=%d failures=%d\n", shim::cases().size(), bad, shim::checks(), shim::failures());
  return bad ? 1 : 0;
}
