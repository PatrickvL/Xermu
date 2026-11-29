// test_hle_objects.cpp — HLE kernel calls on handles and objects
// (src/xbox/hle/hle_kernel.hpp), made through default_hle_handler as a title
// makes them: stdcall arguments on the guest stack, the status in EAX.
// Covers NtClose, NtDuplicateObject (file, dispatcher and thread handles,
// DUPLICATE_CLOSE_SOURCE, NtCurrentThread()), ObReferenceObjectByHandle,
// mutant ownership, NtSignalAndWaitForSingleObjectEx, IoCreateFile and
// symbolic link objects.
#include "xbox/xbox.hpp"
#include "xbox/hle/hle_kernel.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace fsys = std::filesystem;
using namespace xbe;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

constexpr uint32_t STATUS_SUCCESS = 0, STATUS_INVALID_HANDLE = 0xC0000008u;
constexpr uint32_t RAM_SIZE = 0x02000000u, STACK = 0x00080000u, SCRATCH = 0x00090000u;
constexpr uint32_t RET_ADDR = 0x00012345u, FS_BASE = 0x00070000u;

struct Kernel {
    std::vector<uint8_t> ram = std::vector<uint8_t>(RAM_SIZE);
    Executor exec;
    XbeHeap heap;
    uint32_t pops = 0;   // dwords the last call popped

    Kernel() {
        exec.ram = exec.phys = ram.data();
        exec.ram_size = RAM_SIZE;
        exec.ctx.fs_base = FS_BASE;
        heap.reset(0x00100000u);
        heap.set_ram(RAM_SIZE, 0);
    }
    ~Kernel() { exec.ram = exec.phys = nullptr; }

    uint32_t rd32(uint32_t a) const { uint32_t v; memcpy(&v, ram.data() + a, 4); return v; }
    void wr32(uint32_t a, uint32_t v) { memcpy(ram.data() + a, &v, 4); }

    // Call kernel export `ordinal` with stdcall arguments; returns EAX.
    uint32_t call(uint32_t ordinal, std::initializer_list<uint32_t> args) {
        uint32_t esp = STACK;
        wr32(esp, RET_ADDR);
        uint32_t i = 0;
        for (uint32_t a : args) wr32(esp + 4 + 4 * i++, a);
        exec.ctx.gp[GP_ESP] = esp;
        exec.ctx.gp[GP_EAX] = 0xDEADBEEFu;
        default_hle_handler(exec, ordinal, &heap);
        pops = (exec.ctx.gp[GP_ESP] - esp) / 4;
        CHECK(rd32(exec.ctx.gp[GP_ESP]) == RET_ADDR);   // the return address moved up
        return exec.ctx.gp[GP_EAX];
    }
};

// OBJECT_ATTRIBUTES {Root, ObjectName, Attributes} for `name`, in scratch memory.
static uint32_t object_attributes(Kernel& k, const char* name) {
    const uint32_t str = SCRATCH + 0x100, buf = SCRATCH + 0x120, oa = SCRATCH + 0x1A0;
    const uint32_t len = (uint32_t)strlen(name);
    memcpy(k.ram.data() + buf, name, len);
    k.wr32(str, len | (len + 1) << 16);                  // OBJECT_STRING {Length, MaximumLength, Buffer}
    k.wr32(str + 4, buf);
    k.wr32(oa, 0); k.wr32(oa + 4, str); k.wr32(oa + 8, 0x40);
    return oa;
}

// A file opened on the title media (\Device\CdRom0).
static uint32_t open_media_file(Kernel& k) {
    const uint32_t oa = object_attributes(k, "\\Device\\CdRom0\\file.bin");
    const uint32_t handle_out = SCRATCH, iosb = SCRATCH + 8;
    uint32_t st = k.call(ORD_NtCreateFile, {handle_out, 0x80000000u, oa, iosb, 0, 0, 1, 1 /*FILE_OPEN*/, 0});
    CHECK(st == STATUS_SUCCESS && k.pops == 9);
    return k.rd32(handle_out);
}

