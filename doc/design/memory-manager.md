# Physical memory manager: behaviour of the stock kernel

This is a behaviour spec of how the retail kernel (version 1.0.4627) hands out and
takes back physical pages. The HLE kernel (`hle_phys_pages.hpp` and `XbeHeap`)
and oxkrnl (`oxkrnl/src/mm.cpp`) follow it. Each kernel implements it in its
own style, with its own kernel APIs.

The facts come from a clean-room study of a 4627 kernel image that a user supplied:

- its code, read for behaviour;
- traces of it running under Xermu (PFN database dumps around allocations while
  titles start).

No kernel bytes or listings are in this repository. nboxkrnl was read only to check
terms; none of its code was used.

Sizes are for a 64 MB console. Pages are 4 KB, and "page N" is physical address
N * 0x1000.

## Page frame database

There is one 32-bit entry per physical page. The array lives in the top 16 pages of
RAM (pages 0x3FF0-0x3FFF) and is mapped at 0x83FF0000. An entry has one of three
forms.

- **Free.** Bits 0 and 16 are clear. The low and high 16-bit halves link the page
  into its free list (next and previous, see below).

- **Mapped through the contiguous view** (contiguous memory, the kernel image, the
  database itself, NV2A instance memory). Bit 0 is set, and the entry is the page's
  PTE value: frame number, valid bit, caching bits, protection.

  - Bit 9 marks the last page of a contiguous allocation.
  - Bit 10 marks a page kept across a quick reboot (MmPersistContiguousMemory).
- **Busy** (any other page in use). Bit 16 is set and bit 0 is clear.
  - Bits 0-15: lock count, in steps of 2.
  - Bits 18-27: the index of the page's PTE within its page table.
  - Bits 28-31: the busy type:

| type | use |
| --- | --- |
| 0 | unknown: the kernel's own permanent pages |
| 1 | kernel stack |
| 2 | page table of the user range |
| 3 | page table of the system range |
| 4 | pool |
| 5 | virtual memory (NtAllocateVirtualMemory, not executable) |
| 6 | system memory (MmAllocateSystemMemory) |
| 7 | image: virtual memory committed executable, which is how the XBE loader commits the image |
| 8 | file system cache |

The kernel counts the pages in use per busy type, and the free pages, for
MmQueryStatistics.

## Free lists

- There are 32 free lists, one per page colour (`colour = page & 31`). Each list is
  doubly linked through the entries.

  - A link holds `(page >> 5) * 2`. Together with the colour, that identifies the page.
  - Links are always even, so a free entry never has bit 0 or bit 16 set.
  - 0xFFFE marks the end of a list.
  - Each list has a head word and a tail word.
- **Taking any page:** start at a colour cursor, move to the next non-empty list,
  take its head page, then set the cursor to that colour + 1. With untouched,
  ascending lists, consecutive requests therefore get consecutive ascending pages.

- **Giving a page back:** the page goes to the head or the tail of its colour's list.
  - Head (reused next): pages of system memory, stacks, pool and virtual memory when
    they are freed, and instance-memory pages a smaller MmClaimGpuInstanceMemory
    releases.

  - Tail (reused last): contiguous memory freed by MmFreeContiguousMemory, and every
    page when the lists are first built.

## Initial layout

**Cold boot:** the free lists are built by walking these pages in ascending order and
adding each one at the tail of its list:

- pages 0x00-0x0F;
- the pages from the end of the kernel image up to page 0x3FE0.

The following are never in the lists. They are entered in contiguous-view form:

- the kernel image (from page 0x10);
- NV2A instance memory (pages 0x3FE0-0x3FEF);
- the database (pages 0x3FF0-0x3FFF).

Page 0x0F is taken at once for the kernel's own use.

**Quick reboot (title launch; that this path runs at XLaunchNewImage is inferred, not traced):** every entry is walked in ascending
order. Each page goes back at the tail of its list, except:

- contiguous-view pages marked persistent (bit 10);
- busy pages of type 0.

So at every title start the lists are ascending again. The title's image, its stacks
and its virtual memory then fill RAM from the lowest free page upward.

Measured at Fable's first allocation:

- the kernel image and the persisted boot frame buffer sit below page 0x16A;
- the title's image pages run from page 0x16A upward;
- virtual memory and pool follow the image;
- everything from about page 0xA04 to page 0x3FDF is free.

## Contiguous memory: MmAllocateContiguousMemoryEx

Arguments: size, lowest and highest acceptable address, alignment, protection.

1. Turn the protection into PTE bits. An invalid protection fails.
   - Protection bit 0x800 is accepted and stripped.
2. Compute the page range and sizes.
   - Highest page = min(highest >> 12, 0x3FDF).
   - Lowest page = min(lowest >> 12, highest page).
   - Alignment in pages = alignment >> 12, or 1 if that is 0.
   - Pages = size rounded up to whole pages.
3. Fail if fewer pages are available than requested.
4. Search **top-down**. Start from the highest aligned window that ends at or below
   the highest page, and scan downward one page at a time.

   - A page is **acceptable** if its entry is not in contiguous-view form, and it is
     either free or busy with a lock count of 0.

   - An unacceptable page restarts the search at the next aligned window below it.
   - The first window of acceptable pages wins. The search fails below the lowest
     page.

   Busy pages count as acceptable. Locked pages and contiguous memory are the only
   obstacles.

