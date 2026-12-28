#pragma once
#include "shader_code.h"
#include <cstring>

namespace directional_occlusion {
    // First 64 bits of the DXBC checksum. Further check the actual instructions
    // before relying on register allocation. Never repurpose the ambient RGB:
    // it carries irradiance, with the native scalar visibility in alpha.
    inline constexpr UINT64 ambient[] = {
        0x4ab1d75cce5f811eULL, 0x36c3fc28e5d33b43ULL, 0xa102e575d13fb885ULL,
        0x80940f256863ea9aULL, 0x931bed3c5e66b5c6ULL, 0xbe3d2067d403fecaULL,
    };
    inline constexpr UINT64 resolve[] = {
        0x5d6c4f1af3865617ULL, 0x5f1e6d49cec8e217ULL, 0x39b7195472738319ULL,
        0x70699c55b00c2222ULL, 0xba2e82d9b4fdae29ULL, 0xeb6f294b46a48036ULL,
        0x531f120ee0dc5237ULL, 0x3623bea0149b1f39ULL, 0xffd6d570b267ce3eULL,
        0xddc7fe41c3fa2c53ULL, 0x62c496987bd3e354ULL, 0x33f3f17ee3b7905dULL,
        0xc056b16b2c859c62ULL, 0x83ef2dfd0bfc2866ULL, 0x886502fde0d04a69ULL,
        0x490b10984be0ae75ULL, 0xbd3c6c6d8f537a78ULL, 0xf4e5f86f36d4d881ULL,
        0x4dcb7852c85d2a95ULL, 0xba63a2e38ae30797ULL, 0x0c6de471490c7ca4ULL,
        0x33c92ac1ae4d0eb0ULL, 0x549532cb049553baULL, 0xcec2a45cb84ac3bbULL,
        0x585955a5ebc473bdULL, 0xf8c976b94b5c70ccULL, 0x1f296ad9e0ff9acfULL,
        0x2e2e1cbc0dd915d2ULL, 0xe2d026474ac0cbd6ULL, 0x73a905b559cac7d9ULL,
        0x912bdfef877612dfULL, 0xe1a84f362a620ae8ULL, 0xf549f36bb7412ceeULL,
        0x80ad6b303832fdf3ULL, 0xc3c4edc7401182f4ULL, 0x3589d953309bf6feULL,
    };

