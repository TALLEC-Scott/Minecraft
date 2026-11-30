#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>

// boost::hash_combine — distributes small-coordinate keys much better
// than xor-shift. Used by Vec2Hash, IVec3Hash, and anywhere else we
// need to hash a structured key.
inline void hashCombine(std::size_t& seed, int v) {
    std::hash<int> h;
    seed ^= h(v) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
}

// 6-connected neighbor offsets (±x, ±y, ±z). Shared by water simulation,
// light BFS, and anywhere else that walks face neighbors.
inline constexpr int DIRS_6[6][3] = {
    {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1},
};

#define RENDER_DISTANCE 16
#define CHUNK_SIZE 16
#define CHUNK_HEIGHT 128

// Mesher options (Settings screen). Atomic because mesh worker threads read
// them while the main thread applies settings; each mesh build snapshots
// them once at its start so a single build never mixes modes.
inline std::atomic<bool> g_greedyMeshing{true};
inline std::atomic<bool> g_fancyLeaves{true};
// Cave culling: per-section visibility BFS skips underground geometry
// the camera can't see. Toggleable for A/B benchmarking.
inline bool g_caveCulling = true;

enum block_type : uint8_t {
    AIR,
    GRASS,
    DIRT,
    STONE,
    COAL_ORE,
    BEDROCK,
    WATER,
    SAND,
    GLOWSTONE,
    WOOD,
    LEAVES,
    SNOW,
    GRAVEL,
    CACTUS,
    TNT,
    TALL_GRASS,
    DANDELION,
    POPPY,
    PLANKS,
    COBBLESTONE,
    CRAFTING_TABLE,
    LAVA,
    OBSIDIAN,
    TORCH,
    SPRUCE_LOG,
    SPRUCE_LEAVES,
    BIRCH_LOG,
    BIRCH_LEAVES,
    FERN,
    IRON_ORE,
    DIAMOND_ORE,
    OXEYE_DAISY,
    CORNFLOWER,
    OAK_LOG_X, // oak log lying along X (fallen logs); drops WOOD
    OAK_LOG_Z, // oak log lying along Z
    PODZOL,
    MOSSY_COBBLESTONE,
    ICE,
    SANDSTONE,
    DEAD_BUSH,
    ACACIA_LOG,
    ACACIA_LEAVES,
    JUNGLE_LOG,
    COARSE_DIRT,
    RED_AUTUMN_LEAVES,
    ORANGE_AUTUMN_LEAVES,
    ORANGE_TULIP,
    CLAY,
    BLUE_ORCHID,
    JUNGLE_LEAVES,
    VINE, // flat sheet against a block side; sides in the state byte (vine.h)
    // Two-block plants (double_plant.h): the lower half is the item / what
    // generation places, the upper half only ever sits on top of it.
    DOUBLE_TALL_GRASS,
    DOUBLE_TALL_GRASS_TOP,
    LARGE_FERN,
    LARGE_FERN_TOP,
    SNOW_LAYER, // 2/16-block slab of snow on top of a block (snow_layer.h)
    FIRE        // burning cell; age 0..15 in the state byte (fire_rules.h)
};
// Number of block_type values; keep FIRE (the last one) in sync.
// Values are saved in chunk files and level.dat: append only.
inline constexpr int BLOCK_TYPE_COUNT = static_cast<int>(FIRE) + 1;

// Values index tables (BIOME_DEFS in biome.cpp, mob spawn masks). Not saved
// (recomputed from the seed), so they may be reordered. One BiomeDef each.
enum Biome {
    BIOME_OCEAN,
    BIOME_BEACH,
    BIOME_PLAINS,
    BIOME_FOREST,
    BIOME_DESERT,
    BIOME_TUNDRA,
    BIOME_TAIGA,
    BIOME_JUNGLE,
    BIOME_SEASONAL_FOREST,
    BIOME_SWAMPLAND,
    BIOME_SAVANNA,
    BIOME_SHRUBLAND,
    BIOME_COUNT
};

// Tree trunks and canopies, for code that treats every wood type alike.
inline bool isLog(block_type t) {
    return t == WOOD || t == SPRUCE_LOG || t == BIRCH_LOG || t == OAK_LOG_X || t == OAK_LOG_Z || t == ACACIA_LOG ||
           t == JUNGLE_LOG;
}
inline bool isLeaves(block_type t) {
    return t == LEAVES || t == SPRUCE_LEAVES || t == BIRCH_LEAVES || t == ACACIA_LEAVES || t == RED_AUTUMN_LEAVES ||
           t == ORANGE_AUTUMN_LEAVES || t == JUNGLE_LEAVES;
}

