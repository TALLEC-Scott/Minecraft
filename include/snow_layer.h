#pragma once

// Snow layer (SNOW_LAYER): a 2/16-block slab of snow lying on the top of a
// block, like Minecraft's single snow layer. Snowy columns (tundra, snow
// caps) get one on their topmost block in generation, ground or tree tops
// alike (terrain_fill.cpp).
//
// It is a BF_CROSS block: no collision (you walk through it, as through
// Minecraft's one-layer snow), no light or AO blocking, meshed in the
// plants' pass (drawn without face culling). Packed vertices only hold
// half-block positions and 0/1 UVs, so the meshers emit a block-sized box
// and vert.shd lowers its top to SNOW_LAYER_HEIGHT and squeezes the side
// texture to match (texture layer block_layers::SNOW_LAYER_LAYER).

#include <algorithm>
#include <cstdint>
#include <utility>

#include "cube.h"

namespace snow_layer {

// Height of the slab in blocks (vert.shd hard-codes 1 - this = 0.875).
inline constexpr float HEIGHT = 0.125f;

// Faces the meshers emit, FACE_DEFS order: 0 +Z, 1 -Z, 2 -X, 3 +X, 4 +Y.
// No bottom: it lies on the block below.
inline constexpr int FACE_COUNT = 5;
inline constexpr int NEIGHBOR[4][3] = {{0, 0, 1}, {0, 0, -1}, {-1, 0, 0}, {1, 0, 0}};

// A side is drawn unless the neighbour hides it: an opaque block, or
// another snow layer (a snowfield is one flat sheet).
inline bool sideVisible(block_type neighbor) {
    return neighbor != SNOW_LAYER && !hasFlag(neighbor, BF_OPAQUE);
}

// Generation: may a snow layer rest on top of block `t`? Solid ground and
// leaves, but not ice (Minecraft keeps it bare) or plants.
inline bool canRestOn(block_type t) {
    return hasFlag(t, BF_SOLID) && t != ICE && t != CACTUS;
}

// Grass under snow shows a snowy side (white fringe, texture layer
// block_layers::GRASS_SNOW_SIDE_LAYER), as in Minecraft: a side face (0..3)
// of a grass block with a snow layer or a snow block on top.
inline bool snowySide(block_type bt, int face, block_type above) {
    return bt == GRASS && face < 4 && (above == SNOW_LAYER || above == SNOW);
}
// The greedy meshers carry it in the face mask (above any block_type) and
// in the merge key (above its water bits), so snowy and plain sides never
// merge.
inline constexpr int SNOWY_SIDE_MASK_FLAG = 1 << 8;
inline constexpr int SNOWY_SIDE_KEY_BIT = 1 << 26;

// The block whose step sound plays under the player: a snow layer in the
// feet cell crunches over whatever it lies on.
inline block_type stepSurface(block_type ground, block_type feet) {
    return feet == SNOW_LAYER ? feet : ground;
}

// Does the ray origin + t * dir (t in [0, maxT]) cross the slab of a snow
// layer in block `cell` (blocks are centred on integers)? Slab test against
// [cell - 0.5, cell + 0.5] with the top at cell.y - 0.5 + HEIGHT.
inline bool rayHitsSlab(const float origin[3], const float dir[3], const int cell[3], float maxT) {
    float lo[3], hi[3];
    for (int i = 0; i < 3; ++i) {
        lo[i] = static_cast<float>(cell[i]) - 0.5f;
        hi[i] = static_cast<float>(cell[i]) + 0.5f;
    }
    hi[1] = lo[1] + HEIGHT;
    float t0 = 0.0f, t1 = maxT;
    for (int i = 0; i < 3; ++i) {
        if (dir[i] == 0.0f) {
            if (origin[i] < lo[i] || origin[i] > hi[i]) return false;
            continue;
        }
        float a = (lo[i] - origin[i]) / dir[i], b = (hi[i] - origin[i]) / dir[i];
        if (a > b) std::swap(a, b);
        t0 = std::max(t0, a);
        t1 = std::min(t1, b);
        if (t0 > t1) return false;
    }
    return true;
}

// Ambient occlusion (0 darkest .. 3 open) of the slab top's corners, in
// faceCorners(+Y) order, from the blocks beside the layer at its own height:
// what the top face of the block under it would get, so a snowfield keeps
// the soft shadows at the foot of steps and walls. `occluder(x, y, z)` is
// the meshers' AO opacity (isAOOccluder) at chunk-local coordinates.
template <typename Occluder> void topCornerAO(int x, int y, int z, Occluder occluder, uint8_t out[4]) {
    static constexpr int SIGN[4][2] = {{-1, -1}, {-1, 1}, {1, 1}, {1, -1}};
    for (int i = 0; i < 4; ++i) {
        const int sx = SIGN[i][0], sz = SIGN[i][1];
        const int s1 = occluder(x + sx, y, z) ? 1 : 0, s2 = occluder(x, y, z + sz) ? 1 : 0;
        const int cr = occluder(x + sx, y, z + sz) ? 1 : 0;
        out[i] = static_cast<uint8_t>((s1 && s2) ? 0 : 3 - (s1 + s2 + cr));
    }
}

// Corners of face `f` (above) of the block-sized box around the block
// centred at (wx, wy, wz), corners 0, 3 at the bottom and 1, 2 at the top
// for the sides (UV v = 1 on top, which vert.shd lowers).
inline void faceCorners(float wx, float wy, float wz, int f, float p[4][3]) {
    const float x0 = wx - 0.5f, x1 = wx + 0.5f, y0 = wy - 0.5f, y1 = wy + 0.5f, z0 = wz - 0.5f, z1 = wz + 0.5f;
    const float c[5][4][3] = {
        {{x0, y0, z1}, {x0, y1, z1}, {x1, y1, z1}, {x1, y0, z1}}, // +Z
        {{x1, y0, z0}, {x1, y1, z0}, {x0, y1, z0}, {x0, y0, z0}}, // -Z
        {{x0, y0, z0}, {x0, y1, z0}, {x0, y1, z1}, {x0, y0, z1}}, // -X
        {{x1, y0, z1}, {x1, y1, z1}, {x1, y1, z0}, {x1, y0, z0}}, // +X
        {{x0, y1, z0}, {x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}}, // +Y
    };
    for (int i = 0; i < 4; ++i)
        for (int k = 0; k < 3; ++k) p[i][k] = c[f][i][k];
}

} // namespace snow_layer
