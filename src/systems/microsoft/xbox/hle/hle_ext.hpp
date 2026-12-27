#pragma once
// ---------------------------------------------------------------------------
// hle_ext.hpp — the HLE kernel's remaining exports: Rtl strings, integers
// and characters, the interlocked list and SList functions, the port
// buffer functions, Xc public-key functions and modular exponentiation, the
// crypto vector (XcUpdateCrypto), device queues, IRP allocation, share
// access, debug and profiling entry points.  Semantics after nboxkrnl
// (GPL-2.0-or-later) and NT's documented behaviour; argument counts after
// the shared export table (oxkrnl/include/xboxkrnl/exports.inc).
//
// Included by hle_kernel.hpp after the dispatcher-object handlers;
// hle_ext_ordinal() returns false for ordinals it does not handle.
// ---------------------------------------------------------------------------

namespace xbe {

// ---- Characters (ISO 8859-1, as the Xbox kernel's tables) -----------------
inline uint8_t hle_upper_char(uint8_t c) {
    if (c >= 'a' && c <= 'z') return c ^ 0x20;
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return c ^ 0x20;
    if (c == 0xFF) return '?';
    return c;
}
inline uint8_t hle_lower_char(uint8_t c) {
    if (c >= 'A' && c <= 'Z') return c ^ 0x20;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c ^ 0x20;
    return c;
}
// RtlUpcaseUnicodeChar/RtlDowncaseUnicodeChar: binary search of the shared
// case runs (oxkrnl/include/xboxkrnl/unicode_case.hpp).
template <size_t N>
inline uint16_t hle_case_map(const xboxkrnl::unicode_case::Run (&runs)[N], uint16_t c) {
    size_t lo = 0, hi = N;   // the first run after c
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (runs[mid].first <= c) lo = mid + 1; else hi = mid;
    }
    if (!lo) return c;
    const auto& r = runs[lo - 1];
    const unsigned off = c - r.first;
    return off <= r.span && !(off & r.skip) ? (uint16_t)(c + r.delta) : c;
}
inline uint16_t hle_upcase_wchar(uint16_t c) { return hle_case_map(xboxkrnl::unicode_case::UPCASE, c); }
inline uint16_t hle_downcase_wchar(uint16_t c) { return hle_case_map(xboxkrnl::unicode_case::DOWNCASE, c); }

// ---- Multi-precision modular exponentiation (XcModExp) ---------------------
// Little-endian 32-bit limbs.  Shift-and-add modular multiplication: slow
// for 2048-bit exponents, but titles use it for RSA public operations
// (exponent 65537) and XNet's 768-bit Diffie-Hellman.
namespace xc_bn {
inline int cmp(const uint32_t* a, const uint32_t* b, uint32_t n) {
    for (uint32_t i = n; i-- > 0;) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}
inline uint32_t add(uint32_t* a, const uint32_t* b, uint32_t n) {
    uint64_t c = 0;
    for (uint32_t i = 0; i < n; ++i) { c += (uint64_t)a[i] + b[i]; a[i] = (uint32_t)c; c >>= 32; }
    return (uint32_t)c;
}
inline void sub(uint32_t* a, const uint32_t* b, uint32_t n) {
    uint64_t borrow = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t d = (uint64_t)a[i] - b[i] - borrow;
        a[i] = (uint32_t)d;
        borrow = (d >> 63) & 1;
    }
}
// a = (a + b) mod m, for a, b < m.
inline void addmod(uint32_t* a, const uint32_t* b, const uint32_t* m, uint32_t n) {
    if (add(a, b, n) || cmp(a, m, n) >= 0) sub(a, m, n);
}
inline uint32_t top_bit(const uint32_t* a, uint32_t n) {   // bits used (0 for zero)
    for (uint32_t i = n; i-- > 0;)
        if (a[i]) { uint32_t b = 32; while (!(a[i] >> (b - 1))) --b; return i * 32 + b; }
    return 0;
}
// r = a * b mod m (a < m); r must not alias a or b.
inline void mulmod(uint32_t* r, const uint32_t* a, const uint32_t* b, const uint32_t* m, uint32_t n) {
    memset(r, 0, n * 4);
    for (uint32_t bit = top_bit(b, n); bit-- > 0;) {
        addmod(r, r, m, n);
        if ((b[bit / 32] >> (bit % 32)) & 1) addmod(r, a, m, n);
    }
}
// r = b^e mod m.  False for a zero modulus.
inline bool modexp(uint32_t* r, const uint32_t* b, const uint32_t* e, const uint32_t* m, uint32_t n) {
    if (!n || !top_bit(m, n)) return false;
    std::vector<uint32_t> base(n), one(n, 0), acc(n), t(n);
    one[0] = 1;
    if (n == 1 && m[0] == 1) one[0] = 0;
    mulmod(base.data(), one.data(), b, m, n);              // b mod m
    if (cmp(one.data(), m, n) >= 0) sub(one.data(), m, n);
    acc = one;
    for (uint32_t bit = top_bit(e, n); bit-- > 0;) {
        mulmod(t.data(), acc.data(), acc.data(), m, n);
        acc.swap(t);
        if ((e[bit / 32] >> (bit % 32)) & 1) {
            mulmod(t.data(), acc.data(), base.data(), m, n);
            acc.swap(t);
        }
    }
    memcpy(r, acc.data(), n * 4);
    return true;
}
} // namespace xc_bn

// XcVerifyPKCS1Signature: Signature ^ e mod n over the key's bit length,
// read as little-endian bytes, must hold the SHA-1 digest byte-reversed, an
// optional DigestInfo prefix (also reversed), a 0, 0xFF padding, then 1 and
// 0 at data length - 1 and data length.  As oxkrnl's (xc_crypt.cpp), which
// follows xbedump's verify_hash; not compared with hardware.
// `zero_modulus_ok`: a key whose modulus is all zero (no key known) accepts.
inline bool xc_verify_pkcs1(const GuestMem& mem, uint32_t sig_p, uint32_t key_p, uint32_t digest_p, bool zero_modulus_ok) {
    if (!mem.ok(key_p, 20) || !mem.ok(digest_p, 20)) return false;
    const uint32_t blob = mem.rd32(key_p + 4), bits = mem.rd32(key_p + 8), data_len = mem.rd32(key_p + 12);
    const uint32_t n = bits / 32;
    if (mem.rd32(key_p) != 0x31415352u || bits % 32 || !n || n > 128 || blob < bits / 8 || data_len < 20 + 2 ||
        data_len >= bits / 8 || !mem.ok(key_p + 20, n * 4))
        return false;
    std::vector<uint32_t> mod(n), sig(n), e(n, 0), out(n);
    mem.read(key_p + 20, mod.data(), n * 4);
    if (zero_modulus_ok && std::all_of(mod.begin(), mod.end(), [](uint32_t v) { return v == 0; })) return true;
    if (!mem.ok(sig_p, n * 4)) return false;
    mem.read(sig_p, sig.data(), n * 4);
    e[0] = mem.rd32(key_p + 16);
    if (!xc_bn::modexp(out.data(), sig.data(), e.data(), mod.data(), n)) return false;
    const uint8_t* m = reinterpret_cast<const uint8_t*>(out.data());
    uint8_t digest[20];
    mem.read(digest_p, digest, 20);
    for (uint32_t i = 0; i < 20; ++i)
        if (m[i] != digest[19 - i]) return false;
    // DER DigestInfo prefixes for SHA-1 (with and without the NULL
    // parameters), each reversed: length first.
    static const uint8_t kPrefixes[2][16] = {
        {15, 0x14, 0x04, 0x00, 0x05, 0x1A, 0x02, 0x03, 0x0E, 0x2B, 0x05, 0x06, 0x09, 0x30, 0x21, 0x30},
        {13, 0x14, 0x04, 0x1A, 0x02, 0x03, 0x0E, 0x2B, 0x05, 0x06, 0x07, 0x30, 0x1F, 0x30},
    };
    uint32_t zero = 20;
    for (const auto& p : kPrefixes)
        if (memcmp(p + 1, m + 20, p[0]) == 0) { zero = 20 + p[0]; break; }
    if (m[zero] != 0 || m[data_len] != 0 || m[data_len - 1] != 1) return false;
    for (uint32_t i = zero + 1; i < data_len - 1; ++i)
        if (m[i] != 0xFF) return false;
    return true;
}

// ---- Counted strings: {USHORT Length; USHORT MaximumLength; PVOID Buffer} --
struct HleStr { uint32_t at = 0; uint16_t len = 0, max = 0; uint32_t buf = 0; };
inline HleStr hle_read_str(const GuestMem& m, uint32_t p) {
    HleStr s;
    s.at = p;
    if (!m.ok(p, 8)) return s;
    s.len = m.rd16(p); s.max = m.rd16(p + 2); s.buf = m.rd32(p + 4);
    return s;
}
inline void hle_set_str(GuestMem& m, uint32_t p, uint16_t len, uint16_t max, uint32_t buf) {
    if (!m.ok(p, 8)) return;
    m.wr16(p, len); m.wr16(p + 2, max); m.wr32(p + 4, buf);
}
inline void hle_set_str_len(GuestMem& m, uint32_t p, uint16_t len) {
    m.wr16(p, len);
}
inline uint16_t hle_rdw(const GuestMem& m, uint32_t a) { return m.rd16(a); }
inline void hle_wrw(GuestMem& m, uint32_t a, uint16_t v) { m.wr16(a, v); }
inline uint8_t hle_rdb(const GuestMem& m, uint32_t a) { return m.rd8(a); }
inline void hle_wrb(GuestMem& m, uint32_t a, uint8_t v) { m.wr8(a, v); }