5. Take the window in two passes:
   1. Remove every free page of the window from its free list.
   2. **Relocate** every busy page of the window (see below).

   Each page's entry then becomes its PTE in contiguous-view form, and the last page
   gets the end-of-allocation mark (bit 9).

6. With PAGE_NOCACHE or PAGE_WRITECOMBINE, the caches are flushed.
7. The result is `0x80000000 + first page * 0x1000`.

MmAllocateContiguousMemory(size) is the Ex call with range [0, 0xFFFFFFFF],
alignment 0 and PAGE_READWRITE.

MmFreeContiguousMemory walks pages from the given address up to and including the
marked last page. It adds each page at the **tail** of its list.

## Relocation

A busy page whose lock count is 0 can be moved, whatever its busy type:

- stacks, pool and system memory (mapped in the system range);
- virtual memory and image pages (mapped in the user range);
- page tables (found through the page directory);
- file system cache pages (found through the cache's table).

To move a page:

1. Find the PTE that maps it.
2. Take a new page with the colour cursor set to the old page's colour, so the
   replacement keeps the colour when that list has a page.

3. Copy the contents.
4. Point the PTE at the new page and give the new page the old entry (busy type,
   PTE index, lock count). Flush the TLB entry.

The kernel remaps the page itself, so callers keep their virtual addresses and
nothing else changes.

Halo depends on this. It claims [0x61000, 0x3A6000) and [0x3A6000, 0x19A6000) with
fixed ranges. Under the layout above, its own image pages already sit in those ranges
(inferred, not traced).

## Locking

- MmLockUnlockBufferPages(va, size, unlock) adds 2 (or subtracts 2) to the lock count
  of each page mapped in [va, va + size).

  - It does nothing for the contiguous view (0x80000000-0x8FFFFFFF) or for
    large-page mappings.

  - It reads the frame from each PTE without checking the valid bit.
- MmLockUnlockPhysicalPage(pa, unlock) does the same for one page, unless that page
  is in contiguous-view form.

Nothing else sets a lock count. Stacks, pool and system memory are allocated
unlocked.

## Paged allocations

All of these take their pages one at a time with "taking any page" above, in the
order of their PTEs, low address first:

- MmAllocateSystemMemory (type 6);
- pool pages (type 4);
- MmCreateKernelStack (type 1, with an unmapped guard PTE below the stack);
- NtAllocateVirtualMemory commits (type 5, or type 7 when the protection is
  executable);

- page tables (types 2 and 3, zeroed).

Virtual memory pages are zeroed unless MEM_NOZERO is given.

Freeing them (MmFreeSystemMemory, MmDeleteKernelStack, decommit, release) puts each
page at the **head** of its list.

## MmClaimGpuInstanceMemory

- NumberOfPaddingBytes is always 0x10000.
- MAXULONG claims all 16 instance pages.
- Otherwise, a smaller size than before frees the instance pages below the new size
  (those nearest page 0x3FE0). They go to the head of their lists, and the size is
  remembered.

## What follows for Xermu's kernels

- Paged memory fills RAM bottom-up and contiguous memory fills it top-down, with one
  free hole between them. A kernel that puts its own or the title's paged pages
  elsewhere splits that hole. Fable then fails its 6.54 MB contiguous request with
  15 MB free.

- A fixed-range claim over paged pages must move them, not fail or fall back.

- Known HLE deviation: a system allocation of more than one page (kernel stacks, the
  KPCR block, pool chunks, MmAllocateSystemMemory), and the XBE image's pages loaded
  at once (at boot, XeLoadSection), take one physically contiguous
  run, not one page at a time: the run page-by-page taking would give when there is
  one, else the lowest free run. The HLE's own code writes such
  blocks through one host pointer, which assumes their RAM is contiguous.
  Relocation moves the run as a whole (an image run with no free run that long: only
  its granules in the claimed window). A run that cannot move (a page of it locked, or
  no free run to move it to) is an obstacle like a locked page: the contiguous search
  goes on below it, where stock would have moved the window's pages one by one.
  While free memory is not fragmented, the
  placement matches stock. Once memory is fragmented, it can differ from stock, or
  the allocation can fail where stock would succeed.

- Known HLE deviation: the HLE loads the XBE image at other RAM than its virtual
  range, while the stock kernel has the image in the RAM at the same addresses. The
  free pages there are held in reserve: contiguous memory takes them like any free
  page, paged memory only once no other page is free. Titles that claim contiguous
  memory over their own image's range (Halo) thus find it free, as on stock. Without
  the reserve, the paged pages there are moved for that claim, and Halo stops with a
  divide error 3.7 guest seconds in (cause not found).

- Known oxkrnl deviations:
  - Database entries are 8 bytes, not 4.
  - The database sits in the highest free pages below the NV2A instance memory,
    not in pages 0x3FF0-0x3FFF.
  - The first 64 KB stay reserved.
  - Pool regions and the kernel's own tables are contiguous runs that never move,
    because the kernel reaches them through the contiguous view.
  - The IDE driver locks a DMA buffer's pages for the transfer. How the stock
    kernel guards them was not studied.
