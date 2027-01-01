// Kernel call meter of the capture tool: the guest cycles each export of a
// retail kernel takes, for the HLE call costs (hle_call_cost.hpp,
// tools/gen_hle_call_costs.py).  A measuring tool: silent and not installed
// unless XERMU_KCALL_METER is set.
//
//   XERMU_KCALL_METER=FILE  under a guest kernel (--bios, --kernel): hook
//                           every function export and write one line per
//                           measured call to FILE: ordinal, cycles, size
//                           argument (hle_cost_size_arg, else 0), and 1 if
//                           an interrupt came in during the call.
//
// The export table is read from the kernel image in RAM (ImageBase
// 0x80010000 = physical 0x10000) once it holds one; which exports are
// functions comes from the shared table (oxkrnl exports.inc).  A call is
// measured from its export's entry to its return to the caller, for callers
// in title code (below 0x80000000) only, and only when the kernel did not
// switch threads during it (the KPRCB's context switch count): a call that
// waited took the other threads' time too.  Cycles are the device clock's
// steps (cycle time: one step per cycle).  Only numbers leave the run; no
// kernel bytes are written anywhere.
#pragma once
#include "cpu/executor.hpp"
#include "systems/microsoft/xbox/hle/hle_call_cost.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class KernelCallMeter {
public:
    void configure_from_env() {
        if (const char* p = std::getenv("XERMU_KCALL_METER"); p && *p) path_ = p;
    }
    bool active() const { return !path_.empty(); }

    // Install on a machine's executor; `device_time` is its device clock.
    void attach(Executor& exec, const uint64_t* device_time) {
        if (!active()) return;
        exec_ = &exec;
        device_time_ = device_time;
        if (!out_) out_ = std::fopen(path_.c_str(), "w");
        exec.on_hook = on_hook;
        exec.hook_user = this;
    }

    // Between run slices: the exports hooked once the kernel image is there.
    void poll() {
        if (!exec_ || installed_ || !out_) return;
        install();
    }

    ~KernelCallMeter() {
        if (out_) {
            std::fprintf(stderr, "[kcall-meter] %llu calls measured, %llu dropped (thread switch)\n",
                         (unsigned long long)measured_, (unsigned long long)switched_);
            std::fclose(out_);
        }
    }