// Water level encoding: bits 0-2 hold the flow level (0-7), bit 7 is the
// "falling" flag. Level 0 without the flag is a source (infinite). Level 0
// WITH the flag is a falling-water column cell — it needs water above to
// survive and decays immediately if that chain breaks.
static constexpr uint8_t WATER_LEVEL_MASK = 0x07;
static constexpr uint8_t WATER_FALLING_FLAG = 0x80;
static constexpr uint8_t WATER_MAX_FLOW = 7; // cells at level 7 don't spread further

// Flow direction encoding packed into the AO byte's upper bits at mesh
// build time. The AO value uses bits 0-1 (0-3); we store a "has
// directional flow" flag in bit 2 and a compass angle index (0-15) in
// bits 3-6. Source blocks and falling water leave these bits zero
// (gentle omnidirectional ripple in the shader).
static constexpr uint8_t FLOW_HAS_DIR_BIT = 0x04; // bit 2
static constexpr uint8_t FLOW_ANGLE_SHIFT = 3;    // bits 3-6
static constexpr uint8_t FLOW_ANGLE_MASK = 0x0F;  // 4 bits → 16 directions
inline uint8_t waterFlowLevel(uint8_t raw) {
    return raw & WATER_LEVEL_MASK;
}
inline bool waterIsFalling(uint8_t raw) {
    return (raw & WATER_FALLING_FLAG) != 0;
}
inline bool waterIsSource(uint8_t raw) {
    return (raw & (WATER_LEVEL_MASK | WATER_FALLING_FLAG)) == 0;
}

enum BlockFlag : uint32_t {
    BF_NONE = 0,
    BF_SOLID = 1u << 0,       // blocks movement / collision
    BF_OPAQUE = 1u << 1,      // fully blocks light
    BF_TRANSPARENT = 1u << 2, // can see through (skip face between same type)
    BF_TRANSLUCENT = 1u << 3, // partially see-through: reduces sky light, don't cull faces (leaves)
    BF_LIQUID = 1u << 4,      // renders with blending, no collision
    BF_CROSS = 1u << 5,       // cross-quad sprite (plants), alpha cutout, no collision
};

