#pragma once
// ---------------------------------------------------------------------------
// xboxkrnl.hpp — definitions of the Xbox kernel's interface: status codes,
// dispatcher object types and the layouts of the kernel structures titles
// and the kernel share (as xboxkrnl.exe has them, 32-bit).
//
// No dependency on the emulator: the HLE kernel (src/systems/microsoft/xbox/hle) and a kernel
// running in the guest can both use these.
//
// Names that <windows.h> may define as macros are avoided: the status codes
// are X_STATUS_*, and the other names are checked against it (a
// Windows-target build of a file including both).
// ---------------------------------------------------------------------------
#include <stdint.h>   // not <cstdint>: also built freestanding (oxkrnl/)

namespace xboxkrnl {

// ---- NTSTATUS ----
namespace status {
constexpr uint32_t X_STATUS_SUCCESS         = 0x00000000u;
constexpr uint32_t X_STATUS_WAIT_0          = 0x00000000u;
constexpr uint32_t X_STATUS_ABANDONED       = 0x00000080u;
constexpr uint32_t X_STATUS_ALERTED         = 0x00000101u;
constexpr uint32_t X_STATUS_TIMEOUT         = 0x00000102u;
constexpr uint32_t X_STATUS_PENDING         = 0x00000103u;
constexpr uint32_t X_STATUS_USER_APC        = 0x000000C0u;
constexpr uint32_t X_STATUS_OBJECT_NAME_EXISTS = 0x40000000u;
constexpr uint32_t X_STATUS_BUFFER_OVERFLOW = 0x80000005u;
constexpr uint32_t X_STATUS_NO_MORE_FILES   = 0x80000006u;
constexpr uint32_t X_STATUS_NO_MORE_ENTRIES = 0x8000001Au;
constexpr uint32_t X_STATUS_UNSUCCESSFUL    = 0xC0000001u;
constexpr uint32_t X_STATUS_NOT_IMPLEMENTED = 0xC0000002u;
constexpr uint32_t X_STATUS_INVALID_INFO_CLASS = 0xC0000003u;
constexpr uint32_t X_STATUS_INFO_LENGTH_MISMATCH = 0xC0000004u;
constexpr uint32_t X_STATUS_INVALID_HANDLE  = 0xC0000008u;
constexpr uint32_t X_STATUS_INVALID_PARAMETER = 0xC000000Du;
constexpr uint32_t X_STATUS_INVALID_DEVICE_REQUEST = 0xC0000010u;
constexpr uint32_t X_STATUS_END_OF_FILE     = 0xC0000011u;
constexpr uint32_t X_STATUS_NO_MEMORY       = 0xC0000017u;
constexpr uint32_t X_STATUS_CONFLICTING_ADDRESSES = 0xC0000018u;
constexpr uint32_t X_STATUS_ACCESS_DENIED   = 0xC0000022u;
constexpr uint32_t X_STATUS_BUFFER_TOO_SMALL = 0xC0000023u;
constexpr uint32_t X_STATUS_OBJECT_TYPE_MISMATCH = 0xC0000024u;
constexpr uint32_t X_STATUS_OBJECT_NAME_INVALID = 0xC0000033u;
constexpr uint32_t X_STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034u;
constexpr uint32_t X_STATUS_OBJECT_NAME_COLLISION = 0xC0000035u;
constexpr uint32_t X_STATUS_OBJECT_PATH_NOT_FOUND = 0xC000003Au;
constexpr uint32_t X_STATUS_MUTANT_NOT_OWNED = 0xC0000046u;
constexpr uint32_t X_STATUS_SEMAPHORE_LIMIT_EXCEEDED = 0xC0000047u;
constexpr uint32_t X_STATUS_SUSPEND_COUNT_EXCEEDED = 0xC000004Au;
constexpr uint32_t X_STATUS_DISK_FULL       = 0xC000007Fu;
constexpr uint32_t X_STATUS_INSUFFICIENT_RESOURCES = 0xC000009Au;
constexpr uint32_t X_STATUS_FREE_VM_NOT_AT_BASE = 0xC000009Fu;
constexpr uint32_t X_STATUS_MEDIA_WRITE_PROTECTED = 0xC00000A2u;
constexpr uint32_t X_STATUS_FILE_IS_A_DIRECTORY = 0xC00000BAu;
constexpr uint32_t X_STATUS_NOT_SUPPORTED   = 0xC00000BBu;
constexpr uint32_t X_STATUS_DIRECTORY_NOT_EMPTY = 0xC0000101u;
constexpr uint32_t X_STATUS_NOT_A_DIRECTORY = 0xC0000103u;

// Used by oxkrnl's I/O stack.
constexpr uint32_t X_STATUS_MORE_PROCESSING_REQUIRED= 0xC0000016u;
constexpr uint32_t X_STATUS_SHARING_VIOLATION  = 0xC0000043u;
constexpr uint32_t X_STATUS_NO_SUCH_DEVICE     = 0xC000000Eu;
constexpr uint32_t X_STATUS_UNRECOGNIZED_VOLUME= 0xC000014Fu;
constexpr uint32_t X_STATUS_VOLUME_DISMOUNTED  = 0xC000026Eu;
constexpr uint32_t X_STATUS_DELETE_PENDING     = 0xC0000056u;
constexpr uint32_t X_STATUS_CANNOT_DELETE      = 0xC0000121u;
constexpr uint32_t X_STATUS_FILE_CLOSED        = 0xC0000128u;
constexpr uint32_t X_STATUS_IO_DEVICE_ERROR    = 0xC0000185u;
constexpr uint32_t X_STATUS_NO_SUCH_FILE       = 0xC000000Fu;
constexpr uint32_t X_STATUS_NOT_SAME_DEVICE    = 0xC00000D4u;
constexpr uint32_t X_STATUS_VERIFY_REQUIRED    = 0x80000016u;
constexpr uint32_t X_STATUS_NO_MEDIA_IN_DEVICE = 0xC0000013u;
constexpr uint32_t X_STATUS_UNRECOGNIZED_MEDIA = 0xC0000014u;
constexpr uint32_t X_STATUS_NONEXISTENT_SECTOR = 0xC0000015u;
constexpr uint32_t X_STATUS_DISK_CORRUPT_ERROR = 0xC0000032u;
constexpr uint32_t X_STATUS_DEVICE_DATA_ERROR  = 0xC000009Cu;
constexpr uint32_t X_STATUS_DEVICE_NOT_READY   = 0xC00000A3u;

constexpr bool success(uint32_t s) { return int32_t(s) >= 0; }
} // namespace status

// ---- Dispatcher object types (DISPATCHER_HEADER.Type) ----
namespace object_type {
constexpr uint8_t EVENT_NOTIFICATION    = 0;
constexpr uint8_t EVENT_SYNCHRONIZATION = 1;
constexpr uint8_t MUTANT                = 2;
constexpr uint8_t PROCESS               = 3;
constexpr uint8_t QUEUE                 = 4;
constexpr uint8_t SEMAPHORE             = 5;
constexpr uint8_t THREAD                = 6;
constexpr uint8_t TIMER_NOTIFICATION    = 8;
constexpr uint8_t TIMER_SYNCHRONIZATION = 9;
constexpr uint8_t APC                   = 18;
constexpr uint8_t DPC                   = 19;
} // namespace object_type

// ---- Structure layouts (byte offsets) ----

// DISPATCHER_HEADER: the start of every waitable object.
namespace dispatcher_header {
constexpr uint32_t TYPE           = 0x00;   // UCHAR
constexpr uint32_t ABSOLUTE_TIME  = 0x01;   // UCHAR (Absolute)
constexpr uint32_t SIZE           = 0x02;   // UCHAR, in dwords
constexpr uint32_t INSERTED       = 0x03;   // UCHAR
constexpr uint32_t SIGNAL_STATE   = 0x04;   // LONG
constexpr uint32_t WAIT_LIST_HEAD = 0x08;   // LIST_ENTRY
constexpr uint32_t BYTES          = 0x10;
} // namespace dispatcher_header

// KDPC
namespace kdpc {
constexpr uint32_t TYPE              = 0x00;   // UCHAR (object_type::DPC)
constexpr uint32_t INSERTED          = 0x02;   // UCHAR
constexpr uint32_t DPC_LIST_ENTRY    = 0x04;   // LIST_ENTRY
constexpr uint32_t DEFERRED_ROUTINE  = 0x0C;
constexpr uint32_t DEFERRED_CONTEXT  = 0x10;
constexpr uint32_t SYSTEM_ARGUMENT1  = 0x14;
constexpr uint32_t SYSTEM_ARGUMENT2  = 0x18;
constexpr uint32_t BYTES             = 0x1C;
} // namespace kdpc

// KTIMER
namespace ktimer {
constexpr uint32_t HEADER            = 0x00;   // DISPATCHER_HEADER
constexpr uint32_t DUE_TIME          = 0x10;   // ULARGE_INTEGER
constexpr uint32_t TIMER_LIST_ENTRY  = 0x18;   // LIST_ENTRY
constexpr uint32_t DPC               = 0x20;   // PKDPC
constexpr uint32_t PERIOD            = 0x24;   // LONG, ms
constexpr uint32_t BYTES             = 0x28;
} // namespace ktimer

// KPCR (FS:0), starting with its NT_TIB, and the KPRCB inside it.
namespace kpcr {
constexpr uint32_t EXCEPTION_LIST    = 0x00;   // NtTib.ExceptionList
constexpr uint32_t STACK_BASE        = 0x04;   // NtTib.StackBase
constexpr uint32_t STACK_LIMIT       = 0x08;   // NtTib.StackLimit
constexpr uint32_t NT_TIB_SELF       = 0x18;   // NtTib.Self
constexpr uint32_t SELF_PCR          = 0x1C;
constexpr uint32_t PRCB              = 0x20;   // PKPRCB (-> PRCB_DATA)
constexpr uint32_t PRCB_DATA         = 0x28;   // KPRCB
constexpr uint32_t CURRENT_THREAD    = 0x28;   // KPRCB.CurrentThread
} // namespace kpcr

// KTHREAD (the fields the kernel's thread setup fills)
namespace kthread {
constexpr uint32_t STACK_BASE        = 0x1C;
constexpr uint32_t STACK_LIMIT       = 0x20;
constexpr uint32_t TLS_DATA          = 0x28;
} // namespace kthread

// KMUTANT
namespace kmutant {
constexpr uint32_t HEADER            = 0x00;   // DISPATCHER_HEADER
constexpr uint32_t MUTANT_LIST_ENTRY = 0x10;   // LIST_ENTRY
constexpr uint32_t OWNER_THREAD      = 0x18;   // PKTHREAD
constexpr uint32_t ABANDONED         = 0x1C;   // BOOLEAN
constexpr uint32_t BYTES             = 0x20;
} // namespace kmutant

} // namespace xboxkrnl