private:
    static constexpr uint32_t IMAGE_VA = 0x80010000u, IMAGE_PA = 0x10000u;
    // KPCR (FS): PrcbData.CurrentThread, InterruptCount, KeContextSwitches.
    static constexpr uint32_t KPCR_THREAD = 0x28, KPCR_INTERRUPTS = 0x38, KPCR_SWITCHES = 0x48;

    struct Pending {
        uint32_t ordinal, ret, esp_after, size, switches, interrupts;
        uint64_t t0;
    };

    std::string path_;
    FILE* out_ = nullptr;
    Executor* exec_ = nullptr;
    const uint64_t* device_time_ = nullptr;
    bool installed_ = false;
    std::unordered_map<uint32_t, uint32_t> entry_;      // export VA -> ordinal
    std::unordered_map<uint32_t, uint32_t> pop_bytes_;  // ordinal -> argument bytes the callee pops
    std::unordered_set<uint32_t> ret_hooks_;
    std::unordered_map<uint32_t, std::vector<Pending>> pending_;   // by thread
    uint64_t measured_ = 0, switched_ = 0;

    bool peek(uint32_t va, uint32_t size, void* buf) const {
        auto* dst = static_cast<uint8_t*>(buf);
        Executor& exec = *exec_;
        while (size) {
            const uint32_t pa = exec.paging_enabled() ? exec.walk_va(va, false) : unpaged_alias(exec.ctx, va);
            if (pa == ~0u || pa >= exec.ram_size) return false;
            const uint32_t n = std::min(size, 0x1000u - (va & 0xFFFu));
            std::memcpy(dst, exec.phys + pa, n);
            dst += n, va += n, size -= n;
        }
        return true;
    }
    uint32_t rd32(uint32_t va) const {
        uint32_t v = 0;
        peek(va, 4, &v);
        return v;
    }
    uint32_t phys32(uint32_t pa) const {
        uint32_t v = 0;
        if (pa + 4 <= exec_->ram_size) std::memcpy(&v, exec_->phys + pa, 4);
        return v;
    }
    uint64_t now() const { return *device_time_ * exec_->tick_period + exec_->tick_counter; }

    void install() {
        // The kernel PE at physical 0x10000, its export directory.
        if (exec_->ctx.eip < 0x80000000u || (phys32(IMAGE_PA) & 0xFFFF) != 0x5A4D) return;
        const uint32_t pe = IMAGE_PA + phys32(IMAGE_PA + 0x3C);
        if (pe + 0x80 > exec_->ram_size || phys32(pe) != 0x4550) return;
        const uint32_t dir = phys32(pe + 0x78);   // PE32 DataDirectory[0], the exports
        if (!dir) return;
        const uint32_t base = phys32(IMAGE_PA + dir + 0x10), count = phys32(IMAGE_PA + dir + 0x14);
        const uint32_t funcs = phys32(IMAGE_PA + dir + 0x1C);
        if (count == 0 || count > 512) return;
        struct Export { uint32_t ord; uint32_t bytes; bool data; bool caller_pops; };
        static const Export table[] = {
#define XK_FUNC(o, n, c, b, r) {o, b, false, XK_CONV_##c},
#define XK_DATA(o, n) {o, 0, true, false},
#define XK_CONV_STD false
#define XK_CONV_FAST false
#define XK_CONV_CDECL true
#include "xboxkrnl/exports.inc"
#undef XK_FUNC
#undef XK_DATA
#undef XK_CONV_STD
#undef XK_CONV_FAST
#undef XK_CONV_CDECL
        };
        uint32_t hooked = 0;
        for (const Export& e : table) {
            if (e.data || e.ord < base || e.ord - base >= count) continue;
            const uint32_t rva = phys32(IMAGE_PA + funcs + 4 * (e.ord - base));
            if (!rva) continue;
            entry_[IMAGE_VA + rva] = e.ord;
            // FASTCALL: the first two arguments in ECX/EDX (exports.inc's bytes are the stack's).
            pop_bytes_[e.ord] = e.caller_pops ? 0 : e.bytes;
            exec_->add_hook(IMAGE_VA + rva);
            ++hooked;
        }
        installed_ = true;
        std::fprintf(stderr, "[kcall-meter] %u exports hooked\n", hooked);
    }

    static void on_hook(Executor& exec, uint32_t eip, void* user) {
        auto& m = *static_cast<KernelCallMeter*>(user);
        exec.hook_bypass_ = eip;   // the guest code there runs next
        const uint32_t esp = exec.ctx.gp[GP_ESP], fs = exec.ctx.fs_base;
        const uint32_t thread = m.rd32(fs + KPCR_THREAD);
        if (m.ret_hooks_.count(eip)) m.returned(thread, eip, esp);
        auto e = m.entry_.find(eip);
        if (e == m.entry_.end()) return;
        const uint32_t ret = m.rd32(esp);
        if (ret >= 0x80000000u || ret < 0x10000u) return;   // the kernel's own calls, or no caller
        const int arg = xbe::hle_cost_size_arg(e->second);
        Pending p{ e->second, ret, esp + 4 + m.pop_bytes_[e->second], arg >= 0 ? m.rd32(esp + 4 + 4 * arg) : 0,
                   m.rd32(fs + KPCR_SWITCHES), m.rd32(fs + KPCR_INTERRUPTS), m.now() };
        m.pending_[thread].push_back(p);
        if (m.ret_hooks_.insert(ret).second) exec.add_hook(ret);
    }

    void returned(uint32_t thread, uint32_t eip, uint32_t esp) {
        auto it = pending_.find(thread);
        if (it == pending_.end()) return;
        std::vector<Pending>& st = it->second;
        // Calls left by an exception unwind (their frames are gone) are dropped.
        while (!st.empty() && st.back().esp_after < esp) st.pop_back();
        if (st.empty() || st.back().ret != eip || st.back().esp_after != esp) return;
        const Pending p = st.back();
        st.pop_back();
        const uint32_t fs = exec_->ctx.fs_base;
        if (rd32(fs + KPCR_SWITCHES) != p.switches) {
            ++switched_;
            return;
        }
        ++measured_;
        std::fprintf(out_, "%u\t%llu\t%u\t%u\n", p.ordinal, (unsigned long long)(now() - p.t0), p.size,
                     rd32(fs + KPCR_INTERRUPTS) != p.interrupts ? 1u : 0u);
    }
};
