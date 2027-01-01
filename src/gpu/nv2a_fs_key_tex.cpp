// nv2a_fs_key_tex.cpp — the texture stages' class words (nv2a_fs_key_tex.hpp):
// shaders/nv2a_tex_key.glsl compiled as C++ over the texel decode's format
// sets (nv2a_texdecode.glsl).
#include "nv2a_draw_record.hpp"
#include "nv2a_fs_key_tex.hpp"
#include "nv2a_texdecode_cpp.hpp"

namespace systems::inline microsoft::xbox {
namespace {

// Draw state snapshot / extension record fields (nv2a_common.glsl).
using namespace nv2a_rec;

struct TexKey : glsl::TexDecode {
    using uint = glsl::uint;   // (not glibc's ::uint, which Windows lacks)
#define CONST static constexpr
#include "shaders/nv2a_tex_key.glsl"
#undef CONST
};

} // namespace

uint32_t nv2a_tex_stage_key(const uint32_t* ds, const uint32_t* ext, unsigned stage, bool host_image) {
    TexKey k;   // (no state: the format sets only)
    uint32_t w = k.nv_tex_stage_key((ext[EXT_SHADER_STAGES] >> (stage * 5u)) & 0x1Fu, ds[DS_TEX_FORMAT + stage],
                                    ds[DS_TEX_CONTROL0 + stage], ds[DS_TEX_FILTER + stage]);
    if (host_image && k.nv_tex_host_ok(w, ext[EXT_TEX_ADDRESS + stage]))
        w |= TexKey::TK_HOST_IMAGE | (k.nv_tex_host_border(ext[EXT_TEX_ADDRESS + stage]) ? TexKey::TK_BORDER : 0u);
    if ((w >> TexKey::TK_GMODE_SHIFT) & 0x1Fu) w |= k.nv_tex_stage_inputs(stage, ext[EXT_STAGE_INPUT], ext[EXT_DOT_MAPPING]);
    return w;
}

bool nv2a_tex_samples(const uint32_t* ds, const uint32_t* ext, unsigned stage) {
    TexKey k;
    return k.nv_tex_samples((ext[EXT_SHADER_STAGES] >> (stage * 5u)) & 0x1Fu, ds[DS_TEX_CONTROL0 + stage]);
}

bool nv2a_tex_host_class(const uint32_t* ds, const uint32_t* ext, unsigned stage) {
    return (nv2a_tex_stage_key(ds, ext, stage, true) & TexKey::TK_HOST_IMAGE) != 0u;
}

bool nv2a_tex_lean_ok(uint32_t w) {
    TexKey k;
    return k.nv_tex_lean_ok(w);
}

} // namespace systems::xbox
