#pragma once
// ---------------------------------------------------------------------------
// hle_io.hpp — the I/O manager's driver interface for the HLE kernel:
// IofCallDriver, IofCompleteRequest, IoStartPacket, IoStartNextPacket,
// IoMarkIrpMustComplete, IoBuildSynchronousFsdRequest,
// IoSynchronousFsdRequest and IoSynchronousDeviceIoControlRequest, over the
// title's own drivers (XAPI's memory unit driver and the like: device
// objects from IoCreateDevice, their DRIVER_OBJECT dispatch routines).
// After nboxkrnl's io/io.cpp and NT's device queues.
//
// Guest structures (Xbox layouts):
//   DEVICE_OBJECT  Type, Size, ReferenceCount, DriverObject (0x08),
//                  MountedOrSelfDevice, CurrentIrp (0x10), Flags,
//                  DeviceExtension (0x18), DeviceType (0x1C), StartIoFlags,
//                  StackSize (0x1E), DeletePending, SectorSize,
//                  AlignmentRequirement, DeviceQueue (0x28: KDEVICE_QUEUE
//                  {Type, Size, Busy (0x2B), DeviceListHead (0x2C)}),
//                  DeviceLock (0x34, KEVENT), StartIoKey (0x44); 0x48 bytes
//   DRIVER_OBJECT  DriverStartIo, DriverDeleteDevice, DriverDismountVolume,
//                  MajorFunction[] (0x0C)
//   IRP            Type, Size, Flags (0x04), ThreadListEntry, IoStatus (0x10),
//                  StackCount (0x18), CurrentLocation (0x19),
//                  PendingReturned (0x1A), Cancel, UserIosb (0x1C),
//                  UserEvent (0x20), Overlay (0x28: a union with a
//                  LARGE_INTEGER, so 8-aligned), UserBuffer (0x30),
//                  SegmentArray, LockedBufferLength, Tail.Overlay:
//                  DeviceQueueEntry (0x3C: {ListEntry, SortKey (0x44),
//                  Inserted (0x48)}), Thread (0x50), ListEntry,
//                  CurrentStackLocation (0x5C), OriginalFileObject; 0x68
//                  bytes, then StackCount IO_STACK_LOCATIONs
//   IO_STACK_LOCATION  MajorFunction, MinorFunction, Flags, Control,
//                  Parameters (0x04, 16 bytes), DeviceObject (0x14),
//                  FileObject (0x18), CompletionRoutine (0x1C), Context
//                  (0x20); 0x24 bytes
//
// Driver routines are stdcall; the kernel calls them with an HLE return stub
// as their return address where it has more to do afterwards (completion
// routines, the synchronous requests), else as a tail call.
//
// Included by hle_kernel.hpp after XbeHeap.
// ---------------------------------------------------------------------------