// RtlCharToInteger / RtlUnicodeStringToInteger: leading blanks, a sign, a
// 0x / 0o / 0b prefix when Base is 0, then digits while they are valid.
// `ch(i)` gives character i (0 past the end).
template <class CharAt>
inline uint32_t hle_parse_integer(CharAt ch, uint32_t count, uint32_t base, uint32_t& value) {
    uint32_t i = 0;
    while (i < count && ch(i) && ch(i) <= ' ') ++i;
    bool neg = false;
    if (i < count && (ch(i) == '-' || ch(i) == '+')) { neg = ch(i) == '-'; ++i; }
    if (base == 0) {
        base = 10;
        if (i + 1 < count && ch(i) == '0') {
            const uint32_t p = ch(i + 1);
            if (p == 'x' || p == 'X') { base = 16; i += 2; }
            else if (p == 'o' || p == 'O') { base = 8; i += 2; }
            else if (p == 'b' || p == 'B') { base = 2; i += 2; }
        }
    } else if (base != 2 && base != 8 && base != 10 && base != 16) {
        return xboxkrnl::status::X_STATUS_INVALID_PARAMETER;
    }
    uint32_t v = 0;
    for (; i < count && ch(i); ++i) {
        const uint32_t c = ch(i);
        uint32_t d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'Z') d = c - 'A' + 10;
        else break;
        if (d >= base) break;
        v = v * base + d;
    }
    value = neg ? (uint32_t)-(int32_t)v : v;
    return 0;
}

// The digits of `value` in `base` (2, 8, 10 or 16; 0 = 10), upper case.
inline bool hle_integer_digits(uint32_t value, uint32_t base, std::string& out) {
    if (base == 0) base = 10;
    if (base != 2 && base != 8 && base != 10 && base != 16) return false;
    out.clear();
    do { const uint32_t d = value % base; out.insert(out.begin(), (char)(d < 10 ? '0' + d : 'A' + d - 10)); value /= base; }
    while (value);
    return true;
}

// ---- KDEVICE_QUEUE {CSHORT Type; UCHAR Size; BOOLEAN Busy; LIST_ENTRY
// DeviceListHead} and KDEVICE_QUEUE_ENTRY {LIST_ENTRY; ULONG SortKey;
// BOOLEAN Inserted} -----------------------------------------------------------
namespace kdq {
constexpr uint32_t BUSY = 0x03, HEAD = 0x04, SIZE = 0x0C;
constexpr uint32_t E_SORT_KEY = 0x08, E_INSERTED = 0x0C;
constexpr uint16_t TYPE = 20;   // DeviceQueueObject
}
inline void hle_list_insert_before(GuestMem& m, uint32_t before, uint32_t entry) {
    const uint32_t prev = m.rd32(before + 4);
    m.wr32(entry, before);
    m.wr32(entry + 4, prev);
    m.wr32(prev, entry);
    m.wr32(before + 4, entry);
}
inline void hle_list_remove(GuestMem& m, uint32_t entry) {
    const uint32_t next = m.rd32(entry), prev = m.rd32(entry + 4);
    m.wr32(prev, next);
    m.wr32(next + 4, prev);
}
// Insert (sorted by key when `keyed`): FALSE and the queue marked busy if
// it was idle.
inline bool hle_device_queue_insert(GuestMem& m, uint32_t q, uint32_t entry, bool keyed, uint32_t key) {
    using namespace kdq;
    if (keyed) m.wr32(entry + E_SORT_KEY, key);
    if (!hle_rdb(m, q + BUSY)) {
        hle_wrb(m, q + BUSY, 1);
        hle_wrb(m, entry + E_INSERTED, 0);
        return false;
    }
    const uint32_t head = q + HEAD;
    uint32_t before = head;
    if (keyed)
        for (uint32_t e = m.rd32(head); e && e != head; e = m.rd32(e))
            if (m.rd32(e + E_SORT_KEY) > key) { before = e; break; }
    hle_list_insert_before(m, before, entry);
    hle_wrb(m, entry + E_INSERTED, 1);
    return true;
}
// Take the first entry (with a key: the first whose key is not below it,
// else the first), or mark the queue idle and return 0.
inline uint32_t hle_device_queue_remove(GuestMem& m, uint32_t q, bool keyed, uint32_t key) {
    using namespace kdq;
    const uint32_t head = q + HEAD;
    uint32_t first = m.rd32(head);
    if (!first || first == head) { hle_wrb(m, q + BUSY, 0); return 0; }
    if (keyed)
        for (uint32_t e = first; e && e != head; e = m.rd32(e))
            if (m.rd32(e + E_SORT_KEY) >= key) { first = e; break; }
    hle_list_remove(m, first);
    hle_wrb(m, first + E_INSERTED, 0);
    return first;
}

// The thread handle (as the scheduler knows it) of a KTHREAD, or of a
// thread handle given instead; 0 if none.
inline uint32_t hle_thread_of_kthread(Executor& exec, const XbeHeap& heap, uint32_t kthread) {
    if (heap.thread_fs.count(kthread)) return kthread;
    GuestMem m = guest_mem(exec);
    const uint32_t want = hle_ram_pa(exec.ctx, kthread);
    // The thread's object (ObReferenceObjectByHandle on its handle: the Xbox
    // kernel test suite suspends a thread created suspended through it).
    for (const auto& [h, obj] : heap.thread_objects)
        if (hle_ram_pa(exec.ctx, obj) == want) return h;
    for (const auto& [h, fs] : heap.thread_fs)
        if (fs && hle_ram_pa(exec.ctx, m.rd32(fs + xboxkrnl::kpcr::CURRENT_THREAD)) == want) return h;
    return 0;
}

// The key of a thread's priority entries: the RAM address of the thread's
// object (its handle's), whether the guest names the thread by that object
// or by its KTHREAD (ObReferenceObjectByHandle(NtCurrentThread()) gives the
// KTHREAD, the handle the object: Kabuki Warriors sets and reads its
// threads' priorities both ways); other addresses as they are.
inline uint32_t hle_thread_key(Executor& exec, const XbeHeap& heap, uint32_t thread) {
    if (const uint32_t h = hle_thread_of_kthread(exec, heap, thread))
        if (auto it = heap.thread_objects.find(h); it != heap.thread_objects.end()) return hle_ram_pa(exec.ctx, it->second);
    return hle_ram_pa(exec.ctx, thread);
}

// After a priority call on `thread` (a KTHREAD or a thread object; `key`:
// hle_thread_key's): the priority fields of a thread the HLE knows
// (hle_store_priority_fields), else of `thread` itself.
inline void hle_store_thread_priority(Executor& exec, const XbeHeap& heap, uint32_t thread, uint32_t key) {
    if (const uint32_t h = hle_thread_of_kthread(exec, heap, thread); h && heap.thread_objects.count(h)) {
        hle_store_priority_fields(exec, heap, h);
        return;
    }
    GuestMem mem = guest_mem(exec);
    if (!mem.ok(thread, 0x80)) return;
    const HlePriority p = hle_priority_of(heap, key);
    mem.wr8(thread + kth::PRIORITY, (uint8_t)p.priority);
    mem.wr8(thread + kth::BASE_PRIORITY, (uint8_t)p.base);
    mem.wr8(thread + kth::SATURATION, (uint8_t)p.saturation);
}

// FILE_OBJECT access bits (the byte after Type) for the share-access calls.
namespace fobj {
constexpr uint32_t ACCESS_BYTE = 0x02;
constexpr uint8_t READ = 0x02, WRITE = 0x04, DEL = 0x08, SH_READ = 0x10, SH_WRITE = 0x20, SH_DELETE = 0x40, SYNC = 0x80;
}
inline uint8_t hle_file_access_bits(uint32_t access, uint32_t share) {
    uint8_t b = 0;
    if (access & (0x20u | 0x01u)) b |= fobj::READ;        // FILE_EXECUTE | FILE_READ_DATA
    if (access & (0x02u | 0x04u)) b |= fobj::WRITE;       // FILE_WRITE_DATA | FILE_APPEND_DATA
    if (access & 0x10000u)        b |= fobj::DEL;         // DELETE
    if (access & 0x100000u)       b |= fobj::SYNC;        // SYNCHRONIZE
    if (b & (fobj::READ | fobj::WRITE | fobj::DEL)) {
        if (share & 1) b |= fobj::SH_READ;
        if (share & 2) b |= fobj::SH_WRITE;
        if (share & 4) b |= fobj::SH_DELETE;
    }
    return b;
}

