#pragma once
// ---------------------------------------------------------------------------
// nv2a_shaders.hpp — Precompiled SPIR-V shaders for NV2A rendering.
//
// SPIR-V is compiled offline at build time (GLSL → glslangValidator → .spv
// → C uint32_t array header).  No runtime shader compilation needed.
// ---------------------------------------------------------------------------

#include <cstdint>

// Generated headers (in ${CMAKE_BINARY_DIR}/shaders/ — added to include path)
#include "pushbuf_parse.comp.glsl.h"
#include "surface.comp.glsl.h"
#include "scanout.vert.glsl.h"
#include "scanout.frag.glsl.h"
#include "nv2a_draw.vert.glsl.h"
#include "nv2a_draw.frag.glsl.h"
#include "nv2a_draw.frag.portable.h"     // without the pixel interlock
#include "nv2a_draw.frag.hostimg.h"      // with the texture cache's host images
#include "nv2a_draw.vert.vxf.h"          // stream vertices from the pre-transform pass
#include "nv2a_vxf.comp.s8.h"           // the pre-transform pass per vertex program (nv2a_vxf_spec.glsl)
#include "nv2a_vxf.comp.s16.h"
#include "nv2a_vxf.comp.s32.h"
#include "nv2a_vxf.comp.s64.h"
#include "nv2a_vxf.comp.s136.h"
#include "nv2a_vxf.comp.glsl.h"          // vertex pre-transform pass
#include "texdecode.comp.glsl.h"          // the decoded-texture cache's decode pass