static void test_io_create_file(Kernel& k) {
    printf("=== IoCreateFile ===\n");
    const uint32_t out = SCRATCH, iosb = SCRATCH + 8, buf = SCRATCH + 0x200;
    // IoCreateFile opens the file like NtCreateFile, with one more argument.
    uint32_t oa = object_attributes(k, "\\Device\\CdRom0\\file.bin");
    CHECK(k.call(ORD_IoCreateFile, {out, 0x80000000u, oa, iosb, 0, 0, 1, 1 /*FILE_OPEN*/, 0, 0}) == STATUS_SUCCESS);
    CHECK(k.pops == 10 && k.rd32(iosb) == STATUS_SUCCESS && k.rd32(iosb + 4) == 1 /*FILE_OPENED*/);
    const uint32_t h = k.rd32(out);
    CHECK(k.heap.fs.is_file_handle(h));
    const uint32_t off = SCRATCH + 0x10;
    k.wr32(off, 2); k.wr32(off + 4, 0);
    CHECK(k.call(ORD_NtReadFile, {h, 0, 0, 0, iosb, buf, 4, off}) == STATUS_SUCCESS && k.pops == 8);
    CHECK(memcmp(k.ram.data() + buf, "2345", 4) == 0 && k.rd32(iosb + 4) == 4);
    CHECK(k.call(ORD_NtClose, {h}) == STATUS_SUCCESS);
    oa = object_attributes(k, "\\Device\\CdRom0\\missing.bin");
    CHECK(k.call(ORD_IoCreateFile, {out, 0x80000000u, oa, iosb, 0, 0, 1, 1, 0, 0}) == 0xC0000034u);  // NAME_NOT_FOUND
    CHECK(k.pops == 10 && k.rd32(out) == 0);
}

static void test_close_and_duplicate_events(Kernel& k) {
    printf("=== events: NtClose, NtDuplicateObject ===\n");
    const uint32_t out = SCRATCH, prev = SCRATCH + 4;
    CHECK(k.call(ORD_NtCreateEvent, {out, 0, 1 /*SynchronizationEvent*/, 0}) == STATUS_SUCCESS && k.pops == 4);
    const uint32_t ev = k.rd32(out);
    CHECK(k.call(ORD_NtDuplicateObject, {ev, out, 0}) == STATUS_SUCCESS && k.pops == 3);
    const uint32_t dup = k.rd32(out);
    CHECK(dup != ev && dup != 0);
    // One object: setting it through the copy signals the source.
    CHECK(k.call(ORD_NtSetEvent, {dup, prev}) == STATUS_SUCCESS);
    CHECK(k.call(ORD_NtWaitForSingleObject, {ev, 0, 0}) == 0 && k.pops == 3);
    // Closing the source leaves the copy usable; a closed handle is invalid.
    CHECK(k.call(ORD_NtClose, {ev}) == STATUS_SUCCESS && k.pops == 1);
    CHECK(k.call(ORD_NtSetEvent, {ev, prev}) == STATUS_INVALID_HANDLE);
    CHECK(k.call(ORD_NtSetEvent, {dup, prev}) == STATUS_SUCCESS);
    // DUPLICATE_CLOSE_SOURCE.
    CHECK(k.call(ORD_NtDuplicateObject, {dup, out, 1}) == STATUS_SUCCESS);
    const uint32_t moved = k.rd32(out);
    CHECK(moved != dup);
    CHECK(k.call(ORD_NtClearEvent, {dup}) == STATUS_INVALID_HANDLE);
    CHECK(k.call(ORD_NtClearEvent, {moved}) == STATUS_SUCCESS);
    // Handles not tracked (NtCurrentProcess()) are copied as they are.
    CHECK(k.call(ORD_NtDuplicateObject, {XbeHeap::CURRENT_PROCESS, out, 2}) == STATUS_SUCCESS);
    CHECK(k.rd32(out) == XbeHeap::CURRENT_PROCESS);
}

static void test_file_handles(Kernel& k) {
    printf("=== file handles: duplicate, close, ObReferenceObjectByHandle ===\n");
    const uint32_t h = open_media_file(k), out = SCRATCH + 0x20;
    CHECK(k.call(ORD_NtDuplicateObject, {h, out, 0}) == STATUS_SUCCESS);
    const uint32_t dup = k.rd32(out);
    CHECK(dup != h && k.heap.fs.is_file_handle(dup));
    // One FILE_OBJECT per handle, however often it is referenced.
    CHECK(k.call(ORD_ObReferenceObjectByHandle, {h, 0, out}) == STATUS_SUCCESS && k.pops == 3);
    const uint32_t fo = k.rd32(out);
    CHECK(fo != 0 && k.heap.file_handle_of(fo) == h);
    CHECK(k.call(ORD_ObReferenceObjectByHandle, {h, 0, out}) == STATUS_SUCCESS);
    CHECK(k.rd32(out) == fo);
    CHECK(k.call(ORD_NtClose, {h}) == STATUS_SUCCESS);
    CHECK(!k.heap.fs.is_file_handle(h) && k.heap.fs.is_file_handle(dup));
    CHECK(k.call(ORD_NtClose, {dup}) == STATUS_SUCCESS);
    // Handles that name nothing are invalid.
    CHECK(k.call(ORD_ObReferenceObjectByHandle, {0x4321, 0, out}) == STATUS_INVALID_HANDLE);
    CHECK(k.rd32(out) == 0);
}

