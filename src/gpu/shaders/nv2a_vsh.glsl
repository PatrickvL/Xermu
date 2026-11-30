// ---------------------------------------------------------------------------
// nv2a_vsh.glsl — interpreter of the NV2A transform program encoding (as in
// xemu's vsh.c), shared by the draw vertex shader and the GPU pusher (state
// shaders, LAUNCH_TRANSFORM_PROGRAM).
//
// The includer defines the constant memory access:
//   vec4 vsh_const(uint i);                          // c[i], i in 0..191
//   void vsh_const_write(uint i, vec4 v, uint mask); // constant output (orb 0)
// ---------------------------------------------------------------------------

vec4 r_regs[13];   // r0..r11, r12 = oPos alias
vec4 o_regs[16];
vec4 v_regs[16];
int a0;

uint fld(uvec4 w, uint word, uint bit, uint len) {
    return (w[word] >> bit) & ((1u << len) - 1u);
}

// Operand: mux 1 = temp, 2 = input, 3 = constant.
vec4 operand(uint mux, uint r, uint v, uint c, bool rel, uint neg, uint swz) {
    vec4 x;
    if (mux == 1u)      x = r_regs[min(r, 12u)];
    else if (mux == 2u) x = v_regs[v];
    // A0 from an infinite, NaN or huge ARL operand reads zero (see ARL).
    else if (rel && abs(a0) > 0x10000) x = vec4(0.0);
    else                x = vsh_const(uint(max(int(c) + (rel ? a0 : 0), 0)));
    x = vec4(x[(swz >> 6) & 3u], x[(swz >> 4) & 3u], x[(swz >> 2) & 3u], x[swz & 3u]);
    return neg != 0u ? -x : x;
}

// The NV2A's multiplier: anything times zero is zero, also infinity and
// NaN (D3D vertex programs rely on it, e.g. 0 · inf lighting terms).
vec4 hw_mul(vec4 a, vec4 b) {
    vec4 p = a * b;
    return mix(p, vec4(0.0), bvec4(a.x == 0.0 || b.x == 0.0, a.y == 0.0 || b.y == 0.0,
                                   a.z == 0.0 || b.z == 0.0, a.w == 0.0 || b.w == 0.0));
}
float hw_dot3(vec3 a, vec3 b) { vec4 p = hw_mul(vec4(a, 0.0), vec4(b, 0.0)); return p.x + p.y + p.z; }
float hw_dot4(vec4 a, vec4 b) { vec4 p = hw_mul(a, b); return p.x + p.y + p.z + p.w; }

void write_masked(inout vec4 dst, vec4 v, uint mask) {
    if ((mask & 8u) != 0u) dst.x = v.x;
    if ((mask & 4u) != 0u) dst.y = v.y;
    if ((mask & 2u) != 0u) dst.z = v.z;
    if ((mask & 1u) != 0u) dst.w = v.w;
}