inline uint32_t getBlockFlags(block_type t) {
    // clang-format off
    static const uint32_t flags[] = {
        /* AIR       */ BF_TRANSPARENT,
        /* GRASS     */ BF_SOLID | BF_OPAQUE,
        /* DIRT      */ BF_SOLID | BF_OPAQUE,
        /* STONE     */ BF_SOLID | BF_OPAQUE,
        /* COAL_ORE  */ BF_SOLID | BF_OPAQUE,
        /* BEDROCK   */ BF_SOLID | BF_OPAQUE,
        /* WATER     */ BF_TRANSPARENT | BF_LIQUID,
        /* SAND      */ BF_SOLID | BF_OPAQUE,
        /* GLOWSTONE */ BF_SOLID | BF_OPAQUE,
        /* WOOD      */ BF_SOLID | BF_OPAQUE,
        /* LEAVES    */ BF_SOLID | BF_TRANSLUCENT,
        /* SNOW      */ BF_SOLID | BF_OPAQUE,
        /* GRAVEL    */ BF_SOLID | BF_OPAQUE,
        /* CACTUS    */ BF_SOLID | BF_OPAQUE,
        /* TNT       */ BF_SOLID | BF_OPAQUE,
        /* TALL_GRASS*/ BF_TRANSPARENT | BF_CROSS,
        /* DANDELION */ BF_TRANSPARENT | BF_CROSS,
        /* POPPY     */ BF_TRANSPARENT | BF_CROSS,
        /* PLANKS    */ BF_SOLID | BF_OPAQUE,
        /* COBBLESTONE */ BF_SOLID | BF_OPAQUE,
        /* CRAFTING_TABLE */ BF_SOLID | BF_OPAQUE,
        /* LAVA      */ BF_TRANSPARENT | BF_LIQUID,
        /* OBSIDIAN  */ BF_SOLID | BF_OPAQUE,
        /* TORCH     */ BF_TRANSPARENT | BF_CROSS,
        /* SPRUCE_LOG    */ BF_SOLID | BF_OPAQUE,
        /* SPRUCE_LEAVES */ BF_SOLID | BF_TRANSLUCENT,
        /* BIRCH_LOG     */ BF_SOLID | BF_OPAQUE,
        /* BIRCH_LEAVES  */ BF_SOLID | BF_TRANSLUCENT,
        /* FERN          */ BF_TRANSPARENT | BF_CROSS,
        /* IRON_ORE      */ BF_SOLID | BF_OPAQUE,
        /* DIAMOND_ORE   */ BF_SOLID | BF_OPAQUE,
        /* OXEYE_DAISY   */ BF_TRANSPARENT | BF_CROSS,
        /* CORNFLOWER    */ BF_TRANSPARENT | BF_CROSS,
        /* OAK_LOG_X     */ BF_SOLID | BF_OPAQUE,
        /* OAK_LOG_Z     */ BF_SOLID | BF_OPAQUE,
        /* PODZOL        */ BF_SOLID | BF_OPAQUE,
        /* MOSSY_COBBLESTONE */ BF_SOLID | BF_OPAQUE,
        /* ICE           */ BF_SOLID | BF_OPAQUE,
        /* SANDSTONE     */ BF_SOLID | BF_OPAQUE,
        /* DEAD_BUSH     */ BF_TRANSPARENT | BF_CROSS,
        /* ACACIA_LOG    */ BF_SOLID | BF_OPAQUE,
        /* ACACIA_LEAVES */ BF_SOLID | BF_TRANSLUCENT,
        /* JUNGLE_LOG    */ BF_SOLID | BF_OPAQUE,
        /* COARSE_DIRT   */ BF_SOLID | BF_OPAQUE,
        /* RED_AUTUMN_LEAVES    */ BF_SOLID | BF_TRANSLUCENT,
        /* ORANGE_AUTUMN_LEAVES */ BF_SOLID | BF_TRANSLUCENT,
        /* ORANGE_TULIP  */ BF_TRANSPARENT | BF_CROSS,
        /* CLAY          */ BF_SOLID | BF_OPAQUE,
        /* BLUE_ORCHID   */ BF_TRANSPARENT | BF_CROSS,
        /* JUNGLE_LEAVES */ BF_SOLID | BF_TRANSLUCENT,
        /* VINE          */ BF_TRANSPARENT | BF_CROSS,
        /* DOUBLE_TALL_GRASS     */ BF_TRANSPARENT | BF_CROSS,
        /* DOUBLE_TALL_GRASS_TOP */ BF_TRANSPARENT | BF_CROSS,
        /* LARGE_FERN            */ BF_TRANSPARENT | BF_CROSS,
        /* LARGE_FERN_TOP        */ BF_TRANSPARENT | BF_CROSS,
        // Meshed in the plants' pass, walk-through (snow_layer.h).
        /* SNOW_LAYER            */ BF_TRANSPARENT | BF_CROSS,
        // Animated sprite in the plants' pass, walk-through (fire_rules.h).
        /* FIRE                  */ BF_TRANSPARENT | BF_CROSS,
    };
    // clang-format on
    int idx = static_cast<int>(t);
    if (idx < 0 || idx >= static_cast<int>(sizeof(flags) / sizeof(flags[0]))) return BF_NONE;
    return flags[idx];
}

inline bool hasFlag(block_type t, uint32_t f) {
    return (getBlockFlags(t) & f) != 0;
}

// Does this block hide the faces of the blocks next to it (chunk_mesh.h
// solidFaceVisible / liquidFaceVisible)? Air, liquids (lower than a block
// when flowing) and anything drawn from quads (BF_CROSS: plants, torches,
// vines, snow layers, fire) don't, so a new quad-drawn block only needs
// BF_CROSS for its neighbours to stay drawn. A see-through cube such as
// glass wouldn't either: it would join this list.
inline bool hidesNeighbourFaces(block_type t) {
    return t != AIR && !hasFlag(t, BF_LIQUID) && !hasFlag(t, BF_CROSS);
}

// Should this block count as a solid neighbor for ambient-occlusion?
// Cross-quad plants (BF_CROSS) don't model solid geometry so they must
// NOT cast AO shadows on adjacent cube faces. Liquid + air are also
// excluded. Used by the mesh builders' opacity grid. Kept apart from
// hidesNeighbourFaces: the two can differ (leaves shade like Minecraft's
// even when fancy leaves show the faces behind them; glass would do neither).
inline bool isAOOccluder(block_type t) {
    return t != AIR && !hasFlag(t, BF_LIQUID) && !hasFlag(t, BF_CROSS);
}

// Lava is drawn opaque, so a solid block's face against it is hidden when
// the lava covers it completely: a face pointing up into lava, or a side
// face whose lava neighbour has lava above it (full height; a lone source
// sits at 8/9 and leaves the top of the face showing). `nbAbove` is the
// block above the neighbour.
inline bool lavaCoversFace(block_type nb, int axis, int sign, block_type nbAbove) {
    if (nb != LAVA) return false;
    if (axis == 1) return sign > 0;
    return nbAbove == LAVA;
}