static void test_thread_handles(Kernel& k) {
    printf("=== thread handles: duplicates, NtCurrentThread(), exit signal ===\n");
    const uint32_t out = SCRATCH + 0x40, prev = SCRATCH + 0x44;
    // PsCreateSystemThreadEx(Handle, ExtSize, StackSize, TlsSize, ThreadId,
    //     StartRoutine, StartContext, CreateSuspended, Debugger, SystemRoutine)
    CHECK(k.call(ORD_PsCreateSystemThreadEx, {out, 0, 0x4000, 0, 0, 0x11000, 0, 1, 0, 0}) == STATUS_SUCCESS);
    const uint32_t th = k.rd32(out);
    CHECK(k.heap.thread_suspend[th] == 1);
    // Resuming through a duplicate resumes the thread.
    CHECK(k.call(ORD_NtDuplicateObject, {th, out, 2}) == STATUS_SUCCESS);
    const uint32_t dup = k.rd32(out);
    CHECK(dup != th);
    CHECK(k.call(ORD_NtResumeThread, {dup, prev}) == STATUS_SUCCESS && k.pops == 2);
    CHECK(k.rd32(prev) == 1 && k.heap.thread_suspend[th] == 0);
    // The thread runs on FS_BASE: NtCurrentThread() duplicates to a real
    // handle to it, and references give its object.
    k.heap.thread_fs[th] = FS_BASE;
    CHECK(k.call(ORD_NtDuplicateObject, {XbeHeap::CURRENT_THREAD, out, 2}) == STATUS_SUCCESS);
    const uint32_t cur = k.rd32(out);
    CHECK(cur != XbeHeap::CURRENT_THREAD && cur != th);
    CHECK(k.call(ORD_ObReferenceObjectByHandle, {XbeHeap::CURRENT_THREAD, 0, out}) == STATUS_SUCCESS);
    const uint32_t obj = k.rd32(out);
    CHECK(obj == k.heap.objects[th] && obj == k.heap.objects[cur]);
    // Closing the thread's own handle: the thread still signals its object
    // when it exits, seen through the duplicate.
    CHECK(k.call(ORD_NtClose, {th}) == STATUS_SUCCESS);
    k.heap.signal_thread_object(k.ram.data(), th);
    CHECK(k.rd32(obj + 4) == 1);
    CHECK(k.call(ORD_NtWaitForSingleObject, {dup, 0, 0}) == 0);
}

static void test_mutants_and_signal_and_wait(Kernel& k) {
    printf("=== NtReleaseMutant ownership, NtSignalAndWaitForSingleObjectEx ===\n");
    constexpr uint32_t MUTANT_NOT_OWNED = 0xC0000046u, KTHREAD_A = 0x00071000u, KTHREAD_B = 0x00072000u;
    const uint32_t out = SCRATCH + 0x60, prev = SCRATCH + 0x64;
    k.wr32(FS_BASE + 0x28, KTHREAD_A);                     // the current thread
    CHECK(k.call(ORD_NtCreateMutant, {out, 0, 1 /*InitialOwner*/}) == STATUS_SUCCESS && k.pops == 3);
    const uint32_t mu = k.rd32(out);
    k.wr32(FS_BASE + 0x28, KTHREAD_B);                     // another thread may not release it
    CHECK(k.call(ORD_NtReleaseMutant, {mu, prev}) == MUTANT_NOT_OWNED && k.pops == 2);
    k.wr32(FS_BASE + 0x28, KTHREAD_A);
    CHECK(k.call(ORD_NtReleaseMutant, {mu, prev}) == STATUS_SUCCESS && k.rd32(prev) == 0);
    CHECK(k.call(ORD_NtReleaseMutant, {mu, prev}) == MUTANT_NOT_OWNED);  // free now

    // Signal an event and wait on a semaphore that is not available: the
    // event is set once, the wait retries (the stub re-executes) until the
    // semaphore is released.
    CHECK(k.call(ORD_NtCreateEvent, {out, 0, 0 /*NotificationEvent*/, 0}) == STATUS_SUCCESS);
    const uint32_t ev = k.rd32(out);
    CHECK(k.call(ORD_NtCreateSemaphore, {out, 0, 0, 1}) == STATUS_SUCCESS && k.pops == 4);
    const uint32_t sem = k.rd32(out);
    const uint32_t ev_obj = k.heap.objects[ev], sem_obj = k.heap.objects[sem];
    k.exec.ctx.eip = 0x80011100u;
    k.exec.ctx.halted = false;
    k.call(ORD_NtSignalAndWaitForSingleObjectEx, {ev, sem, 1, 0, 0});
    CHECK(k.rd32(ev_obj + 4) == 1);                        // signaled
    CHECK(k.exec.ctx.eip == 0x80011100u - 7 && k.exec.ctx.halted);  // retrying
    k.wr32(ev_obj + 4, 0);                                 // someone consumed the event
    k.exec.ctx.eip = 0x80011100u;
    k.call(ORD_NtSignalAndWaitForSingleObjectEx, {ev, sem, 1, 0, 0});
    CHECK(k.rd32(ev_obj + 4) == 0);                        // not signaled again
    k.wr32(sem_obj + 4, 1);                                // the semaphore is released
    k.exec.ctx.eip = 0x80011100u;
    CHECK(k.call(ORD_NtSignalAndWaitForSingleObjectEx, {ev, sem, 1, 0, 0}) == STATUS_SUCCESS && k.pops == 5);
    CHECK(k.rd32(sem_obj + 4) == 0 && k.heap.signal_and_wait.empty());
    // A semaphore at its limit cannot be signaled.
    k.wr32(sem_obj + 4, 1);
    CHECK(k.call(ORD_NtSignalAndWaitForSingleObjectEx, {sem, ev, 1, 0, 0}) == 0xC0000047u);
    CHECK(k.call(ORD_NtSignalAndWaitForSingleObjectEx, {0x4321, ev, 1, 0, 0}) == STATUS_INVALID_HANDLE);
}

