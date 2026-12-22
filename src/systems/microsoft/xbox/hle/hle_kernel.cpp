// The HLE kernel call (hle_kernel.hpp), compiled once into xermu_machine.
// (hle_kernel.hpp needs the machine declared first, as bootstrap.hpp has it.)
#include "systems/microsoft/xbox/xbox.hpp"
#include "systems/microsoft/xbox/hle/hle_kernel.hpp"

namespace xbe {

bool default_hle_handler(Executor& exec, uint32_t ordinal, void* user) {
    auto* heap = static_cast<XbeHeap*>(user);
    heap->ram_view = exec.phys;
    heap->ram_view_size = exec.ram_size;
    const bool r = hle_handler_body(exec, ordinal, user);
    const uint32_t count = (uint32_t)(heap->objects.size() + heap->fs.handle_count() + heap->symlinks.size());
    const uint32_t pa = KDATA_ObpObjectHandleTable();
    if (pa + 4 <= exec.ram_size) memcpy(exec.phys + pa, &count, 4);
    return r;
}

} // namespace xbe