namespace xbe {

namespace io {
constexpr uint32_t X_DEV_DRIVER = 0x08, X_DEV_CURRENT_IRP = 0x10, X_DEV_FLAGS = 0x14, X_DEV_EXTENSION = 0x18,
                   X_DEV_TYPE = 0x1C, X_DEV_STACK_SIZE = 0x1E, X_DEV_QUEUE = 0x28, X_DEV_QUEUE_BUSY = 0x2B,
                   X_DEV_QUEUE_HEAD = 0x2C, X_DEV_LOCK = 0x34, X_DEV_SIZE = 0x48;
constexpr uint32_t X_DRV_START_IO = 0x00, X_DRV_DELETE_DEVICE = 0x04, X_DRV_MAJOR = 0x0C;
constexpr uint32_t X_IRP_FLAGS = 0x04, X_IRP_THREAD_LIST = 0x08, X_IRP_STATUS = 0x10, X_IRP_INFORMATION = 0x14,
                   X_IRP_STACK_COUNT = 0x18, X_IRP_CURRENT_LOCATION = 0x19, X_IRP_PENDING_RETURNED = 0x1A,
                   X_IRP_USER_IOSB = 0x1C, X_IRP_USER_EVENT = 0x20, X_IRP_USER_BUFFER = 0x30,
                   X_IRP_QUEUE_ENTRY = 0x3C, X_IRP_SORT_KEY = 0x44, X_IRP_INSERTED = 0x48, X_IRP_THREAD = 0x50,
                   X_IRP_CURRENT_STACK = 0x5C, X_IRP_SIZE = 0x68;
constexpr uint32_t X_SL_MAJOR = 0x00, X_SL_CONTROL = 0x03, X_SL_PARAMS = 0x04, X_SL_DEVICE = 0x14,
                   X_SL_FILE = 0x18, X_SL_COMPLETION = 0x1C, X_SL_CONTEXT = 0x20, X_SL_SIZE = 0x24;
constexpr uint8_t  X_SL_PENDING_RETURNED = 0x01, X_SL_MUST_COMPLETE = 0x02, X_SL_INVOKE_ON_SUCCESS = 0x40,
                   X_SL_INVOKE_ON_ERROR = 0x80;
constexpr uint32_t X_IRP_CLOSE_OPERATION = 0x40, X_IRP_DEFER_IO_COMPLETION = 0x80;
constexpr uint16_t X_IO_TYPE_DEVICE = 3, X_IO_TYPE_IRP = 6;
constexpr uint32_t X_DO_EXCLUSIVE = 0x02, X_DO_DEVICE_HAS_NAME = 0x08, X_DO_DEVICE_INITIALIZING = 0x10;
constexpr uint32_t ST_PENDING = 0x00000103u, ST_MORE_PROCESSING_REQUIRED = 0xC0000016u,
                   ST_INSUFFICIENT_RESOURCES = 0xC000009Au;
constexpr uint8_t  X_IRP_MJ_READ = 0x02, X_IRP_MJ_WRITE = 0x03, X_IRP_MJ_FLUSH_BUFFERS = 0x06, X_IRP_MJ_DEVICE_CONTROL = 0x0E,
                   X_IRP_MJ_INTERNAL_DEVICE_CONTROL = 0x0F;
}

// Guest reads and writes (bounds-checked).
inline uint32_t io_rd32(Executor& exec, uint32_t va) { return guest_mem(exec).rd32(va); }
inline void io_wr32(Executor& exec, uint32_t va, uint32_t v) { GuestMem m = guest_mem(exec); m.wr32(va, v); }
inline uint8_t io_rd8(Executor& exec, uint32_t va) {
    GuestMem m = guest_mem(exec);
    return m.ok(va, 1) ? *m.ptr(va) : 0;
}
inline void io_wr8(Executor& exec, uint32_t va, uint8_t v) {
    GuestMem m = guest_mem(exec);
    if (m.ok(va, 1)) *m.ptr(va) = v;
}

// ---- KDEVICE_QUEUE (DEVICE_OBJECT.DeviceQueue) ----------------------------
// Insert an IRP's DeviceQueueEntry: FALSE (and the queue marked busy) if the
// device was idle, so the caller starts the IRP itself.  With a key the
// entry goes after those with a key not above it.
inline bool io_queue_insert(Executor& exec, uint32_t dev, uint32_t irp, bool keyed, uint32_t key) {
    using namespace io;
    const uint32_t head = dev + X_DEV_QUEUE_HEAD, entry = irp + X_IRP_QUEUE_ENTRY;
    if (!io_rd8(exec, dev + X_DEV_QUEUE_BUSY)) {
        io_wr8(exec, dev + X_DEV_QUEUE_BUSY, 1);
        io_wr8(exec, irp + X_IRP_INSERTED, 0);
        return false;
    }
    uint32_t before = head;                        // insert before this entry
    if (keyed) {
        io_wr32(exec, irp + X_IRP_SORT_KEY, key);
        for (uint32_t e = io_rd32(exec, head); e != head && e; e = io_rd32(exec, e)) {
            if (io_rd32(exec, e + 8) > key) { before = e; break; }   // KDEVICE_QUEUE_ENTRY.SortKey
        }
    }
    const uint32_t prev = io_rd32(exec, before + 4);
    io_wr32(exec, entry, before);
    io_wr32(exec, entry + 4, prev);
    io_wr32(exec, prev, entry);
    io_wr32(exec, before + 4, entry);
    io_wr8(exec, irp + X_IRP_INSERTED, 1);
    return true;
}

// Take the first IRP off the queue, or mark the device idle and return 0.
inline uint32_t io_queue_remove(Executor& exec, uint32_t dev) {
    using namespace io;
    const uint32_t head = dev + X_DEV_QUEUE_HEAD;
    const uint32_t first = io_rd32(exec, head);
    if (first == head || first == 0) {
        io_wr8(exec, dev + X_DEV_QUEUE_BUSY, 0);
        return 0;
    }
    const uint32_t next = io_rd32(exec, first);
    io_wr32(exec, head, next);
    io_wr32(exec, next + 4, head);
    const uint32_t irp = first - X_IRP_QUEUE_ENTRY;
    io_wr8(exec, irp + X_IRP_INSERTED, 0);
    return irp;
}

// Jump to a stdcall routine taking (DeviceObject, Irp) that returns to
// `ret` with the stack at `esp_after` once it popped its arguments.
inline void io_tail_call(Executor& exec, uint32_t routine, uint32_t ret, uint32_t esp_after,
                         uint32_t dev, uint32_t irp) {
    const uint32_t sp = esp_after - 12;
    io_wr32(exec, sp, ret);
    io_wr32(exec, sp + 4, dev);
    io_wr32(exec, sp + 8, irp);
    exec.ctx.gp[GP_ESP] = sp;
    exec.ctx.eip = routine;
}

// IofCallDriver's work: the IRP moves to the next stack location (for
// `dev`); returns the dispatch routine for its major function.
inline uint32_t io_pass_to_driver(Executor& exec, uint32_t dev, uint32_t irp) {
    using namespace io;
    io_wr8(exec, irp + X_IRP_CURRENT_LOCATION, (uint8_t)(io_rd8(exec, irp + X_IRP_CURRENT_LOCATION) - 1));
    const uint32_t sl = io_rd32(exec, irp + X_IRP_CURRENT_STACK) - X_SL_SIZE;
    io_wr32(exec, irp + X_IRP_CURRENT_STACK, sl);
    io_wr32(exec, sl + X_SL_DEVICE, dev);
    const uint32_t driver = io_rd32(exec, dev + X_DEV_DRIVER);
    return io_rd32(exec, driver + X_DRV_MAJOR + 4 * io_rd8(exec, sl + X_SL_MAJOR));
}

// NTSTATUS FASTCALL IofCallDriver(PDEVICE_OBJECT (ECX), PIRP (EDX)): a tail
// call of the driver's dispatch routine, which returns to the caller.
inline void io_call_driver(Executor& exec) {
    const uint32_t dev = exec.ctx.gp[GP_ECX], irp = exec.ctx.gp[GP_EDX];
    const uint32_t esp = exec.ctx.gp[GP_ESP];
    const uint32_t ret = io_rd32(exec, esp);
    const uint32_t routine = io_pass_to_driver(exec, dev, irp);
    io_tail_call(exec, routine, ret, esp + 4, dev, irp);
}

// VOID IoStartPacket(PDEVICE_OBJECT, PIRP, PULONG Key OPTIONAL): queued if
// the device is busy, else made its CurrentIrp and given to DriverStartIo.
inline void io_start_packet(Executor& exec) {
    using namespace io;
    const uint32_t esp = exec.ctx.gp[GP_ESP];
    const uint32_t ret = io_rd32(exec, esp), dev = io_rd32(exec, esp + 4), irp = io_rd32(exec, esp + 8);
    const uint32_t key_ptr = io_rd32(exec, esp + 12);
    const bool queued = io_queue_insert(exec, dev, irp, key_ptr != 0, key_ptr ? io_rd32(exec, key_ptr) : 0);
    const uint32_t start_io = io_rd32(exec, io_rd32(exec, dev + X_DEV_DRIVER) + X_DRV_START_IO);
    if (queued || !start_io) {
        if (!queued) io_wr32(exec, dev + X_DEV_CURRENT_IRP, irp);
        exec.ctx.gp[GP_ESP] = esp + 16;
        exec.ctx.eip = ret;
        return;
    }
    io_wr32(exec, dev + X_DEV_CURRENT_IRP, irp);
    io_tail_call(exec, start_io, ret, esp + 16, dev, irp);
}

// VOID IoStartNextPacket(PDEVICE_OBJECT): the next queued IRP becomes the
// CurrentIrp and goes to DriverStartIo; none: the device is idle.
inline void io_start_next_packet(Executor& exec) {
    using namespace io;
    const uint32_t esp = exec.ctx.gp[GP_ESP];
    const uint32_t ret = io_rd32(exec, esp), dev = io_rd32(exec, esp + 4);
    io_wr32(exec, dev + X_DEV_CURRENT_IRP, 0);
    const uint32_t irp = io_queue_remove(exec, dev);
    const uint32_t start_io = io_rd32(exec, io_rd32(exec, dev + X_DEV_DRIVER) + X_DRV_START_IO);
    if (!irp || !start_io) {
        if (irp) io_wr32(exec, dev + X_DEV_CURRENT_IRP, irp);
        exec.ctx.gp[GP_ESP] = esp + 8;
        exec.ctx.eip = ret;
        return;
    }
    io_wr32(exec, dev + X_DEV_CURRENT_IRP, irp);
    io_tail_call(exec, start_io, ret, esp + 8, dev, irp);
}

// The originator's side of a completed IRP (IopCompleteRequest): the status
// block, the event; an IRP the kernel built is freed.
inline void io_finish_irp(Executor& exec, XbeHeap& heap, uint32_t irp) {
    using namespace io;
    const uint32_t iosb = io_rd32(exec, irp + X_IRP_USER_IOSB), event = io_rd32(exec, irp + X_IRP_USER_EVENT);
    if (iosb) {
        io_wr32(exec, iosb, io_rd32(exec, irp + X_IRP_STATUS));
        io_wr32(exec, iosb + 4, io_rd32(exec, irp + X_IRP_INFORMATION));
    }
    if (event) {
        io_wr32(exec, event + 4, 1);                // KEVENT signaled
        heap.sync_progress = true;
        heap.satisfy_waiters(exec.phys, exec.ram_size, hle_ram_pa(exec.ctx, event));
    }
    if (heap.io_irps.erase(irp)) heap.free(irp);
}

// Go on completing an IRP (IofCompleteRequest's loop): `pending` is the
// stack location whose completion routine was last called (0 at the start).
// Returns to the caller of IofCompleteRequest when done.
inline void io_complete_step(Executor& exec, XbeHeap& heap) {
    using namespace io;
    auto& list = heap.io_completions[exec.ctx.fs_base];
    XbeHeap::IoCompletion& c = list.back();
    const uint32_t irp = c.irp;
    const uint8_t count = io_rd8(exec, irp + X_IRP_STACK_COUNT);
    while ((int8_t)io_rd8(exec, irp + X_IRP_CURRENT_LOCATION) < (int8_t)(count + 1)) {
        // Up one location; the one left is the lower driver's.
        const uint32_t sl = io_rd32(exec, irp + X_IRP_CURRENT_STACK);
        io_wr8(exec, irp + X_IRP_CURRENT_LOCATION, (uint8_t)(io_rd8(exec, irp + X_IRP_CURRENT_LOCATION) + 1));
        io_wr32(exec, irp + X_IRP_CURRENT_STACK, sl + X_SL_SIZE);
        const uint8_t control = io_rd8(exec, sl + X_SL_CONTROL);
        const bool pending = control & X_SL_PENDING_RETURNED;
        if ((control & X_SL_MUST_COMPLETE) && heap.io_must_complete) --heap.io_must_complete;
        io_wr8(exec, irp + X_IRP_PENDING_RETURNED, pending);
        const bool ok = (int32_t)io_rd32(exec, irp + X_IRP_STATUS) >= 0;
        const uint32_t routine = io_rd32(exec, sl + X_SL_COMPLETION), context = io_rd32(exec, sl + X_SL_CONTEXT);
        // ZeroIrpStackLocation
        io_wr8(exec, sl + 1, 0); io_wr8(exec, sl + 2, 0); io_wr8(exec, sl + X_SL_CONTROL, 0);
        for (uint32_t i = 0; i < 16; i += 4) io_wr32(exec, sl + X_SL_PARAMS + i, 0);
        io_wr32(exec, sl + X_SL_FILE, 0);
        const bool top = (int8_t)io_rd8(exec, irp + X_IRP_CURRENT_LOCATION) == (int8_t)(count + 1);
        if (routine && ((ok && (control & X_SL_INVOKE_ON_SUCCESS)) || (!ok && (control & X_SL_INVOKE_ON_ERROR)))) {
            const uint32_t dev = top ? 0 : io_rd32(exec, io_rd32(exec, irp + X_IRP_CURRENT_STACK) + X_SL_DEVICE);
            const uint32_t sp = c.esp - 16;        // CompletionRoutine(Device, Irp, Context)
            io_wr32(exec, sp, hle_stub_addr(HLE_IO_COMPLETION_RETURN));
            io_wr32(exec, sp + 4, dev);
            io_wr32(exec, sp + 8, irp);
            io_wr32(exec, sp + 12, context);
            exec.ctx.gp[GP_ESP] = sp;
            exec.ctx.eip = routine;
            return;
        }
        if (pending && !top) {                     // IoMarkIrpPending for the upper driver
            const uint32_t cur = io_rd32(exec, irp + X_IRP_CURRENT_STACK);
            io_wr8(exec, cur + X_SL_CONTROL, (uint8_t)(io_rd8(exec, cur + X_SL_CONTROL) | X_SL_PENDING_RETURNED));
        }
    }
    // One past the last location, as NT's loop leaves it: CurrentLocation
    // StackCount + 2 (Xbox kernel test suite), so a second completion is seen.
    io_wr8(exec, irp + X_IRP_CURRENT_LOCATION, (uint8_t)(io_rd8(exec, irp + X_IRP_CURRENT_LOCATION) + 1));
    io_wr32(exec, irp + X_IRP_CURRENT_STACK, io_rd32(exec, irp + X_IRP_CURRENT_STACK) + X_SL_SIZE);
    const uint32_t flags = io_rd32(exec, irp + X_IRP_FLAGS);
    if (flags & X_IRP_CLOSE_OPERATION) {
        const uint32_t iosb = io_rd32(exec, irp + X_IRP_USER_IOSB);
        io_wr32(exec, iosb, io_rd32(exec, irp + X_IRP_STATUS));
        io_wr32(exec, iosb + 4, io_rd32(exec, irp + X_IRP_INFORMATION));
    } else if (!((flags & X_IRP_DEFER_IO_COMPLETION) && !io_rd8(exec, irp + X_IRP_PENDING_RETURNED))) {
        io_finish_irp(exec, heap, irp);
    }
    const uint32_t esp = c.esp;
    const bool set_eax = c.set_eax;
    const uint32_t eax = c.eax;
    list.pop_back();
    exec.ctx.eip = io_rd32(exec, esp);             // back to IofCompleteRequest's caller (fastcall)
    exec.ctx.gp[GP_ESP] = esp + 4;
    if (set_eax) exec.ctx.gp[GP_EAX] = eax;
}

// VOID FASTCALL IofCompleteRequest(PIRP (ECX), CCHAR PriorityBoost (DL)).
// `eax`: what EAX holds when it returns, for callers that complete an IRP
// on the way out (IoInvalidDeviceRequest); none: as the routines left it.
inline void io_complete_request(Executor& exec, XbeHeap& heap, bool set_eax = false, uint32_t eax = 0) {
    using namespace io;
    const uint32_t irp = exec.ctx.gp[GP_ECX];
    const uint32_t esp = exec.ctx.gp[GP_ESP];
    if ((io_rd32(exec, irp) & 0xFFFF) != X_IO_TYPE_IRP) {
        xlog::print(xlog::Level::error, "[hle] IofCompleteRequest: 0x%08X is no IRP\n", irp);
        exec.ctx.eip = io_rd32(exec, esp);
        exec.ctx.gp[GP_ESP] = esp + 4;
        return;
    }
    if ((int8_t)io_rd8(exec, irp + X_IRP_CURRENT_LOCATION) > (int8_t)(io_rd8(exec, irp + X_IRP_STACK_COUNT) + 1)) {
        // MULTIPLE_IRP_COMPLETE_REQUESTS: the real kernel bugchecks.
        xlog::print(xlog::Level::error, "[hle] IofCompleteRequest: IRP 0x%08X completed twice\n", irp);
        seh_park(exec, &heap.seh_parked, "multiple IRP completion", irp, io_rd32(exec, esp));
        return;
    }
    auto& list = heap.io_completions[exec.ctx.fs_base];
    while (!list.empty() && list.back().esp < esp) list.pop_back();   // completions left behind
    list.push_back({irp, esp, set_eax, eax});
    io_complete_step(exec, heap);
}

// HLE_IO_COMPLETION_RETURN: a completion routine returned (its status saved
// on the stack by the stub).
inline void io_completion_returned(Executor& exec, XbeHeap& heap) {
    using namespace io;
    const uint32_t status = io_rd32(exec, exec.ctx.gp[GP_ESP]);
    const uint32_t esp = exec.ctx.gp[GP_ESP] + 4;
    auto& list = heap.io_completions[exec.ctx.fs_base];
    while (!list.empty() && list.back().esp < esp) list.pop_back();
    if (list.empty() || list.back().esp != esp) {
        seh_park(exec, &heap.seh_parked, "completion routine return", status, exec.ctx.eip);
        return;
    }
    exec.ctx.gp[GP_ESP] = esp;
    if (status == ST_MORE_PROCESSING_REQUIRED) {   // the driver keeps the IRP
        const bool set_eax = list.back().set_eax;
        const uint32_t eax = list.back().eax;
        list.pop_back();
        exec.ctx.eip = io_rd32(exec, esp);
        exec.ctx.gp[GP_ESP] = esp + 4;
        if (set_eax) exec.ctx.gp[GP_EAX] = eax;
        return;
    }
    io_complete_step(exec, heap);
}

// A new IRP for `dev` (IoBuildSynchronousFsdRequest / the synchronous
// requests): IoAllocateIrp + IoInitializeIrp with the device's StackSize,
// the next stack location's major function set.  0 if out of memory.
inline uint32_t io_build_irp(Executor& exec, XbeHeap& heap, uint32_t dev, uint8_t major) {
    using namespace io;
    const uint8_t stack = std::max<uint8_t>(1, io_rd8(exec, dev + X_DEV_STACK_SIZE));
    const uint32_t size = X_IRP_SIZE + stack * X_SL_SIZE;
    const uint32_t irp = heap.sys_pool_alloc(exec, size);
    if (!irp) return 0;
    GuestMem mem = guest_mem(exec);
    mem.zero(irp, size);
    const uint32_t type_size = X_IO_TYPE_IRP | (size << 16);
    mem.wr32(irp, type_size);
    io_wr8(exec, irp + X_IRP_STACK_COUNT, stack);
    io_wr8(exec, irp + X_IRP_CURRENT_LOCATION, (uint8_t)(stack + 1));
    mem.wr32(irp + X_IRP_THREAD_LIST, irp + X_IRP_THREAD_LIST);
    mem.wr32(irp + X_IRP_THREAD_LIST + 4, irp + X_IRP_THREAD_LIST);
    mem.wr32(irp + X_IRP_CURRENT_STACK, irp + size);  // one past the last location
    mem.wr32(irp + X_IRP_THREAD, exec.ctx.fs_base ? mem.rd32(exec.ctx.fs_base + 0x28) : 0);
    io_wr8(exec, irp + size - X_SL_SIZE + X_SL_MAJOR, major);
    heap.io_irps.insert(irp);
    return irp;
}

// Fill in a read / write request (IRP and its next stack location).
inline void io_set_rw(Executor& exec, uint32_t irp, uint32_t buffer, uint32_t length, uint32_t offset_ptr) {
    using namespace io;
    const uint32_t sl = io_rd32(exec, irp + X_IRP_CURRENT_STACK) - X_SL_SIZE;
    io_wr32(exec, irp + X_IRP_USER_BUFFER, buffer);
    io_wr32(exec, sl + X_SL_PARAMS, length);                     // Read.Length
    if (offset_ptr) {
        io_wr32(exec, sl + X_SL_PARAMS + 8, io_rd32(exec, offset_ptr));       // ByteOffset
        io_wr32(exec, sl + X_SL_PARAMS + 12, io_rd32(exec, offset_ptr + 4));
    }
}

// PIRP IoBuildSynchronousFsdRequest(ULONG MajorFunction, PDEVICE_OBJECT,
//     PVOID Buffer, ULONG Length, PLARGE_INTEGER StartingOffset, PKEVENT,
//     PIO_STATUS_BLOCK): the IRP, its completion signaling the event.
inline void io_build_synchronous_fsd_request(Executor& exec, XbeHeap& heap) {
    using namespace io;
    const uint32_t major = stack_arg(exec, 0), dev = stack_arg(exec, 1);
    const uint32_t irp = io_build_irp(exec, heap, dev, (uint8_t)major);
    if (irp) {
        io_set_rw(exec, irp, stack_arg(exec, 2), stack_arg(exec, 3), stack_arg(exec, 4));
        io_wr32(exec, irp + X_IRP_USER_EVENT, stack_arg(exec, 5));
        io_wr32(exec, irp + X_IRP_USER_IOSB, stack_arg(exec, 6));
    }
    exec.ctx.gp[GP_EAX] = irp;
    stdcall_cleanup(exec, 7);
}

// IoSynchronousFsdRequest(ULONG MajorFunction, PDEVICE_OBJECT, PVOID Buffer,
//     ULONG Length, PLARGE_INTEGER StartingOffset) and
// IoSynchronousDeviceIoControlRequest(ULONG IoControlCode, PDEVICE_OBJECT,
//     PVOID InputBuffer, ULONG InputBufferLength, PVOID OutputBuffer,
//     ULONG OutputBufferLength, PULONG ReturnedOutputBufferLength,
//     BOOLEAN InternalDeviceIoControl): an IRP with an event and status block
// of the kernel's goes to the driver (IofCallDriver); if it returns
// STATUS_PENDING the caller waits for the event, and gets the final status.
inline void io_synchronous_request(Executor& exec, XbeHeap& heap, bool ioctl) {
    using namespace io;
    const uint32_t esp = exec.ctx.gp[GP_ESP];
    const uint32_t dev = stack_arg(exec, 1);
    const int nargs = ioctl ? 8 : 5;
    const uint8_t major = ioctl ? ((stack_arg(exec, 7) & 0xFF) ? X_IRP_MJ_INTERNAL_DEVICE_CONTROL : X_IRP_MJ_DEVICE_CONTROL)
                                : (uint8_t)stack_arg(exec, 0);
    const uint32_t block = heap.sys_pool_alloc(exec, 24);   // KEVENT (16) + IO_STATUS_BLOCK (8)
    const uint32_t irp = block ? io_build_irp(exec, heap, dev, major) : 0;
    if (!irp) {
        if (block) heap.free(block);
        exec.ctx.gp[GP_EAX] = ST_INSUFFICIENT_RESOURCES;
        stdcall_cleanup(exec, nargs);
        return;
    }
    GuestMem mem = guest_mem(exec);
    mem.zero(block, 24);
    mem.wr32(block, 0x00040001u);                  // SynchronizationEvent, size 4 dwords, not signaled
    mem.wr32(block + 8, block + 8);
    mem.wr32(block + 12, block + 8);
    io_wr32(exec, irp + X_IRP_USER_EVENT, block);
    io_wr32(exec, irp + X_IRP_USER_IOSB, block + 16);
    const uint32_t sl = io_rd32(exec, irp + X_IRP_CURRENT_STACK) - X_SL_SIZE;
    if (ioctl) {
        io_wr32(exec, irp + X_IRP_USER_BUFFER, stack_arg(exec, 4));
        io_wr32(exec, sl + X_SL_PARAMS + 0, stack_arg(exec, 5));   // OutputBufferLength
        io_wr32(exec, sl + X_SL_PARAMS + 4, stack_arg(exec, 2));   // InputBuffer
        io_wr32(exec, sl + X_SL_PARAMS + 8, stack_arg(exec, 3));   // InputBufferLength
        io_wr32(exec, sl + X_SL_PARAMS + 12, stack_arg(exec, 0));  // IoControlCode
    } else {
        io_set_rw(exec, irp, stack_arg(exec, 2), stack_arg(exec, 3), stack_arg(exec, 4));
    }
    XbeHeap::IoSync s;
    s.irp = irp;
    s.block = block;
    s.esp = esp;
    s.nargs = (uint32_t)nargs;
    s.returned_length = ioctl ? stack_arg(exec, 6) : 0;
    auto& list = heap.io_syncs[exec.ctx.fs_base];
    while (!list.empty() && list.back().esp < esp) list.pop_back();
    list.push_back(s);
    const uint32_t routine = io_pass_to_driver(exec, dev, irp);
    // Dispatch(Device, Irp) returns to HLE_IO_SYNC_RETURN, below the caller's frame.
    io_tail_call(exec, routine, hle_stub_addr(HLE_IO_SYNC_RETURN), esp, dev, irp);
}

// The synchronous request on top of the thread's list is done: the status
// back to its caller, the kernel's IRP data freed.
inline void io_sync_finish(Executor& exec, XbeHeap& heap, uint32_t status) {
    auto& list = heap.io_syncs[exec.ctx.fs_base];
    const XbeHeap::IoSync s = list.back();
    list.pop_back();
    const uint32_t iosb = s.block + 16;
    if (s.returned_length) io_wr32(exec, s.returned_length, io_rd32(exec, iosb + 4));
    if (heap.io_irps.erase(s.irp)) heap.free(s.irp);   // the driver may have kept it pending
    heap.free(s.block);
    exec.ctx.gp[GP_EAX] = status;
    exec.ctx.eip = io_rd32(exec, s.esp);
    exec.ctx.gp[GP_ESP] = s.esp + 4 + 4 * s.nargs;
}

// HLE_IO_SYNC_RETURN: the driver's dispatch routine returned (its status
// saved on the stack by the stub).
inline void io_sync_returned(Executor& exec, XbeHeap& heap) {
    using namespace io;
    const uint32_t status = io_rd32(exec, exec.ctx.gp[GP_ESP]);
    const uint32_t esp = exec.ctx.gp[GP_ESP] + 4;
    auto& list = heap.io_syncs[exec.ctx.fs_base];
    while (!list.empty() && list.back().esp < esp) list.pop_back();
    if (list.empty() || list.back().esp != esp) {
        seh_park(exec, &heap.seh_parked, "driver dispatch return", status, exec.ctx.eip);
        return;
    }
    exec.ctx.gp[GP_ESP] = esp;
    if (status != ST_PENDING) { io_sync_finish(exec, heap, status); return; }
    list.back().pending = true;
    exec.ctx.eip = hle_stub_addr(HLE_IO_SYNC_WAIT);       // wait there for the event
}

// HLE_IO_SYNC_WAIT: waiting for a pending synchronous request's event; the
// stub runs again until it is signaled (a wait like KeWaitForSingleObject's).
inline void io_sync_wait(Executor& exec, XbeHeap& heap) {
    auto& list = heap.io_syncs[exec.ctx.fs_base];
    const uint32_t esp = exec.ctx.gp[GP_ESP];
    while (!list.empty() && list.back().esp < esp) list.pop_back();
    if (list.empty() || list.back().esp != esp || !list.back().pending) {
        seh_park(exec, &heap.seh_parked, "synchronous request wait", 0, exec.ctx.eip);
        return;
    }
    const uint32_t block = list.back().block;
    const uint32_t fs = exec.ctx.fs_base, key = hle_ram_pa(exec.ctx, block);
    heap.waiting_on.erase(fs);
    // The event: the request completed (signaled, or given to this wait
    // when it was set, see satisfy_waiters).
    const auto p = heap.pulsed.find(fs);
    const bool given = p != heap.pulsed.end() && p->second == key;
    if (given) heap.pulsed.erase(p);
    if (given || (int32_t)io_rd32(exec, block + 4) > 0) {
        heap.wait_order.erase(fs);
        io_sync_finish(exec, heap, io_rd32(exec, block + 16));
        return;
    }
    // Retry later; the scheduler sees the event it waits on.
    heap.waiting_on[fs] = {key};
    heap.wait_order.try_emplace(fs, ++heap.wait_seq);
    exec.ctx.eip -= 7;
    exec.ctx.halted = true;
    heap.wait_retry = true;
}

// NTSTATUS IoInvalidDeviceRequest(PDEVICE_OBJECT, PIRP): the IRP completes
// with STATUS_INVALID_DEVICE_REQUEST, which is also returned.
inline void io_invalid_device_request(Executor& exec, XbeHeap& heap) {
    constexpr uint32_t ST_INVALID_DEVICE_REQUEST = 0xC0000010u;
    const uint32_t irp = stack_arg(exec, 1);
    io_wr32(exec, irp + io::X_IRP_STATUS, ST_INVALID_DEVICE_REQUEST);
    stdcall_cleanup(exec, 2);                      // then, like IofCompleteRequest(Irp)
    exec.ctx.gp[GP_ECX] = irp;
    io_complete_request(exec, heap, true, ST_INVALID_DEVICE_REQUEST);
}

// CCHAR IoMarkIrpMustComplete(PIRP): the IRP's current stack location must
// complete before a shutdown; returns the count of such IRPs.
inline void io_mark_irp_must_complete(Executor& exec, XbeHeap& heap) {
    const uint32_t irp = stack_arg(exec, 0);
    const uint32_t sl = io_rd32(exec, irp + io::X_IRP_CURRENT_STACK);
    io_wr8(exec, sl + io::X_SL_CONTROL, (uint8_t)(io_rd8(exec, sl + io::X_SL_CONTROL) | io::X_SL_MUST_COMPLETE));
    exec.ctx.gp[GP_EAX] = (uint8_t)++heap.io_must_complete;
    stdcall_cleanup(exec, 1);
}

// A device object (`lname`: its lower-case name, or empty) and its
// extension (`ext` bytes, after it), as nboxkrnl's IoCreateDevice: StackSize
// 1, an idle device queue, the device lock of storage devices.  After an
// OBJECT_HEADER naming IoDeviceObjectType (ob_create_object's layout); a
// named device can be opened by its name (ObOpenObjectByName: kernel test
// suite) and stays until IoDeleteDevice.  0 without pool.
inline uint32_t io_new_device(Executor& exec, XbeHeap& heap, uint32_t driver, uint32_t ext, const std::string& lname,
                              uint32_t type, bool exclusive, bool has_name) {
    using namespace io;
    GuestMem mem = guest_mem(exec);
    const uint32_t size = X_DEV_SIZE + ext;
    const uint32_t block = heap.sys_pool_alloc(exec, size + 0x10);
    const uint32_t dev = block ? block + 0x10 : 0;
    if (!dev) return 0;
    mem.zero(block, size + 0x10);
    mem.wr32(block + 8, hle_guest_addr(KDATA_BASE + KDATA_OFF_IoDeviceObjectType));
    heap.track_object(dev);
    heap.ref_object(dev);                          // until IoDeleteDevice
    if (!lname.empty()) heap.named_objects[{0, lname}] = dev;
    mem.wr32(dev, X_IO_TYPE_DEVICE | (std::min(size, 0xFFFFu) << 16));
    mem.wr32(dev + X_DEV_DRIVER, driver);
    io_wr8(exec, dev + X_DEV_TYPE, (uint8_t)type);
    const bool storage = type == 0x07 || type == 0x3A || type == 0x02 || type == 0x3B;   // disk, MU, CD-ROM, media board
    if (storage) {                                 // DeviceLock: a synchronization event, signaled
        mem.wr32(dev + X_DEV_LOCK, 0x00040001u);
        mem.wr32(dev + X_DEV_LOCK + 4, 1);
        mem.wr32(dev + X_DEV_LOCK + 8, dev + X_DEV_LOCK + 8);
        mem.wr32(dev + X_DEV_LOCK + 12, dev + X_DEV_LOCK + 8);
    } else {
        mem.wr32(dev + 0x0C, dev);                 // MountedOrSelfDevice
    }
    mem.wr32(dev + X_DEV_FLAGS, X_DO_DEVICE_INITIALIZING | (has_name ? X_DO_DEVICE_HAS_NAME : 0) | (exclusive ? X_DO_EXCLUSIVE : 0));
    mem.wr32(dev + X_DEV_EXTENSION, ext ? dev + X_DEV_SIZE : 0);
    io_wr8(exec, dev + X_DEV_STACK_SIZE, 1);
    mem.wr32(dev + X_DEV_QUEUE, 0x0C0014u);          // KDEVICE_QUEUE: Type 0x14, Size 12, not busy
    mem.wr32(dev + X_DEV_QUEUE_HEAD, dev + X_DEV_QUEUE_HEAD);
    mem.wr32(dev + X_DEV_QUEUE_HEAD + 4, dev + X_DEV_QUEUE_HEAD);
    return dev;
}

// NTSTATUS IoCreateDevice(PDRIVER_OBJECT, ULONG DeviceExtensionSize,
//     POBJECT_STRING DeviceName, ULONG DeviceType, BOOLEAN Exclusive,
//     PDEVICE_OBJECT* DeviceObject): io_new_device.  A name another object
// holds: STATUS_OBJECT_NAME_COLLISION (kernel test suite; free again after
// IoDeleteDevice).
inline void io_create_device(Executor& exec, XbeHeap& heap) {
    const uint32_t name = stack_arg(exec, 2), out = stack_arg(exec, 5);
    GuestMem mem = guest_mem(exec);
    mem.wr32(out, 0);
    std::string lname;
    if (name && mem.rd32(name + 4)) {
        lname = mem.object_string(name);
        for (auto& c : lname) c = (char)tolower((unsigned char)c);
    }
    uint32_t status = 0xC0000035u, dev = 0;
    if (lname.empty() || !heap.named_objects.count({0, lname})) {
        dev = io_new_device(exec, heap, stack_arg(exec, 0), stack_arg(exec, 1), lname, stack_arg(exec, 3), stack_arg(exec, 4) & 0xFF, name != 0);
        status = dev ? 0 : io::ST_INSUFFICIENT_RESOURCES;
    }
    mem.wr32(out, dev);
    exec.ctx.gp[GP_EAX] = status;
    stdcall_cleanup(exec, 6);
}

} // namespace xbe