static void test_symbolic_links(Kernel& k) {
    printf("=== NtOpenSymbolicLinkObject, NtQuerySymbolicLinkObject ===\n");
    // IoCreateSymbolicLink(POBJECT_STRING Link, POBJECT_STRING Device), as XAPI makes D:.
    const uint32_t link = SCRATCH + 0x300, dev = SCRATCH + 0x308, lbuf = SCRATCH + 0x310, dbuf = SCRATCH + 0x320;
    memcpy(k.ram.data() + lbuf, "\\??\\D:", 6);
    memcpy(k.ram.data() + dbuf, "\\Device\\CdRom0", 14);
    k.wr32(link, 6 | 7 << 16); k.wr32(link + 4, lbuf);
    k.wr32(dev, 14 | 15 << 16); k.wr32(dev + 4, dbuf);
    CHECK(k.call(ORD_IoCreateSymbolicLink, {link, dev}) == STATUS_SUCCESS && k.pops == 2);

    const uint32_t out = SCRATCH, target = SCRATCH + 0x340, tbuf = SCRATCH + 0x350, ret_len = SCRATCH + 0x348;
    uint32_t oa = object_attributes(k, "\\??\\d:");          // names ignore case
    CHECK(k.call(ORD_NtOpenSymbolicLinkObject, {out, oa}) == STATUS_SUCCESS && k.pops == 2);
    const uint32_t h = k.rd32(out);
    k.wr32(target, 0 | 64 << 16); k.wr32(target + 4, tbuf);    // empty, 64 bytes of room
    CHECK(k.call(ORD_NtQuerySymbolicLinkObject, {h, target, ret_len}) == STATUS_SUCCESS && k.pops == 3);
    CHECK((k.rd32(target) & 0xFFFF) == 14 && memcmp(k.ram.data() + tbuf, "\\Device\\CdRom0", 14) == 0);
    CHECK(k.rd32(ret_len) == 15);
    k.wr32(target, 0 | 8 << 16);                                 // too small
    CHECK(k.call(ORD_NtQuerySymbolicLinkObject, {h, target, ret_len}) == 0xC0000023u);
    CHECK(k.rd32(ret_len) == 15);
    CHECK(k.call(ORD_NtClose, {h}) == STATUS_SUCCESS);
    CHECK(k.call(ORD_NtQuerySymbolicLinkObject, {h, target, 0}) == STATUS_INVALID_HANDLE);
    oa = object_attributes(k, "\\??\\Q:");
    CHECK(k.call(ORD_NtOpenSymbolicLinkObject, {out, oa}) == 0xC0000034u && k.rd32(out) == 0);
}

int main() {
    const fsys::path root = fsys::temp_directory_path() / ("xermu_hle_objects_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fsys::remove_all(root);
    fsys::create_directories(root / "dvd");
    std::ofstream(root / "dvd" / "file.bin", std::ios::binary) << "0123456789";
    {
        auto kp = std::make_unique<Kernel>();   // Executor is too large for the stack
        Kernel& k = *kp;
        k.heap.fs.configure((root / "dvd").string(), (root / "hdd").string());
        test_close_and_duplicate_events(k);
        test_file_handles(k);
        test_io_create_file(k);
        test_symbolic_links(k);
        test_thread_handles(k);
        test_mutants_and_signal_and_wait(k);
    }
    fsys::remove_all(root);
    printf("test_hle_objects: %s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