enum StepSound {
    STEP_NONE,
    STEP_GRASS,
    STEP_STONE,
    STEP_SAND,
    STEP_GRAVEL,
    STEP_SNOW,
    STEP_WOOD,
    STEP_WATER,
    STEP_CLOTH
};

inline uint8_t getBlockLightEmission(block_type t) {
    if (t == GLOWSTONE || t == LAVA || t == FIRE) return 15;
    if (t == TORCH) return 14;
    return 0;
}

inline StepSound getStepSound(block_type t) {
    // clang-format off
    static const StepSound sounds[] = {
        /* AIR       */ STEP_NONE,
        /* GRASS     */ STEP_GRASS,
        /* DIRT      */ STEP_GRASS,
        /* STONE     */ STEP_STONE,
        /* COAL_ORE  */ STEP_STONE,
        /* BEDROCK   */ STEP_STONE,
        /* WATER     */ STEP_WATER,
        /* SAND      */ STEP_SAND,
        /* GLOWSTONE */ STEP_STONE,
        /* WOOD      */ STEP_WOOD,
        /* LEAVES    */ STEP_GRASS,
        /* SNOW      */ STEP_SNOW,
        /* GRAVEL    */ STEP_GRAVEL,
        /* CACTUS    */ STEP_CLOTH,
        /* TNT       */ STEP_CLOTH,
        /* TALL_GRASS*/ STEP_GRASS,
        /* DANDELION */ STEP_GRASS,
        /* POPPY     */ STEP_GRASS,
        /* PLANKS    */ STEP_WOOD,
        /* COBBLESTONE */ STEP_STONE,
        /* CRAFTING_TABLE */ STEP_WOOD,
        /* LAVA      */ STEP_NONE,
        /* OBSIDIAN  */ STEP_STONE,
        /* TORCH     */ STEP_WOOD,
        /* SPRUCE_LOG    */ STEP_WOOD,
        /* SPRUCE_LEAVES */ STEP_GRASS,
        /* BIRCH_LOG     */ STEP_WOOD,
        /* BIRCH_LEAVES  */ STEP_GRASS,
        /* FERN          */ STEP_GRASS,
        /* IRON_ORE      */ STEP_STONE,
        /* DIAMOND_ORE   */ STEP_STONE,
        /* OXEYE_DAISY   */ STEP_GRASS,
        /* CORNFLOWER    */ STEP_GRASS,
        /* OAK_LOG_X     */ STEP_WOOD,
        /* OAK_LOG_Z     */ STEP_WOOD,
        /* PODZOL        */ STEP_GRASS,
        /* MOSSY_COBBLESTONE */ STEP_STONE,
        /* ICE           */ STEP_STONE,
        /* SANDSTONE     */ STEP_STONE,
        /* DEAD_BUSH     */ STEP_GRASS,
        /* ACACIA_LOG    */ STEP_WOOD,
        /* ACACIA_LEAVES */ STEP_GRASS,
        /* JUNGLE_LOG    */ STEP_WOOD,
        /* COARSE_DIRT   */ STEP_GRAVEL,
        /* RED_AUTUMN_LEAVES    */ STEP_GRASS,
        /* ORANGE_AUTUMN_LEAVES */ STEP_GRASS,
        /* ORANGE_TULIP  */ STEP_GRASS,
        /* CLAY          */ STEP_GRAVEL,
        /* BLUE_ORCHID   */ STEP_GRASS,
        /* JUNGLE_LEAVES */ STEP_GRASS,
        /* VINE          */ STEP_GRASS,
        /* DOUBLE_TALL_GRASS     */ STEP_GRASS,
        /* DOUBLE_TALL_GRASS_TOP */ STEP_GRASS,
        /* LARGE_FERN            */ STEP_GRASS,
        /* LARGE_FERN_TOP        */ STEP_GRASS,
        /* SNOW_LAYER            */ STEP_SNOW,
        /* FIRE                  */ STEP_NONE,
    };
    // clang-format on
    int idx = static_cast<int>(t);
    if (idx < 0 || idx >= static_cast<int>(sizeof(sounds) / sizeof(sounds[0]))) return STEP_NONE;
    return sounds[idx];
}

// Convert world block coordinate to chunk coordinate (handles negative correctly)
inline int worldToChunk(int coord) {
    return (coord >= 0) ? coord / CHUNK_SIZE : (coord - CHUNK_SIZE + 1) / CHUNK_SIZE;
}

// Convert world block coordinate to local coordinate within chunk
inline int worldToLocal(int coord, int chunkCoord) {
    return coord - chunkCoord * CHUNK_SIZE;
}

class Cube {
  public:
    Cube() : type(AIR) {}

    block_type getType() const { return type; }
    void setType(block_type t) { type = t; }

  private:
    block_type type;
};
