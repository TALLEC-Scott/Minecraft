#pragma once

// Fire, after Minecraft Java's FireBlock and LavaFluid (minecraft.wiki
// "Fire", "Block properties", "Lava"): which blocks burn and how readily,
// the spread odds, where fire may stand. Pure, so it is unit-tested;
// FireSpread (fire_spread.h) runs it against the world.
//
// Each flammable block has two values:
//  - ignite odds: how readily fire spreads into an air cell next to it;
//  - burn odds: how fast it burns away while fire is next to it.

#include <cstdint>

#include "cube.h"

namespace fire {

struct Flammability {
    int ignite = 0; // Minecraft's "encouragement"
    int burn = 0;   // Minecraft's "flammability"
};

inline Flammability flammability(block_type t) {
    switch (t) {
    // Logs and wood: catch slowly, burn slowly.
    case WOOD:
    case SPRUCE_LOG:
    case BIRCH_LOG:
    case ACACIA_LOG:
    case JUNGLE_LOG:
    case OAK_LOG_X:
    case OAK_LOG_Z:
        return {5, 5};
    case PLANKS:
        return {5, 20};
    case LEAVES:
    case SPRUCE_LEAVES:
    case BIRCH_LEAVES:
    case ACACIA_LEAVES:
    case JUNGLE_LEAVES:
    case RED_AUTUMN_LEAVES:
    case ORANGE_AUTUMN_LEAVES:
        return {30, 60};
    // Short plants and flowers: catch and burn fast.
    case TALL_GRASS:
    case FERN:
    case DANDELION:
    case POPPY:
    case OXEYE_DAISY:
    case CORNFLOWER:
    case ORANGE_TULIP:
    case BLUE_ORCHID:
    case DEAD_BUSH:
    case DOUBLE_TALL_GRASS:
    case DOUBLE_TALL_GRASS_TOP:
    case LARGE_FERN:
    case LARGE_FERN_TOP:
        return {60, 100};
    case VINE:
        return {15, 100};
    case TNT: // burning primes it (FireSpread)
        return {15, 100};
    default: // crafting tables don't burn in Minecraft either
        return {};
    }
}

inline bool isFlammable(block_type t) {
    return flammability(t).ignite > 0;
}

// Minecraft's fire age: 0..15, kept in the cell's state byte.
inline constexpr int MAX_AGE = 15;
// Scheduled tick: every 30 + rand(10) game ticks (20 TPS).
inline constexpr int TICK_BASE = 30;
inline constexpr int TICK_RANGE = 10;
// Difficulty in the spread formula (Normal).
inline constexpr int DIFFICULTY = 2;
// Burn-out chance per neighbour: 1 in this for the four sides, 1 in
// VERTICAL for above / below; humid biomes add HUMID_BURNOUT (fires there
// eat blocks more slowly).
inline constexpr int SIDE_BURNOUT = 300;
inline constexpr int VERTICAL_BURNOUT = 250;
inline constexpr int HUMID_BURNOUT = -50;

// The six neighbours, FACE_DEFS order (+Z, -Z, -X, +X, +Y, -Y).
inline constexpr int DIRS[6][3] = {{0, 0, 1}, {0, 0, -1}, {-1, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, -1, 0}};

// Ignite odds of an air cell: the best of its six neighbours'.
template <typename BlockAt> int igniteOddsAt(int x, int y, int z, BlockAt blockAt) {
    int best = 0;
    for (const auto& d : DIRS) {
        const Flammability f = flammability(blockAt(x + d[0], y + d[1], z + d[2]));
        if (f.ignite > best) best = f.ignite;
    }
    return best;
}

// Does any neighbour burn?
template <typename BlockAt> bool hasFlammableNeighbour(int x, int y, int z, BlockAt blockAt) {
    return igniteOddsAt(x, y, z, blockAt) > 0;
}

// Fire may stand on a solid block, or anywhere next to something flammable.
template <typename BlockAt> bool canStand(int x, int y, int z, BlockAt blockAt) {
    const block_type below = blockAt(x, y - 1, z);
    return (hasFlag(below, BF_SOLID) && !hasFlag(below, BF_LIQUID)) || hasFlammableNeighbour(x, y, z, blockAt);
}

// How a fire cell is drawn (Minecraft's fire models): standing flames when
// the block below holds it up; otherwise a flat sheet of flame against
// each flammable block beside it, like a vine on its side. Returns that
// side mask, bit b = the side at SHEET_SIDE[b] (vine.h SIDE order, so the
// meshers draw it with vine::quadCorners); 0 = standing flames.
inline constexpr int SHEET_SIDE[4][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 0, 1}, {0, 0, -1}};
template <typename BlockAt> uint8_t sideSheets(int x, int y, int z, BlockAt blockAt) {
    const block_type below = blockAt(x, y - 1, z);
    if (hasFlag(below, BF_SOLID) && !hasFlag(below, BF_LIQUID)) return 0;
    uint8_t mask = 0;
    for (int b = 0; b < 4; ++b)
        if (isFlammable(blockAt(x + SHEET_SIDE[b][0], y, z + SHEET_SIDE[b][2]))) mask |= static_cast<uint8_t>(1u << b);
    return mask; // none (held up from above only): standing flames too
}

// Minecraft's spread chance into an air cell with ignite odds `ignite`,
// from a fire of age `age`: (ignite + 40 + difficulty × 7) / (age + 30),
// halved in a humid biome. Compared against rand(limit) where limit is 100,
// plus 100 per block above the first one up.
inline int spreadOdds(int ignite, int age, bool humid) {
    if (ignite <= 0) return 0;
    int odds = (ignite + 40 + DIFFICULTY * 7) / (age + 30);
    if (humid) odds /= 2;
    return odds;
}
inline int spreadLimit(int dy) {
    return 100 + (dy > 1 ? (dy - 1) * 100 : 0);
}

// Age of fire that spreads or takes over a burnt block: age + rand(5) / 4.
inline int childAge(int age, int roll5) {
    const int a = age + roll5 / 4;
    return a > MAX_AGE ? MAX_AGE : a;
}

} // namespace fire