// IoAllocateIrp / IoInitializeIrp: a zeroed IRP of `stack` locations.
inline void hle_initialize_irp(Executor& exec, uint32_t irp, uint32_t size, uint8_t stack) {
    using namespace io;
    GuestMem mem = guest_mem(exec);
    mem.zero(irp, size);
    mem.wr32(irp, X_IO_TYPE_IRP | (size << 16));
    io_wr8(exec, irp + X_IRP_STACK_COUNT, stack);
    io_wr8(exec, irp + X_IRP_CURRENT_LOCATION, (uint8_t)(stack + 1));
    mem.wr32(irp + X_IRP_THREAD_LIST, irp + X_IRP_THREAD_LIST);
    mem.wr32(irp + X_IRP_THREAD_LIST + 4, irp + X_IRP_THREAD_LIST);
    mem.wr32(irp + X_IRP_CURRENT_STACK, irp + X_IRP_SIZE + stack * X_SL_SIZE);
}
inline uint32_t hle_allocate_irp(Executor& exec, XbeHeap& heap, uint8_t stack) {
    using namespace io;
    if (!stack) stack = 1;
    const uint32_t size = X_IRP_SIZE + stack * X_SL_SIZE;
    const uint32_t irp = heap.sys_pool_alloc(exec, size);
    if (!irp) return 0;
    hle_initialize_irp(exec, irp, size, stack);
    heap.io_irps.insert(irp);
    return irp;
}

