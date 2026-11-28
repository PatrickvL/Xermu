#pragma once
// ---------------------------------------------------------------------------
// nv2a_vk_frame.hpp — connect the emulated NV2A (Nv2aState) to the GPU
// renderer: hand the PFIFO pusher registers to the GPU pusher and take them
// back, and derive the scanout display mode.
// ---------------------------------------------------------------------------

#include "gpu/nv2a_vk_renderer.hpp"
#include "xbox/nv2a.hpp"
#include <cstdio>
#include <cstdlib>

namespace xbox {

// Run the GPU pusher over the pending push buffer, if any.  Makes the GPU
// the push buffer's only consumer (Nv2aState::gpu_pusher).
inline void run_gpu_pusher(Nv2aVkRenderer& r, Nv2aState& nv) {
    nv.gpu_pusher = true;
    auto& regs = nv.pfifo_regs;
    if (!(regs[pfifo::CACHE1_DMA_PUSH / 4] & pfifo::DMA_PUSH_ENABLE) ||
        !(regs[pfifo::CACHE1_PUSH0 / 4] & 1))
        return;
    Nv2aVkRenderer::PusherRegs p;
    p.dma_put     = regs[pfifo::CACHE1_DMA_PUT / 4];
    p.dma_get     = regs[pfifo::CACHE1_DMA_GET / 4];
    if (p.dma_put == p.dma_get) return;
    p.dma_base    = nv.resolve_dma_base();
    p.subroutine  = regs[pfifo::CACHE1_DMA_SUBROUTINE / 4];
    p.ramht       = regs[pfifo::RAMHT / 4];
    p.pramin_base = nv.pramin_ram_base;
    const uint32_t get_before = p.dma_get;
    r.render(p);
    static const bool trace = [] { const char* e = getenv("XERMU_GPU_PUSHER_TRACE"); return e && *e == '1'; }();
    if (trace) {
        auto* c = r.ctl();
        fprintf(stderr, "[gpu-pusher] base=0x%08X get 0x%08X -> 0x%08X put=0x%08X status=%u methods=%u draws=%u clears=%u errors=%u\n",
                p.dma_base, get_before, p.dma_get, p.dma_put, c->status, c->stat_methods,
                c->stat_draws, c->stat_clears, c->error);
        static int dumps = 0;
        if (nv.pramin_ram && dumps < 4 && p.dma_get != p.dma_put) {
            ++dumps;
            for (uint32_t a = get_before; a < p.dma_put && a < get_before + 0x1000; a += 4) {
                uint32_t v;
                memcpy(&v, nv.pramin_ram + ((p.dma_base + a) & 0x07FFFFFF), 4);
                fprintf(stderr, "%s%08X", (a - get_before) % 32 == 0 ? "\n  " : " ", v);
            }
            fprintf(stderr, "\n");
        }
    }
    regs[pfifo::CACHE1_DMA_SUBROUTINE / 4] = p.subroutine;
    if (p.ref_valid) regs[pfifo::CACHE1_REF / 4] = p.ref;
    if (p.pgraph_ref_valid) nv.pgraph_regs[0xB10 / 4] = p.pgraph_ref;
    nv.set_dma_get(p.dma_get);
}

// Scanout display mode.  From the HLE AvSetDisplayMode values (D3D format
// and pitch); the height follows from the width (NTSC/HD modes).
struct DisplayMode {
    uint32_t start = 0, width = 640, height = 480, pitch = 640 * 4;
    Nv2aVkRenderer::DisplayFormat format = Nv2aVkRenderer::DisplayFormat::X8R8G8B8;
    uint32_t bpp() const { return format == Nv2aVkRenderer::DisplayFormat::X8R8G8B8 ? 4 : 2; }
};

inline DisplayMode display_mode(const Nv2aState& nv) {
    DisplayMode m;
    m.start = nv.pcrtc_regs[pcrtc::START / 4];
    switch (nv.av_format) {
    case 0x05: case 0x11:   // (LIN_)R5G6B5
        m.format = Nv2aVkRenderer::DisplayFormat::R5G6B5; break;
    case 0x03: case 0x1C:   // (LIN_)X1R5G5B5
        m.format = Nv2aVkRenderer::DisplayFormat::X1R5G5B5; break;
    default:                // (LIN_)X8R8G8B8 / A8R8G8B8
        break;
    }
    if (nv.av_pitch) {
        m.pitch = nv.av_pitch;
        m.width = nv.av_pitch / m.bpp();
        m.height = m.width >= 1920 ? 1080 : m.width >= 1280 ? 720 : 480;
    } else {
        m.pitch = m.width * m.bpp();
    }
    return m;
}

inline void update_display(Nv2aVkRenderer& r, const Nv2aState& nv) {
    DisplayMode m = display_mode(nv);
    r.set_display(m.start, m.width, m.height, m.pitch, m.format);
}

} // namespace xbox