void run_program(uint start) {
    [[dont_unroll]] for (uint slot = start; slot < 136u; slot++) {
        uint b = VS_PROGRAM_DW + slot * 4u;
        uvec4 w = uvec4(gpu.data[b], gpu.data[b + 1u], gpu.data[b + 2u], gpu.data[b + 3u]);
        uint ilu = fld(w, 1u, 25u, 3u), mac = fld(w, 1u, 21u, 4u);
        uint cidx = fld(w, 1u, 13u, 8u), vidx = fld(w, 1u, 9u, 4u);
        bool rel = fld(w, 3u, 1u, 1u) != 0u;
        uint a_swz = fld(w, 1u, 0u, 8u);
        uint b_swz = fld(w, 2u, 17u, 8u);
        uint c_swz = fld(w, 2u, 2u, 8u);
        vec4 A = operand(fld(w, 2u, 26u, 2u), fld(w, 2u, 28u, 4u), vidx, cidx, rel, fld(w, 1u, 8u, 1u), a_swz);
        vec4 B = operand(fld(w, 2u, 11u, 2u), fld(w, 2u, 13u, 4u), vidx, cidx, rel, fld(w, 2u, 25u, 1u), b_swz);
        uint c_r = (fld(w, 2u, 0u, 2u) << 2) | fld(w, 3u, 30u, 2u);
        vec4 C = operand(fld(w, 3u, 28u, 2u), c_r, vidx, cidx, rel, fld(w, 2u, 10u, 1u), c_swz);

        vec4 m = vec4(0.0);
        switch (mac) {
        case 1u:  m = A; break;                                     // MOV
        case 2u:  m = hw_mul(A, B); break;                          // MUL
        case 3u:  m = A + C; break;                                 // ADD
        case 4u:  m = hw_mul(A, B) + C; break;                      // MAD
        case 5u:  m = vec4(hw_dot3(A.xyz, B.xyz)); break;           // DP3
        case 6u:  m = vec4(hw_dot3(A.xyz, B.xyz) + B.w); break;     // DPH
        case 7u:  m = vec4(hw_dot4(A, B)); break;                   // DP4
        case 8u:  m = vec4(1.0, hw_mul(A.yyyy, B.yyyy).y, A.z, B.w); break; // DST
        case 9u:  m = min(A, B); break;                             // MIN
        case 10u: m = max(A, B); break;                             // MAX
        case 11u: m = vec4(lessThan(A, B)); break;                  // SLT
        case 12u: m = vec4(greaterThanEqual(A, B)); break;          // SGE
        case 13u:                                                   // ARL
            // Infinite, NaN and huge operands make A0-relative constant
            // reads return zero (Vertex_shader_exceptional_ILU ARL page:
            // inf, NaN, ±MAX); int() of them is undefined in GLSL.
            a0 = (floatBitsToUint(A.x) & 0x7FFFFFFFu) >= 0x4B000000u ? 0x40000000
               : int(floor(A.x + 0.001));
            break;
        default: break;
        }
        vec4 il = vec4(0.0);
        switch (ilu) {
        case 1u: il = C; break;                                     // MOV
        case 2u: il = vec4(1.0 / C.x); break;                       // RCP
        case 3u: {                                                  // RCC
            float v = 1.0 / C.x;
            float av = clamp(abs(v), 5.42101e-20, 1.884467e+19);
            il = vec4(v < 0.0 ? -av : av);
            break;
        }
        case 4u: il = vec4(inversesqrt(abs(C.x))); break;           // RSQ
        case 5u: {                                                  // EXP
            float f = floor(C.x);
            il = vec4(exp2(f), C.x - f, exp2(C.x), 1.0);
            break;
        }
        case 6u: {                                                  // LOG
            float a = abs(C.x);
            float ninf = uintBitsToFloat(0xFF800000u);
            float e = a != 0.0 ? floor(log2(a)) : ninf;
            il = vec4(e, a != 0.0 ? a / exp2(e) : 1.0, a != 0.0 ? log2(a) : ninf, 1.0);
            break;
        }
        case 7u: {                                                  // LIT
            // (power 0 gives 1, also for a zero base)
            float d = max(C.x, 0.0);
            float p = clamp(C.w, -127.9961, 127.9961);
            float y = max(C.y, 0.0);
            float s = C.x > 0.0 ? (p == 0.0 ? 1.0 : exp2(p * log2(y))) : 0.0;
            il = vec4(1.0, d, s, 1.0);
            break;
        }
        default: break;
        }

        uint mac_mask = fld(w, 3u, 24u, 4u), ilu_mask = fld(w, 3u, 16u, 4u);
        uint out_r = fld(w, 3u, 20u, 4u);
        // Temporary r12 is oPos: writing it writes the position output.
        bool mac_writes = mac != 0u && mac != 13u;
        if (mac_writes && mac_mask != 0u && out_r <= 12u) {
            write_masked(r_regs[out_r], m, mac_mask);
            if (out_r == 12u) o_regs[0] = r_regs[12];
        }
        if (ilu != 0u && ilu_mask != 0u) {
            // When the MAC unit is busy too (any MAC op, even one that only
            // writes an output register), the ILU's temp destination is r1.
            uint ir = mac != 0u ? 1u : out_r;
            if (ir <= 12u) {
                write_masked(r_regs[ir], il, ilu_mask);
                if (ir == 12u) o_regs[0] = r_regs[12];
            }
        }
        uint o_mask = fld(w, 3u, 12u, 4u);
        if (o_mask != 0u) {
            vec4 val = fld(w, 3u, 2u, 1u) == 0u ? m : il;
            uint addr = fld(w, 3u, 3u, 8u);
            if (fld(w, 3u, 11u, 1u) != 0u) {
                if ((addr & 0xFu) == 5u) {
                    // oFog is a scalar: any write mask writes its x.
                    o_regs[5].x = val.x;
                } else {
                    write_masked(o_regs[addr & 0xFu], val, o_mask);
                }
                if ((addr & 0xFu) == 0u) r_regs[12] = o_regs[0];
            } else {
                // Constant memory (state shaders), relative with A0X.
                vsh_const_write(uint(max(int(addr) + (rel ? a0 : 0), 0)), val, o_mask);
            }
        }
        if (fld(w, 3u, 0u, 1u) != 0u) break;   // final
    }
}