inline bool hle_ext_ordinal(Executor& exec, XbeHeap* heap, uint32_t ordinal) {
    using namespace xboxkrnl::status;
    GuestMem mem = guest_mem(exec);
    auto arg = [&](int i) { return stack_arg(exec, i); };
    auto finish = [&](uint32_t eax, int nargs) {
        exec.ctx.gp[GP_EAX] = eax;
        stdcall_cleanup(exec, nargs);
        return true;
    };
    auto finish64 = [&](uint64_t v, int nargs) {
        exec.ctx.gp[GP_EDX] = (uint32_t)(v >> 32);
        return finish((uint32_t)v, nargs);
    };
    auto rd64 = [&](uint32_t a) { return (uint64_t)mem.rd32(a) | (uint64_t)mem.rd32(a + 4) << 32; };
    auto ecx = exec.ctx.gp[GP_ECX], edx = exec.ctx.gp[GP_EDX];
    // Unicode / ANSI string helpers on guest memory.
    auto wstrlen = [&](uint32_t p) {
        uint32_t n = 0;
        while (mem.ok(p + 2 * n, 2) && hle_rdw(mem, p + 2 * n) && n < 0x8000) ++n;
        return n;
    };
    // Dest = Src with every character mapped (the case calls); Allocate
    // gives Dest a buffer of Src's length.
    auto map_unicode = [&](uint32_t dest, uint32_t src, bool allocate, uint16_t (*map)(uint16_t)) {
        const HleStr s = hle_read_str(mem, src);
        HleStr d = hle_read_str(mem, dest);
        if (allocate) {
            d.max = s.len;
            d.buf = heap->sys_pool_alloc(exec, std::max<uint32_t>(s.len, 2));
            if (!d.buf) return X_STATUS_NO_MEMORY;
            hle_set_str(mem, dest, 0, d.max, d.buf);
        } else if (s.len > d.max) {
            return X_STATUS_BUFFER_OVERFLOW;
        }
        for (uint32_t i = 0; 2 * i + 1 < s.len; ++i)
            hle_wrw(mem, d.buf + 2 * i, map(hle_rdw(mem, s.buf + 2 * i)));
        hle_set_str_len(mem, dest, s.len);
        return X_STATUS_SUCCESS;
    };

    switch (ordinal) {
    // ---- debugger ----
    case 6:     // VOID DbgBreakPointWithStatus(ULONG Status)
        xlog::print(xlog::Level::warning, "[hle] DbgBreakPointWithStatus(0x%08X) at EIP=0x%08X\n", arg(0), exec.ctx.eip);
        return finish(0, 1);
    case 7:     // NTSTATUS DbgLoadImageSymbols(PSTRING FileName, PVOID ImageBase, ULONG_PTR ProcessId)
    case 11:    // VOID DbgUnLoadImageSymbols(PSTRING FileName, PVOID ImageBase, ULONG_PTR ProcessId)
        return finish(0, 3);
    case 10:    // ULONG DbgPrompt(PCH Prompt, PCH Response, ULONG MaximumResponseLength): no debugger, no reply
        if (arg(2)) hle_wrb(mem, arg(1), 0);
        return finish(0, 3);

    // ---- interlocked large integers ----
    case 19: {  // LARGE_INTEGER ExInterlockedAddLargeInteger(PLARGE_INTEGER Addend, LARGE_INTEGER Increment, PKSPIN_LOCK)
        const uint64_t old = rd64(arg(0));
        mem.wr64(arg(0), old + ((uint64_t)arg(1) | (uint64_t)arg(2) << 32));
        return finish64(old, 4);
    }
    case 20:    // VOID FASTCALL ExInterlockedAddLargeStatistic(PLARGE_INTEGER Addend (ECX), ULONG Increment (EDX))
        mem.wr64(ecx, rd64(ecx) + edx);
        return true;
    case 21: {  // LONGLONG FASTCALL ExInterlockedCompareExchange64(PLONGLONG Destination (ECX),
                //     PLONGLONG Exchange (EDX), PLONGLONG Comparand)
        const uint64_t old = rd64(ecx);
        if (old == rd64(arg(0))) mem.wr64(ecx, rd64(edx));
        return finish64(old, 1);
    }

    // ---- interlocked doubly linked lists (FASTCALL: ListHead in ECX, ListEntry in EDX) ----
    case 32: {  // PLIST_ENTRY ExfInterlockedInsertHeadList: the old first entry, NULL if it was empty
        const uint32_t first = mem.rd32(ecx);
        hle_list_insert_before(mem, first, edx);
        exec.ctx.gp[GP_EAX] = first == ecx ? 0 : first;
        return true;
    }
    case 33: {  // PLIST_ENTRY ExfInterlockedInsertTailList: the old last entry, NULL if it was empty
        const uint32_t last = mem.rd32(ecx + 4);
        hle_list_insert_before(mem, ecx, edx);
        exec.ctx.gp[GP_EAX] = last == ecx ? 0 : last;
        return true;
    }
    case 34: {  // PLIST_ENTRY ExfInterlockedRemoveHeadList(ListHead (ECX))
        const uint32_t first = mem.rd32(ecx);
        if (!first || first == ecx) { exec.ctx.gp[GP_EAX] = 0; return true; }
        hle_list_remove(mem, first);
        exec.ctx.gp[GP_EAX] = first;
        return true;
    }

    // ---- SLists: SLIST_HEADER {PSINGLE_LIST_ENTRY Next; USHORT Depth; USHORT Sequence} ----
    case 56: {  // PSINGLE_LIST_ENTRY FASTCALL InterlockedFlushSList(ListHead (ECX))
        const uint32_t first = mem.rd32(ecx);
        mem.wr32(ecx, 0);
        hle_wrw(mem, ecx + 4, 0);
        exec.ctx.gp[GP_EAX] = first;
        return true;
    }
    case 57: {  // PSINGLE_LIST_ENTRY FASTCALL InterlockedPopEntrySList(ListHead (ECX))
        const uint32_t first = mem.rd32(ecx);
        if (first) {
            mem.wr32(ecx, mem.rd32(first));
            hle_wrw(mem, ecx + 4, (uint16_t)(hle_rdw(mem, ecx + 4) - 1));
        }
        exec.ctx.gp[GP_EAX] = first;
        return true;
    }
    case 58: {  // PSINGLE_LIST_ENTRY FASTCALL InterlockedPushEntrySList(ListHead (ECX), ListEntry (EDX))
        const uint32_t first = mem.rd32(ecx);
        mem.wr32(edx, first);
        mem.wr32(ecx, edx);
        hle_wrw(mem, ecx + 4, (uint16_t)(hle_rdw(mem, ecx + 4) + 1));
        hle_wrw(mem, ecx + 6, (uint16_t)(hle_rdw(mem, ecx + 6) + 1));
        exec.ctx.gp[GP_EAX] = first;
        return true;
    }

    // ---- file system cache ----
    case 35:    // ULONG FscGetCacheSize(): pages
        return finish(heap->fsc_cache_pages, 0);
    case 36:    // VOID FscInvalidateIdleBlocks()
        return finish(0, 0);

    // ---- HAL interrupts (delivered between scheduler steps here) ----
    case 38:    // VOID FASTCALL HalClearSoftwareInterrupt(KIRQL (CL)): the request is withdrawn
        hle_set_irql_pending(exec, hle_irql_pending(exec) & ~(1u << (exec.ctx.gp[GP_ECX] & 31)));
        return true;
    case 48:    // VOID FASTCALL HalRequestSoftwareInterrupt(KIRQL (CL)): APC_LEVEL or
        // DISPATCH_LEVEL pending, taken when the IRQL next goes below it
        // (KfLowerIrql) or at the next interrupt, not within the call: a
        // console does not run a queued DPC in the call at PASSIVE_LEVEL
        // (Xbox kernel test suite, KeInsertQueueDpc 3c).
        if ((exec.ctx.gp[GP_ECX] & 0xFF) == 1 || (exec.ctx.gp[GP_ECX] & 0xFF) == 2)
            hle_set_irql_pending(exec, hle_irql_pending(exec) | (1u << (exec.ctx.gp[GP_ECX] & 0xFF)));
        return true;
    case 39:    // VOID HalDisableSystemInterrupt(ULONG BusInterruptLevel)
        return finish(0, 1);
    case 43:    // VOID HalEnableSystemInterrupt(ULONG BusInterruptLevel, KINTERRUPT_MODE)
        return finish(0, 2);
    case 366: { // VOID HalWriteSMCScratchRegister(DWORD ScratchRegister): SMC register 0x0E
        uint32_t v = arg(0) & 0xFF;
        hle_smbus_transact(heap->smbus_ptr, 0x20, 0x0E, false, true, &v);
        heap->smc_scratch = arg(0);
        return finish(0, 1);
    }

    // ---- IRPs ----
    case 59: {  // PIRP IoAllocateIrp(CCHAR StackSize)
        return finish(hle_allocate_irp(exec, *heap, (uint8_t)arg(0)), 1);
    }
    case 72: {  // VOID IoFreeIrp(PIRP)
        const uint32_t irp = arg(0);
        if (heap->io_irps.erase(irp)) heap->free(irp);
        return finish(0, 1);
    }
    case 73:    // VOID IoInitializeIrp(PIRP, USHORT PacketSize, CCHAR StackSize)
        hle_initialize_irp(exec, arg(0), arg(1) & 0xFFFF, (uint8_t)arg(2));
        return finish(0, 3);
    case 60: {  // PIRP IoBuildAsynchronousFsdRequest(ULONG MajorFunction, PDEVICE_OBJECT, PVOID Buffer,
                //     ULONG Length, PLARGE_INTEGER StartingOffset, PIO_STATUS_BLOCK)
        const uint32_t irp = io_build_irp(exec, *heap, arg(1), (uint8_t)arg(0));
        if (irp) {
            io_set_rw(exec, irp, arg(2), arg(3), arg(4));
            io_wr32(exec, irp + io::X_IRP_USER_IOSB, arg(5));
        }
        return finish(irp, 6);
    }
    case 61: {  // PIRP IoBuildDeviceIoControlRequest(ULONG IoControlCode, PDEVICE_OBJECT, PVOID InputBuffer,
                //     ULONG InputBufferLength, PVOID OutputBuffer, ULONG OutputBufferLength,
                //     BOOLEAN InternalDeviceIoControl, PKEVENT, PIO_STATUS_BLOCK)
        using namespace io;
        const uint8_t major = (arg(6) & 0xFF) ? X_IRP_MJ_INTERNAL_DEVICE_CONTROL : X_IRP_MJ_DEVICE_CONTROL;
        const uint32_t irp = io_build_irp(exec, *heap, arg(1), major);
        if (irp) {
            const uint32_t sl = io_rd32(exec, irp + X_IRP_CURRENT_STACK) - X_SL_SIZE;
            io_wr32(exec, irp + X_IRP_USER_BUFFER, arg(4));
            io_wr32(exec, sl + X_SL_PARAMS + 0, arg(5));    // OutputBufferLength
            io_wr32(exec, sl + X_SL_PARAMS + 4, arg(2));    // InputBuffer
            io_wr32(exec, sl + X_SL_PARAMS + 8, arg(3));    // InputBufferLength
            io_wr32(exec, sl + X_SL_PARAMS + 12, arg(0));   // IoControlCode
            io_wr32(exec, irp + X_IRP_USER_EVENT, arg(7));
            io_wr32(exec, irp + X_IRP_USER_IOSB, arg(8));
        }
        return finish(irp, 9);
    }
    case 77: {  // VOID IoQueueThreadIrp(PIRP): the IRP's ThreadListEntry (0x08) goes at the
        // head of its Tail.Overlay.Thread's (0x50) ETHREAD IrpList (0x134, after
        // UniqueThread 0x12C and StartAddress 0x130); the thread is not set here
        // (NT IopQueueThreadIrp; Xbox kernel test suite).
        const uint32_t irp = arg(0), thread = mem.rd32(irp + io::X_IRP_THREAD);
        const uint32_t head = thread + 0x134, entry = irp + io::X_IRP_THREAD_LIST;
        if (thread && mem.ok(head, 8) && mem.ok(entry, 8)) {
            if (!mem.rd32(head)) { mem.wr32(head, head); mem.wr32(head + 4, head); }
            const uint32_t first = mem.rd32(head);
            mem.wr32(entry, first);
            mem.wr32(entry + 4, head);
            if (mem.ok(first, 8)) mem.wr32(first + 4, entry);
            mem.wr32(head, entry);
        }
        return finish(0, 1);
    }
    case 82: {  // VOID IoStartNextPacketByKey(PDEVICE_OBJECT, ULONG Key)
        using namespace io;
        const uint32_t esp = exec.ctx.gp[GP_ESP], ret = mem.rd32(esp), dev = arg(0), key = arg(1);
        io_wr32(exec, dev + X_DEV_CURRENT_IRP, 0);
        const uint32_t entry = hle_device_queue_remove(mem, dev + X_DEV_QUEUE, true, key);
        const uint32_t irp = entry ? entry - X_IRP_QUEUE_ENTRY : 0;
        const uint32_t start_io = io_rd32(exec, io_rd32(exec, dev + X_DEV_DRIVER) + X_DRV_START_IO);
        if (irp) io_wr32(exec, dev + X_DEV_CURRENT_IRP, irp);
        if (!irp || !start_io) return finish(0, 2);
        io_tail_call(exec, start_io, ret, esp + 12, dev, irp);
        return true;
    }

    // ---- share access (FILE_OBJECT bits; SHARE_ACCESS {OpenCount, Readers,
    // Writers, Deleters, SharedRead, SharedWrite, SharedDelete}, bytes) ----
    case 63: {  // NTSTATUS IoCheckShareAccess(ACCESS_MASK, ULONG DesiredShareAccess, PFILE_OBJECT,
                //     PSHARE_ACCESS, BOOLEAN Update)
        const uint32_t fo = arg(2), sa = arg(3);
        const uint8_t b = hle_file_access_bits(arg(0), arg(1));
        const uint8_t keep = hle_rdb(mem, fo + fobj::ACCESS_BYTE) & 0x01;   // DeletePending
        hle_wrb(mem, fo + fobj::ACCESS_BYTE, (uint8_t)(keep | b));
        if (!(b & (fobj::READ | fobj::WRITE | fobj::DEL))) return finish(0, 5);
        uint8_t s[7] = {};
        for (int i = 0; i < 7; ++i) s[i] = hle_rdb(mem, sa + i);
        const bool r = b & fobj::READ, w = b & fobj::WRITE, d = b & fobj::DEL;
        if (s[0] == 255 || (r && s[4] < s[0]) || (w && s[5] < s[0]) || (d && s[6] < s[0]) ||
            (s[1] && !(b & fobj::SH_READ)) || (s[2] && !(b & fobj::SH_WRITE)) || (s[3] && !(b & fobj::SH_DELETE)))
            return finish(0xC0000043u, 5);                    // STATUS_SHARING_VIOLATION
        if (arg(4) & 0xFF) {
            s[0]++; s[1] += r; s[2] += w; s[3] += d;
            s[4] += !!(b & fobj::SH_READ); s[5] += !!(b & fobj::SH_WRITE); s[6] += !!(b & fobj::SH_DELETE);
            for (int i = 0; i < 7; ++i) hle_wrb(mem, sa + i, s[i]);
        }
        return finish(0, 5);
    }
    case 78: {  // VOID IoRemoveShareAccess(PFILE_OBJECT, PSHARE_ACCESS)
        const uint8_t b = hle_rdb(mem, arg(0) + fobj::ACCESS_BYTE);
        const uint32_t sa = arg(1);
        if (b & (fobj::READ | fobj::WRITE | fobj::DEL)) {
            auto dec = [&](int i, bool c) { if (c) hle_wrb(mem, sa + i, (uint8_t)(hle_rdb(mem, sa + i) - 1)); };
            dec(0, true); dec(1, b & fobj::READ); dec(2, b & fobj::WRITE); dec(3, b & fobj::DEL);
            dec(4, b & fobj::SH_READ); dec(5, b & fobj::SH_WRITE); dec(6, b & fobj::SH_DELETE);
        }
        return finish(0, 2);
    }
    case 80: {  // VOID IoSetShareAccess(ULONG DesiredAccess, ULONG DesiredShareAccess, PFILE_OBJECT, PSHARE_ACCESS)
        const uint32_t fo = arg(2), sa = arg(3);
        const uint8_t b = hle_file_access_bits(arg(0), arg(1));
        hle_wrb(mem, fo + fobj::ACCESS_BYTE, (uint8_t)((hle_rdb(mem, fo + fobj::ACCESS_BYTE) & 0x01) | b));
        const bool any = b & (fobj::READ | fobj::WRITE | fobj::DEL);
        const uint8_t s[7] = {(uint8_t)any, (uint8_t)!!(b & fobj::READ), (uint8_t)!!(b & fobj::WRITE), (uint8_t)!!(b & fobj::DEL),
                              (uint8_t)!!(b & fobj::SH_READ), (uint8_t)!!(b & fobj::SH_WRITE), (uint8_t)!!(b & fobj::SH_DELETE)};
        for (int i = 0; i < 7; ++i) hle_wrb(mem, sa + i, any ? s[i] : 0);
        return finish(0, 4);
    }

    // ---- device queues ----
    case 106: { // VOID KeInitializeDeviceQueue(PKDEVICE_QUEUE)
        const uint32_t q = arg(0);
        hle_wrw(mem, q, kdq::TYPE);
        hle_wrb(mem, q + 2, (uint8_t)kdq::SIZE);
        hle_wrb(mem, q + kdq::BUSY, 0);
        mem.wr32(q + kdq::HEAD, q + kdq::HEAD);
        mem.wr32(q + kdq::HEAD + 4, q + kdq::HEAD);
        return finish(0, 1);
    }
    case 114:   // BOOLEAN KeInsertByKeyDeviceQueue(PKDEVICE_QUEUE, PKDEVICE_QUEUE_ENTRY, ULONG SortKey)
        return finish(hle_device_queue_insert(mem, arg(0), arg(1), true, arg(2)), 3);
    case 115:   // BOOLEAN KeInsertDeviceQueue(PKDEVICE_QUEUE, PKDEVICE_QUEUE_ENTRY)
        return finish(hle_device_queue_insert(mem, arg(0), arg(1), false, 0), 2);
    case 133:   // PKDEVICE_QUEUE_ENTRY KeRemoveByKeyDeviceQueue(PKDEVICE_QUEUE, ULONG SortKey)
        return finish(hle_device_queue_remove(mem, arg(0), true, arg(1)), 2);
    case 134:   // PKDEVICE_QUEUE_ENTRY KeRemoveDeviceQueue(PKDEVICE_QUEUE)
        return finish(hle_device_queue_remove(mem, arg(0), false, 0), 1);
    case 135: { // BOOLEAN KeRemoveEntryDeviceQueue(PKDEVICE_QUEUE, PKDEVICE_QUEUE_ENTRY)
        const uint32_t e = arg(1);
        if (!hle_rdb(mem, e + kdq::E_INSERTED)) return finish(0, 2);
        hle_list_remove(mem, e);
        hle_wrb(mem, e + kdq::E_INSERTED, 0);
        return finish(1, 2);
    }

    // ---- threads ----
    case 94: {  // VOID KeBoostPriorityThread(PKTHREAD, KPRIORITY Increment)
        // A thread below the real-time priorities rises to base + increment (at
        // most 15) when that is higher, with a fresh quantum (kernel test suite
        // on the retail kernel).
        const uint32_t t = hle_thread_key(exec, *heap, arg(0));
        const HlePriority p = hle_priority_of(*heap, t);
        const int base = mem.ok(arg(0) + kth::BASE_PRIORITY, 1) ? (int8_t)mem.rd8(arg(0) + kth::BASE_PRIORITY) : p.base;
        const int boosted = std::min(base + (int32_t)arg(1), 15);
        if (p.priority < 16 && boosted > p.priority) {
            hle_priority_changed(exec, *heap);
            heap->thread_abs_priority[t] = (uint32_t)boosted;
            heap->boosted_key = t;
            hle_store_thread_priority(exec, *heap, arg(0), t);
        }
        return finish(0, 2);
    }
    case 121:   // BOOLEAN KeIsExecutingDpc(): the KPRCB's DpcRoutineActive (KPCR + 0x58)
        return finish(exec.ctx.fs_base ? mem.rd32(exec.ctx.fs_base + KPCR_DPC_ROUTINE_ACTIVE) : 0, 0);
    case 130: { // KIRQL KeRaiseIrqlToSynchLevel(): to 28, the old IRQL returned (native code)
        const uint8_t old = hle_irql(exec, exec.ctx.fs_base);
        hle_set_irql(exec, exec.ctx.fs_base, 28);
        return finish(old, 0);
    }
    case 147: { // KPRIORITY KeSetPriorityProcess(PKPROCESS, KPRIORITY)
        // KPROCESS BasePriority (0x18) follows.
        const uint32_t old = heap->process_priority;
        heap->process_priority = arg(1);
        if (mem.ok(arg(0) + 0x18, 1)) mem.wr8(arg(0) + 0x18, (uint8_t)arg(1));
        return finish(old, 2);
    }
    case 148: { // KPRIORITY KeSetPriorityThread(PKTHREAD, KPRIORITY): the previous priority
        // The thread's current priority is returned: a base-10 thread's 10
        // (measured on the Complex 4627 kernel under Xermu).
        const uint32_t t = hle_thread_key(exec, *heap, arg(0));
        const uint32_t old = (uint32_t)hle_priority_of(*heap, t).priority;
        if (old != arg(1)) hle_priority_changed(exec, *heap);
        heap->thread_abs_priority[t] = arg(1);
        hle_store_thread_priority(exec, *heap, arg(0), t);
        return finish(old, 2);
    }
    // A thread's suspend count stops at MAXIMUM_SUSPEND_COUNT (0x7F).
    case 92:    // ULONG KeAlertResumeThread(PKTHREAD, PULONG PreviousSuspendCount)
    case 140:   // ULONG KeResumeThread(PKTHREAD)
    case 152: { // ULONG KeSuspendThread(PKTHREAD): the previous suspend count
        const int nargs = ordinal == 92 ? 2 : 1;
        const uint32_t h = hle_thread_of_kthread(exec, *heap, arg(0));
        if (!h) return finish(0, nargs);
        const uint32_t fs = heap->thread_fs[h];
        if (ordinal == 92) heap->alerted.insert(fs);
        uint32_t& count = heap->thread_suspend[h];
        const uint32_t prev = count;
        if (ordinal == 152 && count >= HLE_MAX_SUSPEND_COUNT) {
            // ExRaiseStatus(STATUS_SUSPEND_COUNT_EXCEEDED), as KeSuspendThread does.
            const uint32_t esp = exec.ctx.gp[GP_ESP], ret = mem.rd32(esp);
            seh_raise(exec, heap->seh_frames(exec.ctx.fs_base), 0, ST_SUSPEND_COUNT_EXCEEDED, seh::NONCONTINUABLE,
                      ret, 0, nullptr, ret, esp + 4 + 4 * nargs);
            return true;
        }
        if (ordinal == 152) ++count;
        else if (count) --count;
        if (ordinal == 92 && arg(1)) mem.wr32(arg(1), prev);
        const bool released = ordinal != 152 && prev == 1 && count == 0;
        if (released) heap->resume_handle = h;
        heap->sync_progress = true;
        finish(prev, nargs);
        if ((ordinal == 152 && fs == exec.ctx.fs_base) || released) exec.ctx.halted = true;
        return true;
    }
    case 93: {  // BOOLEAN KeAlertThread(PKTHREAD): its next alertable wait returns STATUS_ALERTED
        const uint32_t h = hle_thread_of_kthread(exec, *heap, arg(0));
        bool was = false;
        if (h) { was = !heap->alerted.insert(heap->thread_fs[h]).second; heap->sync_progress = true; }
        return finish(was, 1);
    }
    case 155: { // BOOLEAN KeTestAlertThread(KPROCESSOR_MODE): whether the caller was alerted
        // (its KTHREAD Alerted[mode], 0x2D, or an alert queued here), cleared
        const uint32_t me = exec.ctx.fs_base ? mem.rd32(exec.ctx.fs_base + xboxkrnl::kpcr::CURRENT_THREAD) : 0;
        const uint32_t flag = me + kth::ALERTED + (arg(0) & 1);
        bool alerted = heap->alerted.erase(exec.ctx.fs_base) > 0;
        if (me && mem.ok(flag, 1)) { alerted |= mem.rd8(flag) != 0; mem.wr8(flag, 0); }
        return finish(alerted ? 1 : 0, 1);
    }
    case 118: { // BOOLEAN KeInsertQueueApc(PRKAPC, PVOID SystemArgument1, PVOID SystemArgument2, KPRIORITY)
        // Xbox KAPC (KeInitializeApc): ApcMode (2), Inserted (3), Thread (4),
        // KernelRoutine (0x10), NormalRoutine (0x18), NormalContext (0x1C),
        // SystemArgument1/2 (0x20/0x24).  FALSE if it is queued already.  A
        // kernel-mode APC is queued to its thread and delivered when the
        // thread runs below APC_LEVEL: the current thread's at once, before
        // the call returns, at PASSIVE_LEVEL (the APC interrupt, as NT's
        // KeInsertQueueApc lowers the IRQL), else when it lowers it; another
        // thread's when it next runs (run_step).  A user-mode APC's normal
        // routine runs in the thread's next alertable wait (its kernel
        // routine is not called).
        const uint32_t apc = arg(0);
        if (!mem.ok(apc, 0x28) || mem.rd8(apc + 3)) return finish(0, 4);
        mem.wr32(apc + 0x20, arg(1));
        mem.wr32(apc + 0x24, arg(2));
        const uint32_t kthread = mem.rd32(apc + 0x04);
        const uint32_t me = exec.ctx.fs_base ? mem.rd32(exec.ctx.fs_base + xboxkrnl::kpcr::CURRENT_THREAD) : 0;
        uint32_t fs = 0;
        if (kthread && kthread == me) fs = exec.ctx.fs_base;
        else if (const uint32_t h = hle_thread_of_kthread(exec, *heap, kthread)) {
            auto f = heap->thread_fs.find(h);
            fs = f == heap->thread_fs.end() ? 0 : f->second;
        }
        if (!fs) return finish(0, 4);
        mem.wr8(apc + 3, 1);                                     // Inserted
        if (mem.rd8(apc + 2) != 0) {                             // user mode
            mem.wr8(apc + 3, 0);
            if (const uint32_t normal = mem.rd32(apc + 0x18))
                heap->apcs[fs].push_back({normal, mem.rd32(apc + 0x1C), arg(1), arg(2)});
            heap->sync_progress = true;
            return finish(1, 4);
        }
        heap->kernel_apcs[fs].push_back(apc);
        heap->sync_progress = true;
        finish(1, 4);
        if (fs == exec.ctx.fs_base) {
            if (hle_irql(exec, fs) < 1) hle_deliver_kernel_apc(exec, *heap);   // [ESP] = the caller's return
            else hle_set_irql_pending(exec, hle_irql_pending(exec) | 2u);
        }
        return true;
    }
    case 257:   // NTSTATUS PsSetCreateThreadNotifyRoutine(PCREATE_THREAD_NOTIFY_ROUTINE): a table
                // of 8, STATUS_INSUFFICIENT_RESOURCES when full (nboxkrnl); no removal
        if (heap->thread_notify.size() >= 8) return finish(0xC000009Au, 1);
        heap->thread_notify.push_back(arg(0));
        return finish(0, 1);
    case 256: { // NTSTATUS PsQueryStatistics(PPS_STATISTICS {Length; ThreadCount; HandleCount})
        const uint32_t p = arg(0);
        if (mem.rd32(p) != 12) return finish(X_STATUS_INVALID_PARAMETER, 1);
        mem.wr32(p + 4, (uint32_t)(heap->thread_fs.size() + heap->pending_threads.size()));
        mem.wr32(p + 8, (uint32_t)heap->objects.size());
        return finish(0, 1);
    }

    // ---- Rtl: exceptions and diagnostics ----
    case 26:    // VOID ExRaiseException(PEXCEPTION_RECORD)
        seh_rtl_raise(exec, heap->seh_frames(exec.ctx.fs_base));
        return true;
    case 27:    // VOID ExRaiseStatus(NTSTATUS)
    case 303: { // VOID RtlRaiseStatus(NTSTATUS): a noncontinuable exception with that code
        const uint32_t esp = exec.ctx.gp[GP_ESP], ret = mem.rd32(esp), status = mem.rd32(esp + 4);
        exec.ctx.gp[GP_EAX] = 0;
        seh_raise(exec, heap->seh_frames(exec.ctx.fs_base), 0, status, seh::NONCONTINUABLE, ret, 0, nullptr, ret, esp + 8);
        return true;
    }
    case 264: { // VOID RtlAssert(PVOID FailedAssertion, PVOID FileName, ULONG LineNumber, PCHAR Message)
        auto cstr = [&](uint32_t p) {
            std::string s;
            for (uint32_t q = p; mem.ok(q, 1) && mem.rd8(q) && s.size() < 256; ++q) s += (char)mem.rd8(q);
            return s;
        };
        xlog::print(xlog::Level::warning, "[hle] RtlAssert: %s (%s:%u) %s\n", cstr(arg(0)).c_str(),
                    cstr(arg(1)).c_str(), arg(2), cstr(arg(3)).c_str());
        return finish(0, 4);
    }
    case 352: { // VOID RtlRip(PVOID ApiName, PVOID Expression, PVOID Message)
        auto cstr = [&](uint32_t p) {
            std::string s;
            for (uint32_t q = p; mem.ok(q, 1) && mem.rd8(q) && s.size() < 256; ++q) s += (char)mem.rd8(q);
            return s;
        };
        xlog::print(xlog::Level::warning, "[hle] RtlRip: %s %s %s\n", cstr(arg(0)).c_str(), cstr(arg(1)).c_str(),
                    cstr(arg(2)).c_str());
        return finish(0, 3);
    }
    case 266: { // USHORT RtlCaptureStackBackTrace(ULONG FramesToSkip, ULONG FramesToCapture,
                //     PVOID* BackTrace, PULONG BackTraceHash): the frames RtlWalkFrameChain
                // gives from the same caller, from FramesToSkip on; the hash is their sum
                // (Xbox kernel test suite)
        uint32_t frames[64];
        const uint32_t skip = arg(0), want = arg(1);
        const uint32_t n = skip < 64 ? hle_walk_frames(exec, frames, (uint32_t)std::min<uint64_t>(64, (uint64_t)skip + want)) : 0;
        const uint32_t count = n > skip ? n - skip : 0;
        uint32_t hash = 0;
        for (uint32_t i = 0; i < count; ++i) {
            mem.wr32(arg(2) + 4 * i, frames[skip + i]);
            hash += frames[skip + i];
        }
        if (arg(3)) mem.wr32(arg(3), hash);
        return finish(count, 4);
    }
    case 288: { // VOID RtlGetCallersAddress(PVOID* CallersAddress, PVOID* CallersCaller), by the EBP chain
        const uint32_t ebp = exec.ctx.gp[GP_EBP];
        const uint32_t caller = mem.rd32(ebp + 4), up = mem.rd32(ebp);
        mem.wr32(arg(0), caller);
        if (arg(1)) mem.wr32(arg(1), up ? mem.rd32(up + 4) : 0);
        return finish(0, 2);
    }
    case 297: { // VOID RtlMapGenericMask(PACCESS_MASK, PGENERIC_MAPPING {Read, Write, Execute, All})
        uint32_t m = mem.rd32(arg(0));
        const uint32_t g = arg(1);
        if (m & 0x80000000u) m |= mem.rd32(g);
        if (m & 0x40000000u) m |= mem.rd32(g + 4);
        if (m & 0x20000000u) m |= mem.rd32(g + 8);
        if (m & 0x10000000u) m |= mem.rd32(g + 12);
        mem.wr32(arg(0), m & 0x0FFFFFFFu);
        return finish(0, 2);
    }

    // ---- Rtl: integers ----
    case 281: { // LARGE_INTEGER RtlExtendedIntegerMultiply(LARGE_INTEGER Multiplicand, LONG Multiplier)
        const int64_t a = (int64_t)((uint64_t)arg(0) | (uint64_t)arg(1) << 32);
        return finish64((uint64_t)(a * (int64_t)(int32_t)arg(2)), 3);
    }
    case 282: { // LARGE_INTEGER RtlExtendedLargeIntegerDivide(LARGE_INTEGER Dividend, ULONG Divisor, PULONG Remainder)
        const uint64_t a = (uint64_t)arg(0) | (uint64_t)arg(1) << 32;
        const uint32_t d = arg(2);
        if (!d) return finish64(0, 4);
        if (arg(3)) mem.wr32(arg(3), (uint32_t)(a % d));
        return finish64(a / d, 4);
    }
    case 283: { // LARGE_INTEGER RtlExtendedMagicDivide(LARGE_INTEGER Dividend, LARGE_INTEGER MagicDivisor,
                //     CCHAR ShiftCount): the high 64 bits of |Dividend| * Magic, shifted, signed back
        const int64_t a = (int64_t)((uint64_t)arg(0) | (uint64_t)arg(1) << 32);
        const uint64_t magic = (uint64_t)arg(2) | (uint64_t)arg(3) << 32;
        const uint64_t ua = a < 0 ? (uint64_t)-a : (uint64_t)a;
        const uint64_t ah = ua >> 32, al = ua & 0xFFFFFFFFu, bh = magic >> 32, bl = magic & 0xFFFFFFFFu;
        const uint64_t ahbl = ah * bl, albh = al * bh;
        uint64_t q = ah * bh + (ahbl >> 32) + (albh >> 32) +
                     (((ahbl & 0xFFFFFFFFu) + (albh & 0xFFFFFFFFu) + ((al * bl) >> 32)) >> 32);
        q >>= (arg(4) & 0x3F);
        return finish64(a < 0 ? (uint64_t)-(int64_t)q : q, 5);
    }
    case 307: { // ULONG FASTCALL RtlUlongByteSwap(ULONG (ECX))
        exec.ctx.gp[GP_EAX] = (ecx >> 24) | ((ecx >> 8) & 0xFF00u) | ((ecx << 8) & 0xFF0000u) | (ecx << 24);
        return true;
    }
    case 318:   // USHORT FASTCALL RtlUshortByteSwap(USHORT (CX))
        exec.ctx.gp[GP_EAX] = (uint16_t)(((ecx & 0xFF) << 8) | ((ecx >> 8) & 0xFF));
        return true;
    case 267: { // NTSTATUS RtlCharToInteger(PCSZ String, ULONG Base, PULONG Value)
        const uint32_t s = arg(0);
        uint32_t v = 0;
        const uint32_t st = hle_parse_integer([&](uint32_t i) { return (uint32_t)hle_rdb(mem, s + i); }, 0xFFFFu, arg(1), v);
        if (st) return finish(st, 3);
        if (!mem.ok(arg(2), 4)) return finish(0xC0000005u, 3);   // STATUS_ACCESS_VIOLATION
        mem.wr32(arg(2), v);
        return finish(0, 3);
    }
    case 309: { // NTSTATUS RtlUnicodeStringToInteger(PCUNICODE_STRING, ULONG Base, PULONG Value)
        const HleStr s = hle_read_str(mem, arg(0));
        uint32_t v = 0;
        const uint32_t st = hle_parse_integer([&](uint32_t i) { return (uint32_t)hle_rdw(mem, s.buf + 2 * i); },
                                              s.len / 2u, arg(1), v);
        if (st) return finish(st, 3);
        if (!mem.ok(arg(2), 4)) return finish(0xC0000005u, 3);
        mem.wr32(arg(2), v);
        return finish(0, 3);
    }
    case 292: { // NTSTATUS RtlIntegerToChar(ULONG Value, ULONG Base, LONG OutputLength, PSZ String)
        std::string d;
        if (!hle_integer_digits(arg(0), arg(1), d)) return finish(X_STATUS_INVALID_PARAMETER, 4);
        const uint32_t len = (uint32_t)d.size(), out_len = arg(2), str = arg(3);
        if (len > out_len) return finish(X_STATUS_BUFFER_OVERFLOW, 4);
        if (!mem.ok(str, len)) return finish(0xC0000005u, 4);
        mem.write(str, d.data(), len);
        if (len < out_len) hle_wrb(mem, str + len, 0);
        return finish(0, 4);
    }
    case 293: { // NTSTATUS RtlIntegerToUnicodeString(ULONG Value, ULONG Base, PUNICODE_STRING)
        std::string d;
        if (!hle_integer_digits(arg(0), arg(1), d)) return finish(X_STATUS_INVALID_PARAMETER, 3);
        const HleStr s = hle_read_str(mem, arg(2));
        const uint32_t bytes = (uint32_t)d.size() * 2;
        hle_set_str_len(mem, arg(2), (uint16_t)bytes);   // also on overflow (retail 4627)
        if (bytes >= s.max) return finish(X_STATUS_BUFFER_OVERFLOW, 3);
        for (uint32_t i = 0; i < d.size(); ++i) hle_wrw(mem, s.buf + 2 * i, (uint8_t)d[i]);
        hle_wrw(mem, s.buf + bytes, 0);
        return finish(0, 3);
    }
    case 285: { // VOID RtlFillMemoryUlong(PVOID Destination, SIZE_T Length, ULONG Pattern)
        const uint32_t dst = arg(0), n = arg(1) / 4, pat = arg(2);
        if (mem.ok(dst, n * 4)) for (uint32_t i = 0; i < n; ++i) mem.wr32(dst + 4 * i, pat);
        return finish(0, 3);
    }

    // ---- Rtl: characters ----
    case 296:   // CHAR RtlLowerChar(CHAR)
        return finish(hle_lower_char((uint8_t)arg(0)), 1);
    case 316:   // CHAR RtlUpperChar(CHAR)
        return finish(hle_upper_char((uint8_t)arg(0)), 1);
    case 275:   // WCHAR RtlDowncaseUnicodeChar(WCHAR)
        return finish(hle_downcase_wchar((uint16_t)arg(0)), 1);

    // ---- Rtl: counted strings ----
    case 261: { // NTSTATUS RtlAppendStringToString(PSTRING Destination, PSTRING Source)
        const HleStr d = hle_read_str(mem, arg(0)), s = hle_read_str(mem, arg(1));
        if (!s.len) return finish(0, 2);
        if (d.len + s.len > d.max) return finish(X_STATUS_BUFFER_TOO_SMALL, 2);
        mem.move(d.buf + d.len, s.buf, s.len);
        hle_set_str_len(mem, arg(0), (uint16_t)(d.len + s.len));
        return finish(0, 2);
    }
    case 262:   // NTSTATUS RtlAppendUnicodeStringToString(PUNICODE_STRING Destination, PCUNICODE_STRING Source)
    case 263: { // NTSTATUS RtlAppendUnicodeToString(PUNICODE_STRING Destination, PCWSTR Source)
        const HleStr d = hle_read_str(mem, arg(0));
        uint32_t src = 0, bytes = 0;
        if (ordinal == 262) { const HleStr s = hle_read_str(mem, arg(1)); src = s.buf; bytes = s.len; }
        else if (arg(1)) { src = arg(1); bytes = wstrlen(src) * 2; }
        if (!bytes) return finish(0, 2);
        if (d.len + bytes > d.max) return finish(X_STATUS_BUFFER_TOO_SMALL, 2);
        mem.move(d.buf + d.len, src, bytes);
        const uint32_t len = d.len + bytes;
        if (len + 2 <= d.max) hle_wrw(mem, d.buf + len, 0);
        hle_set_str_len(mem, arg(0), (uint16_t)len);
        return finish(0, 2);
    }
    case 270:   // LONG RtlCompareString(PSTRING, PSTRING, BOOLEAN CaseInsensitive)
    case 271: { // LONG RtlCompareUnicodeString(PUNICODE_STRING, PUNICODE_STRING, BOOLEAN CaseInsensitive)
        const bool wide = ordinal == 271, ci = arg(2) & 0xFF;
        const HleStr a = hle_read_str(mem, arg(0)), b = hle_read_str(mem, arg(1));
        const uint32_t unit = wide ? 2 : 1, la = a.len / unit, lb = b.len / unit;
        for (uint32_t i = 0; i < std::min(la, lb); ++i) {
            int32_t ca, cb;
            if (wide) {
                ca = hle_rdw(mem, a.buf + 2 * i); cb = hle_rdw(mem, b.buf + 2 * i);
                if (ci) { ca = hle_upcase_wchar((uint16_t)ca); cb = hle_upcase_wchar((uint16_t)cb); }
            } else {
                ca = hle_rdb(mem, a.buf + i); cb = hle_rdb(mem, b.buf + i);
                if (ci) { ca = hle_upper_char((uint8_t)ca); cb = hle_upper_char((uint8_t)cb); }
            }
            if (ca != cb) return finish((uint32_t)(ca - cb), 3);
        }
        // Equal up to the shorter: the difference of the lengths in bytes
        // (Unicode too, as the Xbox kernel test suite's console results show).
        return finish((uint32_t)((int32_t)a.len - (int32_t)b.len), 3);
    }
    case 280: { // BOOLEAN RtlEqualUnicodeString(PCUNICODE_STRING, PCUNICODE_STRING, BOOLEAN CaseInsensitive)
        const bool ci = arg(2) & 0xFF;
        const HleStr a = hle_read_str(mem, arg(0)), b = hle_read_str(mem, arg(1));
        if (a.len != b.len) return finish(0, 3);
        for (uint32_t i = 0; i < a.len / 2u; ++i) {
            uint16_t ca = hle_rdw(mem, a.buf + 2 * i), cb = hle_rdw(mem, b.buf + 2 * i);
            if (ci) { ca = hle_upcase_wchar(ca); cb = hle_upcase_wchar(cb); }
            if (ca != cb) return finish(0, 3);
        }
        return finish(1, 3);
    }
    case 272:   // VOID RtlCopyString(PSTRING Destination, PSTRING Source)
    case 317: { // VOID RtlUpperString(PSTRING Destination, PSTRING Source)
        const HleStr d = hle_read_str(mem, arg(0));
        if (ordinal == 272 && !arg(1)) { hle_set_str_len(mem, arg(0), 0); return finish(0, 2); }
        const HleStr s = hle_read_str(mem, arg(1));
        const uint16_t n = std::min(s.len, d.max);
        for (uint32_t i = 0; i < n; ++i) {
            const uint8_t c = hle_rdb(mem, s.buf + i);
            hle_wrb(mem, d.buf + i, ordinal == 317 ? hle_upper_char(c) : c);
        }
        hle_set_str_len(mem, arg(0), n);
        return finish(0, 2);
    }
    case 276:   // NTSTATUS RtlDowncaseUnicodeString(PUNICODE_STRING Dest, PCUNICODE_STRING Src, BOOLEAN Allocate)
        return finish(map_unicode(arg(0), arg(1), arg(2) & 0xFF, hle_downcase_wchar), 3);
    case 314:   // NTSTATUS RtlUpcaseUnicodeString(PUNICODE_STRING Dest, PCUNICODE_STRING Src, BOOLEAN Allocate)
        return finish(map_unicode(arg(0), arg(1), arg(2) & 0xFF, hle_upcase_wchar), 3);
    case 299: { // NTSTATUS RtlMultiByteToUnicodeN(PWSTR UnicodeString, ULONG MaxBytesInUnicodeString,
                //     PULONG BytesInUnicodeString, PCHAR MultiByteString, ULONG BytesInMultiByteString)
        const uint32_t n = std::min(arg(1) / 2, arg(4));
        for (uint32_t i = 0; i < n; ++i) hle_wrw(mem, arg(0) + 2 * i, hle_rdb(mem, arg(3) + i));
        if (arg(2)) mem.wr32(arg(2), n * 2);
        return finish(0, 5);
    }
    case 300:   // NTSTATUS RtlMultiByteToUnicodeSize(PULONG BytesInUnicodeString, PCHAR, ULONG BytesInMultiByteString)
        mem.wr32(arg(0), arg(2) * 2);
        return finish(0, 3);
    case 310:   // NTSTATUS RtlUnicodeToMultiByteN(PCHAR MultiByteString, ULONG MaxBytesInMultiByteString,
                //     PULONG BytesInMultiByteString, PWSTR UnicodeString, ULONG BytesInUnicodeString)
    case 315: { // NTSTATUS RtlUpcaseUnicodeToMultiByteN(same)
        const uint32_t n = std::min(arg(1), arg(4) / 2);
        for (uint32_t i = 0; i < n; ++i) {
            uint16_t c = hle_rdw(mem, arg(3) + 2 * i);
            if (ordinal == 315) c = hle_upcase_wchar(c);
            hle_wrb(mem, arg(0) + i, c < 0x100 ? (uint8_t)c : (uint8_t)'?');
        }
        if (arg(2)) mem.wr32(arg(2), n);
        return finish(0, 5);
    }
    case 311:   // NTSTATUS RtlUnicodeToMultiByteSize(PULONG BytesInMultiByteString, PWSTR, ULONG BytesInUnicodeString)
        mem.wr32(arg(0), arg(2) / 2);
        return finish(0, 3);

    // ---- Rtl: formatted output (cdecl: the caller pops) ----
    case 361:   // INT RtlSnprintf(PCHAR Buffer, SIZE_T Count, PCHAR Format, ...)
    case 362:   // INT RtlSprintf(PCHAR Buffer, PCHAR Format, ...)
    case 363:   // INT RtlVsnprintf(PCHAR Buffer, SIZE_T Count, PCHAR Format, va_list)
    case 364: { // INT RtlVsprintf(PCHAR Buffer, PCHAR Format, va_list)
        // _snprintf semantics: a result that fits gets its terminator; one
        // that fills the buffer exactly gets none; a longer one is cut and -1
        // returned.
        const bool counted = ordinal == 361 || ordinal == 363, va = ordinal >= 363;
        const uint32_t esp = exec.ctx.gp[GP_ESP], buf = arg(0);
        const uint32_t count = counted ? arg(1) : 0xFFFFFFFFu;
        const int fmt_i = counted ? 2 : 1;
        const uint32_t args = va ? arg(fmt_i + 1) : esp + 4 + 4 * (fmt_i + 1);
        const std::string s = hle_format_at(exec, arg(fmt_i), args);
        const uint32_t len = (uint32_t)s.size();
        int32_t ret = (int32_t)len;
        uint32_t n = len;
        if (len > count) { n = count; ret = -1; }
        if (n && mem.ok(buf, n)) mem.write(buf, s.data(), n);
        if (len < count) hle_wrb(mem, buf + len, 0);
        exec.ctx.gp[GP_EAX] = (uint32_t)ret;
        return true;
    }

    // ---- port buffers: (PUCHAR/PUSHORT/PULONG Port, Buffer, ULONG Count) ----
    case 329: case 330: case 331:   // READ_PORT_BUFFER_UCHAR / USHORT / ULONG
    case 332: case 333: case 334: { // WRITE_PORT_BUFFER_UCHAR / USHORT / ULONG
        const bool write = ordinal >= 332;
        const unsigned size = 1u << ((ordinal - (write ? 332 : 329)));
        const uint16_t port = (uint16_t)arg(0);
        const uint32_t buf = arg(1), count = arg(2);
        if (mem.ok(buf, count * size)) {
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t p = buf + i * size;
                if (write) { uint32_t v = 0; mem.read(p, &v, size); exec.io_write(port, v, size); }
                else { const uint32_t v = exec.io_read(port, size); mem.write(p, &v, size); }
            }
        }
        return finish(0, 3);
    }

    // ---- Xc public keys: {"RSA1", ULONG cbKey (modulus bytes + 8), ULONG Bits,
    // ULONG MaxBytes, ULONG PublicExponent, BYTE Modulus[cbKey]}, little endian ----
    case 343:   // ULONG XcPKGetKeyLen(PUCHAR PublicKey): the blob's length field (offset 4) as it
                // is, which a console reads back even when bogus (Xbox kernel test suite)
        return finish(mem.rd32(arg(0) + 4), 1);
    case 341: { // ULONG XcPKEncPublic(PUCHAR PublicKey, PUCHAR Input, PUCHAR Output): Input^e mod n
        // over the key's modulus buffer, bit length / 8 + 8 bytes (264 for
        // 2048 bits): the 8 bytes past the bit length are the modulus's top
        // digits and the output is that long too.  This reproduces a
        // console's results in the Xbox kernel test suite (as oxkrnl's).
        const uint32_t k = arg(0);
        const uint32_t bits = mem.rd32(k + 8), n = bits / 32 + 2, bytes = n * 4;
        if (mem.rd32(k) != 0x31415352u || !bits || bits % 32 || n > 130 || !mem.ok(k + 20, bytes) ||
            !mem.ok(arg(1), bytes) || !mem.ok(arg(2), bytes))
            return finish(0, 3);
        std::vector<uint32_t> mod(n), in(n), e(n, 0), out(n);
        mem.read(k + 20, mod.data(), bytes);
        mem.read(arg(1), in.data(), bytes);
        e[0] = mem.rd32(k + 16);
        const bool ok = xc_bn::modexp(out.data(), in.data(), e.data(), mod.data(), n);
        if (ok) mem.write(arg(2), out.data(), bytes);
        return finish(ok, 3);
    }
    case 342: { // ULONG XcPKDecPrivate(PUCHAR PrivateKey, PUCHAR Input, PUCHAR Output): Input^d mod n
        // for an "RSA2" private key blob laid out as CryptoAPI's: the public part
        // ({magic, cbKey, Bits, MaxBytes, PublicExponent}), the modulus (cbKey bytes),
        // the two primes, the two CRT exponents and the coefficient (cbKey / 2 each),
        // then d (cbKey bytes); 0 (output untouched) for another magic.  A console
        // accepts the Xbox kernel test suite's key (returns 1); which arithmetic it
        // uses is untested.
        const uint32_t k = arg(0);
        const uint32_t blob = mem.rd32(k + 4), bits = mem.rd32(k + 8), bytes = bits / 8, n = bytes / 4;
        const uint32_t d_off = 20 + blob + 5 * (blob / 2);
        if (mem.rd32(k) != 0x32415352u || !n || bits % 32 || n > 128 || blob < bytes || !mem.ok(k + 20, bytes) ||
            !mem.ok(k + d_off, bytes) || !mem.ok(arg(1), bytes) || !mem.ok(arg(2), bytes))
            return finish(0, 3);
        std::vector<uint32_t> mod(n), in(n), d(n), out(n);
        mem.read(k + 20, mod.data(), bytes);
        mem.read(arg(1), in.data(), bytes);
        mem.read(k + d_off, d.data(), bytes);
        const bool ok = xc_bn::modexp(out.data(), in.data(), d.data(), mod.data(), n);
        if (ok) mem.write(arg(2), out.data(), bytes);
        return finish(ok, 3);
    }
    case 345: { // ULONG XcModExp(LPDWORD A, LPDWORD B, LPDWORD C, LPDWORD D, ULONG N): A = B^C mod D, N dwords
        const uint32_t n = arg(4), bytes = n * 4;
        if (!n || n > 256 || !mem.ok(arg(0), bytes) || !mem.ok(arg(1), bytes) || !mem.ok(arg(2), bytes) ||
            !mem.ok(arg(3), bytes))
            return finish(0, 5);
        std::vector<uint32_t> a(n), b(n), c(n), d(n);
        mem.read(arg(1), b.data(), bytes);
        mem.read(arg(2), c.data(), bytes);
        mem.read(arg(3), d.data(), bytes);
        const bool ok = xc_bn::modexp(a.data(), b.data(), c.data(), d.data(), n);
        if (ok) mem.write(arg(0), a.data(), bytes);
        return finish(ok, 5);
    }
    case 350:   // ULONG XcCryptService(ULONG Operation, PVOID Arguments)
        return finish(0, 2);
    case 351: { // VOID XcUpdateCrypto(PCRYPTO_VECTOR NewVector, PCRYPTO_VECTOR ROMVector)
        // CRYPTO_VECTOR: the 16 functions XcSHAInit (335) .. XcCryptService
        // (350) in ordinal order.  The title's non-null ones replace the
        // kernel's (default_hle_handler jumps to them); ROMVector gets the
        // kernel's own.
        const uint32_t nv = arg(0), rv = arg(1);
        for (uint32_t i = 0; i < 16; ++i) {
            const uint32_t f = mem.rd32(nv + 4 * i);
            if (f) heap->crypto_override[i] = f == hle_stub_addr(335 + i) ? 0 : f;
            if (rv) mem.wr32(rv + 4 * i, hle_stub_addr(335 + i));
        }
        return finish(0, 2);
    }

    // ---- profiling, IRT and debug memory (absent on retail kernels) ----
    case 367: case 368: case 369:   // UnknownAPI367..369
    case 371:   // ULONG XProfpGetData()
    case 372:   // VOID IrtClientInitFast()
    case 373:   // VOID IrtSweep()
    case 376:   // PFN_COUNT MmDbgQueryAvailablePages()
        return finish(0, 0);
    case 370:   // NTSTATUS XProfpControl(ULONG Action, ULONG Param)
        return finish(X_STATUS_NOT_IMPLEMENTED, 2);
    case 374:   // PVOID MmDbgAllocateMemory(SIZE_T NumberOfBytes, ULONG Protect): no debug memory
    case 375:   // ULONG MmDbgFreeMemory(PVOID BaseAddress, SIZE_T NumberOfBytes)
    case 377:   // VOID MmDbgReleaseAddress(PVOID VirtualAddress, PHARDWARE_PTE Opaque)
        return finish(0, 2);
    case 378:   // PVOID MmDbgWriteCheck(PVOID VirtualAddress, PHARDWARE_PTE Opaque): writable as it is
        return finish(mem.ok(arg(0), 1) ? arg(0) : 0, 2);

    default:
        return false;
    }
}

} // namespace xbe