    inline Numbers patch(const void* data, SIZE_T size, bool bentNormals, bool specularOcclusion) {
        if (!data || size < 32 || std::memcmp(data, "DXBC", 4)) return {};
        UINT64 id;
        std::memcpy(&id, static_cast<const BYTE*>(data) + 4, sizeof id);
        bool ps = false, cs = false;
        if (bentNormals) for (auto key : ambient) ps |= key == id;
        if (specularOcclusion) for (auto key : resolve) cs |= key == id;
        if (!ps && !cs) return {};

        Numbers s = shader_read(data, size);
        if (s.empty() || s[6] != size) return {};
        const size_t code = shader_find_code(s);
        if (!code || s[code + 1] < 8 || s[code + 2] != (ps ? 0x50u : 0x50050u)) return {};
        const size_t end = shader_code_end(s, code);
        size_t resource = 0, temps = 0, insert = 0, product = 0;
        UINT direction = 0, reflection = 0;
        const UINT normal[] = {instruction(MAD, 9), 0x1000e2, 0, 0x100906, 2, 0x100e56, 1, 0x100906, 0};
        for (size_t i = code + 4, n; i < end; i += n) {
            n = shader_instruction_length(s, i, end);
            if (!n) return {};
            const UINT* p = &s[i];
            if (p[0] == 0x04001858 && !resource) resource = i; // dcl_resource_texture2d
            if (p[0] == instruction(DECLARE_TEMPORARIES, 2)) temps = i;
            if (ps) {
                if (n == 9 && !std::memcmp(p, normal, sizeof normal)) insert = i + n;
            } else if (n == 13 && p[0] == 0x8d000048 && p[1] == 0x80000182 && p[10] == 0) {
                // Reflection before the environment cube lookup, in XZY world axes.
                insert = i;
                direction = p[5];
                reflection = p[6];
            } else if (insert && n == 9 && p[0] == instruction(MAD, 9) && p[1] == 0x100022 &&
                       p[3] == 0x10002a && p[4] == 3 && p[6] == 0x3f780000 && p[8] == 0x3c800000) {
                // BRDF lookup Y = smoothness (r3.z) * 31/32 + 1/64.
                product = i + n;
            }
        }
        if (!resource || !temps || !insert || resource >= temps || temps >= insert) return {};
        const UINT a = s[temps + 1]++, b = s[temps + 1]++;
        constexpr UINT xy = 0x100032, xyz = 0x100072, xyzw = 0x1000f2;
        constexpr UINT x = 0x100012, y = 0x100022, z = 0x100042;
        constexpr UINT sx = 0x10000a, sy = 0x10001a, sz = 0x10002a;
        constexpr UINT rgb = 0x100246, one = 0x3f800000;
        Numbers before;
        if (ps) {
            // Same normalized UV and point sampler as the quaternion normal.
            const size_t first = temps + 2;
            if (first + 11 > insert || s[first] != 0x8b000045 || s[first + 3] != xyzw ||
                s[first + 4] != 0 || s[first + 5] != 0x101ae6 || s[first + 6] != 1) return {};
            before.assign(s.begin() + first, s.begin() + first + 11);
            before[4] = a;
            before[8] = 120;
        } else {
            if (!product || (direction != rgb && direction != 0x100346)) return {};
            for (UINT op : {72u, UINT(MAD), UINT(MUL)}) {
                if (product >= end || kind_of(s[product]) != op) return {};
                product += shader_instruction_length(s, product, end);
            }
            if (s[product - 7] != instruction(MUL, 7) || s[product - 6] != xyz) return {};
            // Reconstruct pixel-centre UV using OutputTextureSize.zw. Use the
            // native BRDF sampler at LOD zero, even for scaled SSBC surfaces.
            before = {
                instruction(86, 5), xy, a, 0x100046, 0, // utof
                instruction(ADD, 7), xy, a, 0x100046, a, 0x4001, 0x3f000000,
                instruction(MUL, 8), xy, a, 0x100046, a, 0x2080e6, 2, 5,
                0x8d000048, 0x800000c2, 0x155543, xyzw, a, 0x100046, a,
                0x107e46, 120, 0x106000, 1, 0x4001, 0
            };
        }
        // Raw RGB length is zero for an unbound SRV. Keep that predicate
        // separate from alpha: zero visibility is a legitimate sample.
        before.insert(before.end(), {
            instruction(16, 7), x, b, rgb, a, rgb, a, // dp3
            instruction(MAD, 9), xyz, a, rgb, a, 0x4001, 0x40000000, 0x4001, 0xbf800000
        });
        if (ps) {
            // The SH basis consumes (1,Y,Z,X). Preserve the surface normal
            // on open rock faces. Steer toward the bent direction only as
            // visibility falls, and normalize before evaluating irradiance.
            before.insert(before.end(), {
                instruction(ADD, 8), y, b, 0x8010003a, 0x41, a, 0x4001, one,
                instruction(MUL, 7), y, b, sy, b, 0x4001, 0x3f000000,
                instruction(ADD, 8), xyz, a, rgb, a, 0x80100276, 0x41, 0, // bent - r0.wyz
                instruction(MAD, 9), xyz, a, rgb, a, sy, b, 0x100276, 0,
                instruction(16, 7), y, b, rgb, a, rgb, a,
                instruction(52, 7), y, b, sy, b, 0x4001, 0x35800000, // max(length², epsilon)
                instruction(68, 5), y, b, sy, b, // rsq
                instruction(MUL, 7), xyz, a, rgb, a, sy, b,
                instruction(55, 9), 0x1000e2, 0, 0x100006, b, rgb, a, 0x100e46, 0
            });
        } else {
            // Native alpha already attenuates broad lobes. Narrow lobes lose
            // extra energy when the reflection points away from the open cone:
            // 1 - smoothness * (1 - visibility) * (1 - saturate(dot(R,B))).
            before.insert(before.end(), {
                instruction(16, 7) | 0x2000, y, b, direction, reflection, 0x100186, a,
                instruction(ADD, 8), z, b, 0x8010003a, 0x41, a, 0x4001, one,
                instruction(MUL, 7), z, b, sz, b, sz, 3,
                instruction(ADD, 7), y, b, sy, b, 0x4001, 0xbf800000,
                instruction(MAD, 9) | 0x2000, y, b, sy, b, sz, b, 0x4001, one,
                instruction(55, 9), y, b, sx, b, sy, b, 0x4001, one
            });
            const UINT target = s[product - 5];
            s.insert(s.begin() + product, {instruction(MUL, 7), xyz, target, rgb, target, 0x100556, b});
        }
        s.insert(s.begin() + insert, before.begin(), before.end());
        s.insert(s.begin() + resource, {0x04001858, 0x107000, 120, 0x5555});
        shader_finish(s, code, static_cast<UINT>(s.size() - size / 4));
        return s;
    }
}
