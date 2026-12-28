#pragma once
// ---------------------------------------------------------------------------
// jit_helpers.hpp — Declarations for extern "C" helpers called from JIT code.
//
// These functions are defined in jit_helpers.cpp and called directly from
// host code emitted by the trace builder. They use C linkage so the JIT
// can emit CALL rel32 to their addresses without C++ name mangling.
// ---------------------------------------------------------------------------

#include "context.hpp"
#include <cstdint>

struct Executor;

extern "C" {

// MMIO slow-path dispatch (called from hot-patched fastmem sites).
// `dst` is the destination register index, optionally ORed with MMIO_READ_*
// flags for MOVZX/MOVSX: without them, sub-dword reads merge into the
// register like MOV AL/AX,[mem].
void     mmio_dispatch_read(GuestContext* ctx, uint32_t pa,
                            uint32_t dst, uint32_t size_bytes);
void     mmio_dispatch_write(GuestContext* ctx, uint32_t pa,
                             uint32_t src_gp_idx, uint32_t size_bytes);
void     mmio_dispatch_write_imm(GuestContext* ctx, uint32_t pa,
                                 uint32_t imm_val, uint32_t size_bytes);

// VA→PA page-table walk (called from JIT when paging is enabled).
uint32_t translate_va_jit(GuestContext* ctx, uint32_t va, uint32_t is_write);

// MemoryMode::handlers: map guest PA `pa` to an offset from fastmem_base
// for one [R12+R14] access.  `access` packs the size in bytes (bits 0-15),
// MEM_ACCESS_READ and MEM_ACCESS_WRITE.  RAM resolves to itself (RAM under
// an identity remap: to its physical view); anything else to the bounce
// buffer, filled from MMIO first if the access reads.
uint64_t mem_resolve(GuestContext* ctx, uint32_t pa, uint32_t access);
// Fastmem: mem_resolve for a registered MMIO page, else pa (the direct access).
uint64_t mem_resolve_mmio(GuestContext* ctx, uint32_t pa, uint32_t access);
// Write an outstanding bounce-buffer store back (MMIO, or both pages of a
// page-straddling access).
void     mem_commit(GuestContext* ctx);
// Paging: an access to linear `va` that crosses a page boundary.  Translates
// both pages (on #PF sets stop_reason and returns 0).  Returns the offset
// from fastmem_base to use for [R12+R14]: the first physical byte when the
// pages are physically contiguous, else the bounce buffer, which then holds
// both parts (filled first if the access reads).
uint64_t mem_access_split(GuestContext* ctx, uint32_t va, uint32_t access);

// PUSHFD / POPFD helpers.
void     pushfd_helper(GuestContext* ctx, uint32_t eflags_val);
uint32_t popfd_helper(GuestContext* ctx);
void     pushfw_helper(GuestContext* ctx, uint32_t eflags_val);
uint32_t popfw_helper(GuestContext* ctx, uint32_t cur_eflags);

// Guest memory helpers (paging-aware, used by complex instructions).
uint32_t read_guest_mem32(GuestContext* ctx, uint32_t addr);
void     write_guest_mem32(GuestContext* ctx, uint32_t addr, uint32_t val);

// ESP-related helpers (ESP is not in a host register).
void     push_esp_helper(GuestContext* ctx);
uint32_t if_inline_helper(GuestContext* ctx, uint32_t arg);
void     fpu_pointers_clear_helper(GuestContext* ctx);
void     push16_helper(GuestContext* ctx, uint32_t value);
void     push16_reg_helper(GuestContext* ctx, uint32_t reg);
void     pop16_reg_helper(GuestContext* ctx, uint32_t reg);
void     pop_esp_helper(GuestContext* ctx);

// Complex instruction helpers.
void     pushad_helper(GuestContext* ctx, uint32_t size);   // size 4: PUSHAD, 2: PUSHA
void     popad_helper(GuestContext* ctx, uint32_t size);
void     enter_helper(GuestContext* ctx, uint32_t alloc_size, uint32_t nesting, uint32_t size);
void     xlatb_helper(GuestContext* ctx);
void     rdtsc_helper(GuestContext* ctx, uint32_t pre);  // pre: the trace's cycles before it
void     iret_helper(GuestContext* ctx);
void     retf_helper(GuestContext* ctx, uint32_t extra_pop);

// String instruction helpers (return updated EFLAGS).
uint32_t string_movs_helper(GuestContext* ctx, uint32_t eflags,
                             uint32_t elem_size, uint32_t rep_mode);
uint32_t string_stos_helper(GuestContext* ctx, uint32_t eflags,
                             uint32_t elem_size, uint32_t rep_mode);
uint32_t string_lods_helper(GuestContext* ctx, uint32_t eflags,
                             uint32_t elem_size, uint32_t rep_mode);
uint32_t string_cmps_helper(GuestContext* ctx, uint32_t eflags,
                             uint32_t elem_size, uint32_t rep_mode);
uint32_t string_scas_helper(GuestContext* ctx, uint32_t eflags,
                             uint32_t elem_size, uint32_t rep_mode);

} // extern "C"
