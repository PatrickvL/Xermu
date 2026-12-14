// Data that shares a 4 KB page with code (XBE sections are often writable
// and executable): stores that miss the page's code bytes must not drop and
// retranslate its traces, while a store into the code still does.

#include "executor.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstring>
#include <memory>

int main() {
    int failures = 0;
    const uint8_t code[] = {
        0xB9, 0xE8, 0x03, 0x00, 0x00,               // 1000  mov ecx, 1000
        0x89, 0x0D, 0x00, 0x18, 0x00, 0x00,         // 1005  l: mov [0x1800], ecx
        0x83, 0x05, 0x04, 0x18, 0x00, 0x00, 0x03,   // 100B     add dword [0x1804], 3
        0x49,                                       // 1012     dec ecx
        0x75, 0xF0,                                 // 1013     jnz l
        0xC7, 0x05, 0x20, 0x10, 0x00, 0x00,         // 1015  mov dword [0x1020], 0x99
              0x99, 0x00, 0x00, 0x00,
        0xB8, 0x11, 0x00, 0x00, 0x00,               // 101F  mov eax, 0x11  (imm at 0x1020)
        0xF4,                                       // 1024  hlt
    };
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        auto e = make_test_executor();
        e->memory_mode = mode;
        if (!e->init()) { std::printf("init failed\n"); return 1; }
        e->load_guest(0x1000, code, sizeof code);
        e->ctx.gp[GP_ESP] = 0x8000;
        e->run(0x1000, 1'000'000);
        uint32_t last, sum;
        std::memcpy(&last, e->ram + 0x1800, 4);
        std::memcpy(&sum, e->ram + 0x1804, 4);
        const char* m = mode == MemoryMode::fastmem ? "fastmem " : "handlers";
        const bool data_ok = last == 1 && sum == 3000;
        const bool code_ok = e->ctx.gp[GP_EAX] == 0x99;
        const bool kept = e->traces_built < 20;
        std::printf("  %s data stores land: %s, code store retranslates: %s, "
                    "traces built: %llu (%s)\n", m, data_ok ? "ok" : "FAIL", code_ok ? "ok" : "FAIL",
                    (unsigned long long)e->traces_built, kept ? "ok" : "FAIL");
        if (!data_ok || !code_ok || !kept) ++failures;
        e->destroy();
    }
    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
