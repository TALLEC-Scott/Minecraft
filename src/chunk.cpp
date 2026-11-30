/**
 * @file chunk.cpp
 */

#include "chunk.h"
#include "torch.h"
#include "fire_rules.h"
#include "snow_layer.h"
#include "vine.h"
#include "light_data.h"
#include "texture_array.h"
#include "profiler.h"
#include "gl_header.h"
#include <random>
#include <algorithm>
#include <chrono>
#include <cmath>

// PackedVertex / WaterVertex, waterHeightFromRaw, CellKind, WaterCellSample,
// waterCellHeightT, and computeWaterTopCornersT live in mesh_types.h /
// chunk_mesh.h so the offline mesh builder (chunk_mesh.cpp) can share
// them with this file.
static constexpr int BYTES_PER_VERT = sizeof(PackedVertex);
static constexpr int WATER_BYTES_PER_VERT = sizeof(WaterVertex);

static bool isBlockOpaque(block_type t);
static bool isBlockFiltering(block_type t);
// computeSkyLightData is declared in chunk.h (public API used by
// World::loadChunkData et al.); repeating it here adds nothing.

#include "tracy_shim.h"
#include "terrain_fill.h"

// Sync sampler: reads in-chunk from blocks[]/waterLevels[], cross-chunk
// via Chunk pointers (including diagonals for 4-chunk corners). Only cells
// of `fluid` (the liquid being meshed) count as fluid.
static WaterCellSample sampleSync(const Cube* blocks, const uint8_t* waterLevels, const Chunk::NeighborChunks& nc,
                                  int bx, int by, int bz, block_type fluid) {
    auto classify = [fluid](block_type t, uint8_t raw) -> WaterCellSample {
        if (t == fluid) return {CellKind::Water, raw};
        if (t == AIR) return {CellKind::Air, 0};
        return {CellKind::Solid, 0};
    };
    if (by < 0 || by >= CHUNK_HEIGHT) return {CellKind::Solid, 0};
    bool xNeg = bx < 0, xPos = bx >= CHUNK_SIZE;
    bool zNeg = bz < 0, zPos = bz >= CHUNK_SIZE;
    Chunk* c = nullptr;
    int lx = bx, lz = bz;
    if ((xNeg || xPos) && (zNeg || zPos)) {
        if (xNeg && zNeg) {
            c = nc.dNN;
            lx = CHUNK_SIZE - 1;
            lz = CHUNK_SIZE - 1;
        } else if (xNeg && zPos) {
            c = nc.dNP;
            lx = CHUNK_SIZE - 1;
            lz = 0;
        } else if (xPos && zNeg) {
            c = nc.dPN;
            lx = 0;
            lz = CHUNK_SIZE - 1;
        } else {
            c = nc.dPP;
            lx = 0;
            lz = 0;
        }
    } else if (xNeg) {
        c = nc.nxNeg;
        lx = CHUNK_SIZE - 1;
    } else if (xPos) {
        c = nc.nxPos;
        lx = 0;
    } else if (zNeg) {
        c = nc.nzNeg;
        lz = CHUNK_SIZE - 1;
    } else if (zPos) {
        c = nc.nzPos;
        lz = 0;
    }
    if (c) return classify(c->getBlockType(lx, by, lz), c->getWaterLevel(lx, by, lz));
    size_t i = static_cast<size_t>(bx) * CHUNK_HEIGHT * CHUNK_SIZE + by * CHUNK_SIZE + bz;
    uint8_t raw = waterLevels ? waterLevels[i] : 0;
    return classify(blocks[i].getType(), raw);
}

static void computeWaterTopCorners(const Cube* blocks, const uint8_t* waterLevels, int bx, int by, int bz, int uSign,
                                   int vSign, float out[4], const Chunk::NeighborChunks& nc, block_type fluid) {
    computeWaterTopCornersT(bx, by, bz, uSign, vSign, out,
                            [&](int x, int y, int z) { return sampleSync(blocks, waterLevels, nc, x, y, z, fluid); });
}

// Water side face corner indices into topCorners[4] (computed with u_sign=1, v_sign=-1).
// Corners: 0=(-X,+Z), 1=(-X,-Z), 2=(+X,-Z), 3=(+X,+Z)
// [face][0] and [face][1] are the two corners on this face's edge.
static constexpr int SIDE_TOP_IDX[4][2] = {{0, 3}, {2, 1}, {1, 0}, {3, 2}};

// Helper for block access in a flat Cube[] buffer (same layout as old Chunk::getBlock)
static Cube* getBlockFromFlat(Cube* blocks, int i, int j, int k) {
    if (i < 0 || i >= CHUNK_SIZE || j < 0 || j >= CHUNK_HEIGHT || k < 0 || k >= CHUNK_SIZE) return nullptr;
    return &blocks[i * CHUNK_HEIGHT * CHUNK_SIZE + j * CHUNK_SIZE + k];
}

// Compress a flat Cube[] buffer into ChunkData sections
static void compressIntoSections(std::unique_ptr<ChunkSection> sections[], const Cube* flat) {
    for (int s = 0; s < NUM_SECTIONS; s++) {
        // Temp buffer for this section's 4096 blocks (section layout: x*256+y*16+z)
        Cube sectionBuf[ChunkSection::VOLUME];
        bool allAir = true;
        int baseY = s * 16;
        for (int x = 0; x < CHUNK_SIZE; x++)
            for (int ly = 0; ly < 16; ly++)
                for (int z = 0; z < CHUNK_SIZE; z++) {
                    int y = baseY + ly;
                    block_type bt = flat[x * CHUNK_HEIGHT * CHUNK_SIZE + y * CHUNK_SIZE + z].getType();
                    sectionBuf[x * 16 * 16 + ly * 16 + z].setType(bt);
                    if (bt != AIR) allAir = false;
                }
        if (allAir) {
            sections[s].reset();
        } else {
            sections[s] = std::make_unique<ChunkSection>();
            sections[s]->compress(sectionBuf);
        }
    }
}

ChunkData generateChunkData(int chunkX, int chunkZ, TerrainGenerator& terrain) {
    ZoneScopedN("generateChunkData");
    ChunkData d;
    // Generate terrain into a temporary flat buffer, then compress into sections
    auto flatBlocks = std::shared_ptr<Cube[]>(new Cube[static_cast<size_t>(CHUNK_SIZE) * CHUNK_HEIGHT * CHUNK_SIZE]);
    d.skyLight = std::shared_ptr<uint8_t[]>(new uint8_t[static_cast<size_t>(CHUNK_SIZE) * CHUNK_HEIGHT * CHUNK_SIZE]());
    d.chunkX = chunkX;
    d.chunkZ = chunkZ;

    // Terrain, caves, ore, shores and vegetation (GL-free, see terrain_fill.cpp).
    // Generated vines carry their sides in the state byte, which lives in the
    // liquid-level array: keep it only if something wrote one.
    constexpr size_t CELLS = static_cast<size_t>(CHUNK_SIZE) * CHUNK_HEIGHT * CHUNK_SIZE;
    auto states = std::shared_ptr<uint8_t[]>(new uint8_t[CELLS]());
    fillChunkTerrain(terrain, chunkX, chunkZ, flatBlocks.get(), d.heights, d.biomes, &d.tints, states.get());
    if (std::any_of(states.get(), states.get() + CELLS, [](uint8_t s) { return s != 0; }))
        d.waterLevels = std::move(states);

    // Compute maxSolidY
    d.maxSolidY = 0;
    for (int j = CHUNK_HEIGHT - 1; j >= 0; j--) {
        bool found = false;
        for (int i = 0; i < CHUNK_SIZE && !found; i++)
            for (int k = 0; k < CHUNK_SIZE && !found; k++)
                if (getBlockFromFlat(flatBlocks.get(), i, j, k)->getType() != AIR) {
                    d.maxSolidY = j;
                    found = true;
                }
        if (found) break;
    }

    computeSkyLightData(flatBlocks.get(), d.skyLight.get(), d.maxSolidY);

    // Compress flat buffer into palette-based sections
    compressIntoSections(d.sections, flatBlocks.get());

    return d;
}

// Existing constructor now delegates to generateChunkData
Chunk::Chunk(int chunkX, int chunkY, TerrainGenerator& terrain) : Chunk(generateChunkData(chunkX, chunkY, terrain)) {}

// Construct from pre-generated data (no computation, main thread only)
Chunk::Chunk(ChunkData&& data) {
    for (int i = 0; i < NUM_SECTIONS; i++) sections[i] = std::move(data.sections[i]);
    skyLight = std::move(data.skyLight);
    if (skyLight) sparseLight.loadFromFlat(skyLight.get());
    waterLevels = std::move(data.waterLevels);
    this->chunkX = data.chunkX;
    this->chunkY = data.chunkZ;
    maxSolidY = data.maxSolidY;
    std::memcpy(heights, data.heights, sizeof(heights));
    std::memcpy(biomes, data.biomes, sizeof(biomes));
    sectionDirty = 0xFF;
}

static bool isBlockOpaque(block_type t) {
    return hasFlag(t, BF_OPAQUE);
}

static bool isBlockFiltering(block_type t) {
    return hasFlag(t, BF_TRANSLUCENT);
}

// Free function: compute sky light on raw arrays (safe for worker threads)
void computeSkyLightData(Cube* blocks, uint8_t* skyLight, int maxSolidY) {
    const size_t total = static_cast<size_t>(CHUNK_SIZE) * CHUNK_HEIGHT * CHUNK_SIZE;
    std::memset(skyLight, 0, total);

    auto slIdx = [](int x, int y, int z) -> size_t {
        return static_cast<size_t>(x) * CHUNK_HEIGHT * CHUNK_SIZE + static_cast<size_t>(y) * CHUNK_SIZE + z;
    };

    // Pre-compute opacity cache to avoid getType()+hasFlag() in the hot BFS loop
    // Pack opaque (bit 0) and filtering (bit 1) into one byte per block
    const int scanH = std::min(maxSolidY + 16, CHUNK_HEIGHT); // only need to scan near terrain
    std::vector<uint8_t> blockInfo(CHUNK_SIZE * scanH * CHUNK_SIZE);
    auto biIdx = [&](int x, int y, int z) -> size_t {
        return static_cast<size_t>(x) * scanH * CHUNK_SIZE + static_cast<size_t>(y) * CHUNK_SIZE + z;
    };
    for (int x = 0; x < CHUNK_SIZE; x++)
        for (int y = 0; y < scanH; y++)
            for (int z = 0; z < CHUNK_SIZE; z++) {
                block_type bt = blocks[slIdx(x, y, z)].getType();
                blockInfo[biIdx(x, y, z)] = (isBlockOpaque(bt) ? 1 : 0) | (isBlockFiltering(bt) ? 2 : 0);
            }

    // Phase 1: vertical ray — light starts at 15, reduced by 1 per filtering block
    // Write packed: sky in high nibble, block light stays 0
    for (int x = 0; x < CHUNK_SIZE; x++) {
        for (int z = 0; z < CHUNK_SIZE; z++) {
            uint8_t light = 15;
            for (int y = CHUNK_HEIGHT - 1; y >= 0; y--) {
                if (y < scanH) {
                    uint8_t info = blockInfo[biIdx(x, y, z)];
                    if (info & 1) break;                               // opaque
                    if (info & 2) light = (light > 1) ? light - 1 : 0; // filtering
                }
                skyLight[slIdx(x, y, z)] = light << 4;
            }
        }
    }

    // Phase 2: BFS flood fill — only seed from lit blocks at shadow edges
    // Use packed int32 queue instead of tuple for cache efficiency
    std::vector<int32_t> queue;
    queue.reserve(CHUNK_SIZE * CHUNK_SIZE * 2);
    auto packCoord = [](int x, int y, int z) -> int32_t { return (x << 20) | (y << 8) | z; };

    // Only seed blocks that are lit AND have at least one dark/unlit neighbor
    int seedMaxY = std::min(maxSolidY + 2, CHUNK_HEIGHT);
    for (int x = 0; x < CHUNK_SIZE; x++)
        for (int y = 0; y < seedMaxY; y++)
            for (int z = 0; z < CHUNK_SIZE; z++) {
                uint8_t mySky = unpackSky(skyLight[slIdx(x, y, z)]);
                if (mySky <= 1) continue;
                // Check if any neighbor is darker (worth seeding from)
                bool hasEdge = (x == 0 || x == CHUNK_SIZE - 1 || z == 0 || z == CHUNK_SIZE - 1);
                if (!hasEdge) {
                    hasEdge =
                        (y > 0 && unpackSky(skyLight[slIdx(x, y - 1, z)]) < mySky - 1) ||
                        (unpackSky(skyLight[slIdx(x - 1 < 0 ? 0 : x - 1, y, z)]) < mySky - 1) ||
                        (unpackSky(skyLight[slIdx(x + 1 >= CHUNK_SIZE ? CHUNK_SIZE - 1 : x + 1, y, z)]) < mySky - 1) ||
                        (unpackSky(skyLight[slIdx(x, y, z - 1 < 0 ? 0 : z - 1)]) < mySky - 1) ||
                        (unpackSky(skyLight[slIdx(x, y, z + 1 >= CHUNK_SIZE ? CHUNK_SIZE - 1 : z + 1)]) < mySky - 1);
                }
                if (hasEdge) queue.push_back(packCoord(x, y, z));
            }

    static const int DIRS[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    size_t head = 0;
    while (head < queue.size()) {
        int32_t packed = queue[head++];
        int x = packed >> 20, y = (packed >> 8) & 0xFFF, z = packed & 0xFF;
        uint8_t light = unpackSky(skyLight[slIdx(x, y, z)]);
        if (light <= 1) continue;

        for (auto& d : DIRS) {
            int nx = x + d[0], ny = y + d[1], nz = z + d[2];
            if (nx < 0 || nx >= CHUNK_SIZE || ny < 0 || ny >= scanH || nz < 0 || nz >= CHUNK_SIZE) continue;

            if (blockInfo[biIdx(nx, ny, nz)] & 1) continue; // opaque

            uint8_t newLight = light - 1;
            if (unpackSky(skyLight[slIdx(nx, ny, nz)]) >= newLight) continue;
            size_t ni = slIdx(nx, ny, nz);
            skyLight[ni] = (newLight << 4) | (skyLight[ni] & 0xF);
            queue.push_back(packCoord(nx, ny, nz));
        }
    }

    // Phase 3: block light BFS for emissive blocks (e.g. glowstone)
    // Block light is stored in the low nibble of skyLight.
    queue.clear();
    head = 0;
    for (int x = 0; x < CHUNK_SIZE; x++)
        for (int y = 0; y <= maxSolidY; y++)
            for (int z = 0; z < CHUNK_SIZE; z++) {
                uint8_t emission = getBlockLightEmission(blocks[slIdx(x, y, z)].getType());
                if (emission > 0) {
                    size_t i = slIdx(x, y, z);
                    skyLight[i] = (skyLight[i] & 0xF0) | emission;
                    queue.push_back(packCoord(x, y, z));
                }
            }
    while (head < queue.size()) {
        int32_t packed = queue[head++];
        int x = packed >> 20, y = (packed >> 8) & 0xFFF, z = packed & 0xFF;
        uint8_t light = skyLight[slIdx(x, y, z)] & 0xF;
        if (light <= 1) continue;
        for (auto& d : DIRS) {
            int nx = x + d[0], ny = y + d[1], nz = z + d[2];
            if (nx < 0 || nx >= CHUNK_SIZE || ny < 0 || ny >= CHUNK_HEIGHT || nz < 0 || nz >= CHUNK_SIZE) continue;
            if (ny < scanH && (blockInfo[biIdx(nx, ny, nz)] & 1)) continue;
            uint8_t newLight = light - 1;
            size_t ni = slIdx(nx, ny, nz);
            if ((skyLight[ni] & 0xF) >= newLight) continue;
            skyLight[ni] = (skyLight[ni] & 0xF0) | newLight;
            queue.push_back(packCoord(nx, ny, nz));
        }
    }
}

// computeBlockLightData definition moved to src/light_propagation.cpp so the
// unit-test target (which can't link this GL-aware translation unit) can call
// it via the test-linked light_propagation.cpp.

void Chunk::computeSkyLight() {
    auto flat = decompressBlocks();
    ensureSkyLightFlat();
    computeSkyLightData(flat.get(), skyLight.get(), maxSolidY);
    sparseLight.loadFromFlat(skyLight.get());
}

Chunk::MemBreakdown Chunk::memoryBreakdown() const {
    MemBreakdown mb;
    for (int s = 0; s < NUM_SECTIONS; s++) {
        if (sections[s]) mb.sections += sizeof(ChunkSection) + sections[s]->memoryUsage();
    }
    if (skyLight) mb.skyLight += static_cast<size_t>(CHUNK_SIZE) * CHUNK_HEIGHT * CHUNK_SIZE;
    mb.skyLight += sparseLight.memoryUsage();
    if (waterLevels) mb.waterLevels += static_cast<size_t>(CHUNK_SIZE) * CHUNK_HEIGHT * CHUNK_SIZE;
    for (int s = 0; s < NUM_SECTIONS; s++) {
        mb.meshCache += sectionMeshes[s].verts.capacity();
        mb.meshCache += sectionMeshes[s].waterVerts.capacity();
        mb.meshCache += sectionMeshes[s].opaqueIdx.capacity() * sizeof(unsigned int);
        mb.meshCache += sectionMeshes[s].waterIdx.capacity() * sizeof(unsigned int);
    }
    mb.pendingMesh += pendingMesh.verts.capacity() + pendingMesh.waterVerts.capacity();
    mb.pendingMesh += pendingMesh.opaqueIdx.capacity() * sizeof(unsigned int);
    mb.pendingMesh += pendingMesh.waterIdx.capacity() * sizeof(unsigned int);
    return mb;
}

size_t Chunk::memoryUsage() const {
    MemBreakdown mb = memoryBreakdown();
    return mb.sections + mb.skyLight + mb.waterLevels + mb.meshCache + mb.pendingMesh;
}

void Chunk::compressSkyLight() {
    if (!skyLight) return; // already compact
    sparseLight.loadFromFlat(skyLight.get());
    skyLight.reset(); // free 32 KB flat buffer
}

void Chunk::ensureSkyLightFlat() {
    if (skyLight) return;
    skyLight = std::shared_ptr<uint8_t[]>(new uint8_t[static_cast<size_t>(CHUNK_SIZE) * CHUNK_HEIGHT * CHUNK_SIZE]());
    sparseLight.exportToFlat(skyLight.get());
}

uint8_t Chunk::getSkyLight(int x, int y, int z) const {
    if (x < 0 || x >= CHUNK_SIZE || y < 0 || y >= CHUNK_HEIGHT || z < 0 || z >= CHUNK_SIZE) return 15;
    if (skyLight) {
        return unpackSky(
            skyLight[static_cast<size_t>(x) * CHUNK_HEIGHT * CHUNK_SIZE + static_cast<size_t>(y) * CHUNK_SIZE + z]);
    }
    return unpackSky(sparseLight.get(x, y, z));
}

uint8_t Chunk::getBlockLight(int x, int y, int z) const {
    if (x < 0 || x >= CHUNK_SIZE || y < 0 || y >= CHUNK_HEIGHT || z < 0 || z >= CHUNK_SIZE) return 0;
    if (skyLight) {
        return unpackBlock(
            skyLight[static_cast<size_t>(x) * CHUNK_HEIGHT * CHUNK_SIZE + static_cast<size_t>(y) * CHUNK_SIZE + z]);
    }
    return unpackBlock(sparseLight.get(x, y, z));
}

void Chunk::propagateBorderLight(Chunk* nx_neg, Chunk* nx_pos, Chunk* nz_neg, Chunk* nz_pos) {
    auto idx = [](int x, int y, int z) -> size_t {
        return static_cast<size_t>(x) * CHUNK_HEIGHT * CHUNK_SIZE + static_cast<size_t>(y) * CHUNK_SIZE + z;
    };
    static const int DIRS[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};

    std::vector<int32_t> skyQueue, blkQueue;
    skyQueue.reserve(CHUNK_SIZE * CHUNK_HEIGHT * 2);
    blkQueue.reserve(CHUNK_SIZE * CHUNK_HEIGHT);
    auto packCoord = [](int x, int y, int z) -> int32_t { return (x << 20) | (y << 8) | z; };

    ensureSkyLightFlat();         // BFS needs flat read/write access
    uint8_t* lt = skyLight.get(); // packed light array
    auto flatBlocks = decompressBlocks();
    Cube* blks = flatBlocks.get();

    // Seed from neighbor borders: for each border face, check if the neighbor's
    // light value minus 1 is greater than our edge block's current light.
    // If so, seed it and add to BFS queue.
    auto seedEdge = [&](Chunk* neighbor, int selfX, int selfZ, int nbrX, int nbrZ) {
        if (!neighbor) return;
        int scanH = std::min(maxSolidY + 16, CHUNK_HEIGHT);
        for (int y = 0; y < scanH; y++) {
            size_t si = idx(selfX, y, selfZ);
            // Sky light
            uint8_t nbrSky = neighbor->getSkyLight(nbrX, y, nbrZ);
            if (nbrSky > 1) {
                uint8_t propagated = nbrSky - 1;
                if (propagated > unpackSky(lt[si]) && !hasFlag(blks[si].getType(), BF_OPAQUE)) {
                    lt[si] = (propagated << 4) | (lt[si] & 0xF);
                    skyQueue.push_back(packCoord(selfX, y, selfZ));
                }
            }
            // Block light
            uint8_t nbrBlk = neighbor->getBlockLight(nbrX, y, nbrZ);
            if (nbrBlk > 1) {
                uint8_t propagated = nbrBlk - 1;
                if (propagated > unpackBlock(lt[si]) && !hasFlag(blks[si].getType(), BF_OPAQUE)) {
                    lt[si] = (lt[si] & 0xF0) | (propagated & 0xF);
                    blkQueue.push_back(packCoord(selfX, y, selfZ));
                }
            }
        }
    };

    // Seed from -X neighbor (their x=CHUNK_SIZE-1 -> our x=0)
    if (nx_neg) {
        for (int z = 0; z < CHUNK_SIZE; z++) seedEdge(nx_neg, 0, z, CHUNK_SIZE - 1, z);
    }
    // Seed from +X neighbor (their x=0 -> our x=CHUNK_SIZE-1)
    if (nx_pos) {
        for (int z = 0; z < CHUNK_SIZE; z++) seedEdge(nx_pos, CHUNK_SIZE - 1, z, 0, z);
    }
    // Seed from -Z neighbor (their z=CHUNK_SIZE-1 -> our z=0)
    if (nz_neg) {
        for (int x = 0; x < CHUNK_SIZE; x++) seedEdge(nz_neg, x, 0, x, CHUNK_SIZE - 1);
    }
    // Seed from +Z neighbor (their z=0 -> our z=CHUNK_SIZE-1)
    if (nz_pos) {
        for (int x = 0; x < CHUNK_SIZE; x++) seedEdge(nz_pos, x, CHUNK_SIZE - 1, x, 0);
    }

    // BFS flood inward — sky light uses high nibble, block light uses low nibble
    auto floodBFSSky = [&](std::vector<int32_t>& q) {
        size_t head = 0;
        while (head < q.size()) {
            int32_t packed = q[head++];
            int x = packed >> 20, y = (packed >> 8) & 0xFFF, z = packed & 0xFF;
            uint8_t light = unpackSky(lt[idx(x, y, z)]);
            if (light <= 1) continue;
            for (auto& d : DIRS) {
                int nx = x + d[0], ny = y + d[1], nz = z + d[2];
                if (nx < 0 || nx >= CHUNK_SIZE || ny < 0 || ny >= CHUNK_HEIGHT || nz < 0 || nz >= CHUNK_SIZE) continue;
                block_type bt = blks[idx(nx, ny, nz)].getType();
                if (hasFlag(bt, BF_OPAQUE)) continue;
                uint8_t newLight = light - 1;
                size_t ni = idx(nx, ny, nz);
                if (unpackSky(lt[ni]) >= newLight) continue;
                lt[ni] = (newLight << 4) | (lt[ni] & 0xF);
                q.push_back(packCoord(nx, ny, nz));
            }
        }
    };
    auto floodBFSBlock = [&](std::vector<int32_t>& q) {
        size_t head = 0;
        while (head < q.size()) {
            int32_t packed = q[head++];
            int x = packed >> 20, y = (packed >> 8) & 0xFFF, z = packed & 0xFF;
            uint8_t light = unpackBlock(lt[idx(x, y, z)]);
            if (light <= 1) continue;
            for (auto& d : DIRS) {
                int nx = x + d[0], ny = y + d[1], nz = z + d[2];
                if (nx < 0 || nx >= CHUNK_SIZE || ny < 0 || ny >= CHUNK_HEIGHT || nz < 0 || nz >= CHUNK_SIZE) continue;
                block_type bt = blks[idx(nx, ny, nz)].getType();
                if (hasFlag(bt, BF_OPAQUE) && getBlockLightEmission(bt) == 0) continue;
                uint8_t newLight = light - 1;
                size_t ni = idx(nx, ny, nz);
                if (unpackBlock(lt[ni]) >= newLight) continue;
                lt[ni] = (lt[ni] & 0xF0) | (newLight & 0xF);
                q.push_back(packCoord(nx, ny, nz));
            }
        }
    };
    floodBFSSky(skyQueue);
    floodBFSBlock(blkQueue);
    sparseLight.loadFromFlat(skyLight.get()); // persist BFS writes back to sparse
}

Cube* Chunk::getBlock(int i, int j, int k) {
    if (i < 0 || i >= CHUNK_SIZE || j < 0 || j >= CHUNK_HEIGHT || k < 0 || k >= CHUNK_SIZE) return nullptr;
    // Use a thread-local scratch cube to return a pointer (callers should migrate to getBlockType)
    thread_local Cube scratch;
    scratch.setType(getBlockType(i, j, k));
    return &scratch;
}

// Returns the block at local (i,j,k), crossing into a neighbor chunk if needed.
// Returns nullptr when out of vertical bounds or when the neighbor chunk isn't loaded.
static Cube* getBlockCross(Chunk* self, int i, int j, int k, Chunk* nx_neg, Chunk* nx_pos, Chunk* nz_neg,
                           Chunk* nz_pos) {
    if (i < 0) return nx_neg ? nx_neg->getBlock(CHUNK_SIZE - 1, j, k) : nullptr;
    if (i >= CHUNK_SIZE) return nx_pos ? nx_pos->getBlock(0, j, k) : nullptr;
    if (k < 0) return nz_neg ? nz_neg->getBlock(i, j, CHUNK_SIZE - 1) : nullptr;
    if (k >= CHUNK_SIZE) return nz_pos ? nz_pos->getBlock(i, j, 0) : nullptr;
    return self->getBlock(i, j, k);
}

void Chunk::buildMeshData(const NeighborChunks& nc) {
    ZoneScopedN("Chunk::buildMeshData");
    double _buildStart = glfwGetTime();
    ensureSkyLightFlat(); // mesh builder reads from the flat skyLight ptr

    // Local aliases — keeps the long body unchanged while signature is clean.
    Chunk* nx_neg = nc.nxNeg;
    Chunk* nx_pos = nc.nxPos;
    Chunk* nz_neg = nc.nzNeg;
    Chunk* nz_pos = nc.nzPos;

    builtDirtyMask = sectionDirty;

    // Decompress sections into flat buffer for mesh building
    auto flatBlocks = decompressBlocks();
    Cube* blocks = flatBlocks.get();

    // Precompute opacity cache with 1-block padding for fast AO lookups.
    int opaqueH = std::min(maxSolidY + 2, (int)CHUNK_HEIGHT);
    constexpr int OX = CHUNK_SIZE + 2, OZ = CHUNK_SIZE + 2;
    std::vector<uint8_t> opaq(static_cast<size_t>(OX) * opaqueH * OZ, 0);
    auto oIdx = [&](int x, int y, int z) -> int { return (x + 1) * opaqueH * OZ + y * OZ + (z + 1); };

    // Fill interior
    for (int x = 0; x < CHUNK_SIZE; x++)
        for (int y = 0; y < opaqueH; y++)
            for (int z = 0; z < CHUNK_SIZE; z++) {
                block_type t = blocks[x * CHUNK_HEIGHT * CHUNK_SIZE + y * CHUNK_SIZE + z].getType();
                opaq[oIdx(x, y, z)] = isAOOccluder(t) ? 1 : 0;
            }
    for (int y = 0; y < opaqueH; y++)
        for (int z = 0; z < CHUNK_SIZE; z++) {
            if (nx_neg) opaq[oIdx(-1, y, z)] = isAOOccluder(nx_neg->getBlock(CHUNK_SIZE - 1, y, z)->getType()) ? 1 : 0;
            if (nx_pos) opaq[oIdx(CHUNK_SIZE, y, z)] = isAOOccluder(nx_pos->getBlock(0, y, z)->getType()) ? 1 : 0;
        }
    for (int y = 0; y < opaqueH; y++)
        for (int x = 0; x < CHUNK_SIZE; x++) {
            if (nz_neg) opaq[oIdx(x, y, -1)] = isAOOccluder(nz_neg->getBlock(x, y, CHUNK_SIZE - 1)->getType()) ? 1 : 0;
            if (nz_pos) opaq[oIdx(x, y, CHUNK_SIZE)] = isAOOccluder(nz_pos->getBlock(x, y, 0)->getType()) ? 1 : 0;
        }

    // Greedy meshing: merge coplanar same-type adjacent faces into larger quads.
    // Packed vertex layout (12 bytes): pos(3×int16) + uv(2×uint8) + normalIdx(uint8) + texLayer(uint8) + ao(uint8) +
    // packedLight(uint8)

    struct FaceDef {
        int d, u, v;                // axis indices for normal, first tangent, second tangent
        int d_sign, u_sign, v_sign; // direction signs (±1) for correct winding order
    };
    static constexpr FaceDef FACE_DEFS[6] = {
        {2, 0, 1, 1, 1, 1},   // Front +Z
        {2, 0, 1, -1, -1, 1}, // Back  -Z
        {0, 2, 1, -1, 1, 1},  // Left  -X
        {0, 2, 1, 1, -1, 1},  // Right +X
        {1, 0, 2, 1, 1, -1},  // Top   +Y
        {1, 0, 2, -1, 1, 1},  // Bottom -Y
    };

    // Per-axis dimensions: x=CHUNK_SIZE, y=CHUNK_HEIGHT, z=CHUNK_SIZE
    static constexpr int DIM[3] = {CHUNK_SIZE, CHUNK_HEIGHT, CHUNK_SIZE};
    static constexpr int MAX_DIM = CHUNK_HEIGHT > CHUNK_SIZE ? CHUNK_HEIGHT : CHUNK_SIZE;

    // Pre-cache packed light for fast per-vertex access. sampleLightNeighbors
    // handles OOB reads by routing to the live neighbor chunks — without
    // this, faces on chunk edges render dark (block-light=0) even when the
    // adjacent neighbor cell is lit (see include/light_sampler.h for
    // background on the recurring-bug class this unified helper closes).
    uint8_t* lightPtr = skyLight.get();
    auto slDirect = [lightPtr, nx_neg, nx_pos, nz_neg, nz_pos](int x, int y, int z) -> int {
        return unpackSky(sampleLightNeighbors(lightPtr, nx_neg, nx_pos, nz_neg, nz_pos, x, y, z));
    };
    auto blDirect = [lightPtr, nx_neg, nx_pos, nz_neg, nz_pos](int x, int y, int z) -> int {
        return unpackBlock(sampleLightNeighbors(lightPtr, nx_neg, nx_pos, nz_neg, nz_pos, x, y, z));
    };

    // Snapshot mesher options once — Settings may flip them mid-build.
    const bool useGreedy = g_greedyMeshing.load();
    const bool useFancyLeaves = g_fancyLeaves.load();

    // Greedy merge key for a visible face. AO and light are sampled only at
    // the four corners of a merged quad, so merging on block type alone
    // stretched corner values over the whole quad and erased interior AO and
    // light (shadow strips, glowstone pools, wall-floor creases). Faces may
    // merge only when block type, the face's sky + block light, and AO all
    // match — and AO must be uniform across the face's four corners, or a
    // per-block gradient would be stretched over the merged span. -1 = emit
    // this face on its own.
    //
    // Water: only flat source-water tops merge (open sea, lake interiors).
    // Their four corner heights are equal, so the merged quad — which takes
    // its corners from the first block — is exactly flat, and sources carry
    // no flow direction. Shore tops slope (air neighbors pull corners down),
    // flowing water has per-block flow, and side faces have per-column
    // heights: all stay 1×1. The flat height is part of the key.
    auto mergeKey = [&](const FaceDef& fd, const int c[3], block_type bt) -> int {
        int waterBits = 0;
        if (hasFlag(bt, BF_LIQUID)) {
            if (fd.d != 1 || fd.d_sign != 1) return -1; // top faces only
            size_t wi = static_cast<size_t>(c[0]) * CHUNK_HEIGHT * CHUNK_SIZE +
                        static_cast<size_t>(c[1]) * CHUNK_SIZE + c[2];
            uint8_t raw = waterLevels ? waterLevels.get()[wi] : 0;
            if (!waterIsSource(raw)) return -1;
            float corners[4];
            computeWaterTopCorners(blocks, waterLevels.get(), c[0], c[1], c[2], fd.u_sign, fd.v_sign, corners, nc, bt);
            for (int i = 1; i < 4; i++)
                if (corners[i] != corners[0]) return -1;
            waterBits = (17 + static_cast<int>(std::lround((corners[0] - c[1]) * 32.0f))) << 18;
        }
        int p[3] = {c[0], c[1], c[2]};
        p[fd.d] += fd.d_sign;
        int aoFirst = -1;
        for (int su : {-1, 1}) {
            for (int sv : {-1, 1}) {
                int a[3] = {p[0], p[1], p[2]}, b[3] = {p[0], p[1], p[2]};
                a[fd.u] += su;
                b[fd.v] += sv;
                int ab[3] = {a[0], a[1], a[2]};
                ab[fd.v] += sv;
                int s1 = (a[1] >= 0 && a[1] < opaqueH) ? opaq[oIdx(a[0], a[1], a[2])] : 0;
                int s2 = (b[1] >= 0 && b[1] < opaqueH) ? opaq[oIdx(b[0], b[1], b[2])] : 0;
                int cr = (ab[1] >= 0 && ab[1] < opaqueH) ? opaq[oIdx(ab[0], ab[1], ab[2])] : 0;
                int aoVal = (s1 && s2) ? 0 : 3 - (s1 + s2 + cr);
                if (aoFirst < 0)
                    aoFirst = aoVal;
                else if (aoVal != aoFirst)
                    return -1;
            }
        }
        int sky = slDirect(p[0], p[1], p[2]);
        int blk = blDirect(p[0], p[1], p[2]);
        return static_cast<int>(bt) | (aoFirst << 8) | (sky << 10) | (blk << 14) | waterBits;
    };

    int mask[MAX_DIM][MAX_DIM]; // block type of each visible face, -1 = none
    int mkey[MAX_DIM][MAX_DIM]; // greedy merge key (mergeKey), -1 = don't merge
    const float worldOff[3] = {(float)(chunkX * CHUNK_SIZE), 0.0f, (float)(chunkY * CHUNK_SIZE)};

    // Effective dimensions capped by maxSolidY+1 (skip pure-air region above)
    const int effDIM[3] = {CHUNK_SIZE, maxSolidY + 2, CHUNK_SIZE};

    // ---- Per-section rebuild loop ----
    // On the first sync rebuild after an async load, sectionMeshes[] are
    // empty because the async path doesn't populate them. Force a full
    // rebuild to fill all caches. This fires once per chunk, not every frame.
    if (!sectionCachesPopulated) {
        sectionDirty = 0xFF;
        sectionCachesPopulated = true;
    }

    // Only rebuild dirty sections; clean sections keep their cached meshes.
    for (int sect = 0; sect < NUM_SECTIONS; sect++) {
        if (!(sectionDirty & (1u << sect))) continue;
        int yMin = sect * 16;
        int yMax = std::min(yMin + 16, (int)CHUNK_HEIGHT);

        auto& sm = sectionMeshes[sect];
        sm.verts.clear();
        sm.waterVerts.clear();
        sm.opaqueIdx.clear();
        sm.crossIdx.clear();
        sm.waterIdx.clear();
        unsigned int opaqueBase = 0, waterBase = 0;

        for (int f = 0; f < 6; f++) {
            const FaceDef& fd = FACE_DEFS[f];
            const int d_dim = std::min(DIM[fd.d], effDIM[fd.d]);
            const int u_dim = std::min(DIM[fd.u], effDIM[fd.u]);
            const int v_dim = std::min(DIM[fd.v], effDIM[fd.v]);

            // Clamp the Y-related axis to the current section's range.
            const int d_start = (fd.d == 1) ? std::max(yMin, 0) : 0;
            const int d_end = (fd.d == 1) ? std::min(yMax, d_dim) : d_dim;
            const int v_start = (fd.v == 1) ? std::max(yMin, 0) : 0;
            const int v_end = (fd.v == 1) ? std::min(yMax, v_dim) : v_dim;

            for (int d = d_start; d < d_end; d++) {

                // 1. Build mask for this face direction and slice
                bool anyFace = false;
                for (int u = 0; u < u_dim; u++) {
                    for (int v = v_start; v < v_end; v++) {
                        int c[3];
                        c[fd.d] = d;
                        c[fd.u] = u;
                        c[fd.v] = v;
                        block_type bt = getBlock(c[0], c[1], c[2])->getType();
                        // Skip air blocks entirely, and cross plants —
                        // the latter are emitted as quads after this loop.
                        if (bt == AIR || hasFlag(bt, BF_CROSS)) {
                            mask[u][v] = -1;
                            mkey[u][v] = -1;
                            continue;
                        }

                        int nc[3] = {c[0], c[1], c[2]};
                        nc[fd.d] += fd.d_sign;
                        Cube* nb = getBlockCross(this, nc[0], nc[1], nc[2], nx_neg, nx_pos, nz_neg, nz_pos);
                        block_type nbType = nb ? nb->getType() : STONE;

                        bool show;
                        if (hasFlag(bt, BF_LIQUID)) {
                            // Liquids: top + 4 sides, skip bottom. Render against air, or a
                            // different liquid (lava next to water shows until it hardens).
                            show = (f != 5) && (nbType == AIR || (hasFlag(nbType, BF_LIQUID) && nbType != bt));
                        } else {
                            block_type above = AIR;
                            if (nbType == LAVA && nc[1] + 1 < CHUNK_HEIGHT) {
                                Cube* a = getBlockCross(this, nc[0], nc[1] + 1, nc[2], nx_neg, nx_pos, nz_neg, nz_pos);
                                above = a ? a->getType() : AIR;
                            }
                            show = (nbType == AIR) || hasFlag(nbType, BF_CROSS) ||
                                   (hasFlag(nbType, BF_LIQUID) && !lavaCoversFace(nbType, fd.d, fd.d_sign, above)) ||
                                   (useFancyLeaves && (hasFlag(bt, BF_TRANSLUCENT) || hasFlag(nbType, BF_TRANSLUCENT)) &&
                                    fancyLeafFaceVisible(bt, nbType));
                        }
                        // Grass sides under snow get the snowy texture (snow_layer.h).
                        bool snowy = false;
                        if (show && bt == GRASS && f < 4) {
                            Cube* up = getBlockCross(this, c[0], c[1] + 1, c[2], nx_neg, nx_pos, nz_neg, nz_pos);
                            snowy = snow_layer::snowySide(bt, f, up ? up->getType() : AIR);
                        }
                        int val = show ? ((int)bt | (snowy ? snow_layer::SNOWY_SIDE_MASK_FLAG : 0)) : -1;
                        mask[u][v] = val;
                        int key = (show && useGreedy) ? mergeKey(fd, c, bt) : -1;
                        if (key != -1 && snowy) key |= snow_layer::SNOWY_SIDE_KEY_BIT;
                        mkey[u][v] = key;
                        if (val != -1) anyFace = true;
                    }
                }

                if (!anyFace) continue; // entire slice is air, skip greedy sweep

                // 2. Sweep mask and emit quads
                for (int u = 0; u < u_dim; u++) {
                    for (int v = v_start; v < v_end;) {
                        int bt = mask[u][v];
                        if (bt == -1) {
                            v++;
                            continue;
                        }
                        const bool snowySide = (bt & snow_layer::SNOWY_SIDE_MASK_FLAG) != 0;
                        bt &= ~snow_layer::SNOWY_SIDE_MASK_FLAG;

                        // Merge only faces with an identical key (mergeKey).
                        // Stop at v_end: rows past the section were never
                        // filled for this slice.
                        int h = 1, w = 1;
                        const int key = mkey[u][v];
                        if (useGreedy && key != -1) {
                            while (v + h < v_end && mkey[u][v + h] == key) h++;
                            w = 1;
                            while (u + w < u_dim) {
                                bool ok = true;
                                for (int dv = 0; dv < h && ok; dv++) ok = (mkey[u + w][v + dv] == key);
                                if (!ok) break;
                                w++;
                            }
                        }

                        float layer = snowySide ? (float)block_layers::GRASS_SNOW_SIDE_LAYER
                                                : (float)TextureArray::layerForFace((block_type)bt, f);
                        float d_val = (float)d + fd.d_sign * 0.5f;

                        // Greedy merge must not cross section boundary along the v
                        // axis (which is Y for side faces).
                        {
                            int h_max = v_end - v;
                            if (h > h_max) h = h_max;
                        }

                        // Water top face: per-vertex heights averaged with neighbors for a smooth surface.
                        float waterY[4] = {d_val, d_val, d_val, d_val};
                        const block_type fluid = (block_type)bt;
                        const bool liquid = hasFlag(fluid, BF_LIQUID);
                        if (liquid && f == 4) {
                            computeWaterTopCorners(blocks, waterLevels.get(), u, d, v, fd.u_sign, fd.v_sign, waterY,
                                                   nc, fluid);
                        }

                        float u_lo = (float)u - 0.5f, u_hi = (float)(u + w) - 0.5f;
                        float v_lo = (float)v - 0.5f, v_hi = (float)(v + h) - 0.5f;
                        float u0 = fd.u_sign > 0 ? u_lo : u_hi;
                        float u1 = fd.u_sign > 0 ? u_hi : u_lo;
                        float v0 = fd.v_sign > 0 ? v_lo : v_hi;
                        float v1 = fd.v_sign > 0 ? v_hi : v_lo;

                        float vp[4][3];
                        bool isWT = (liquid && f == 4);

                        // Vertex order: (u0,v0), (u0,v1), (u1,v1), (u1,v0)
                        vp[0][fd.d] = isWT ? waterY[0] : d_val;
                        vp[0][fd.u] = u0;
                        vp[0][fd.v] = v0;
                        vp[1][fd.d] = isWT ? waterY[1] : d_val;
                        vp[1][fd.u] = u0;
                        vp[1][fd.v] = v1;
                        vp[2][fd.d] = isWT ? waterY[2] : d_val;
                        vp[2][fd.u] = u1;
                        vp[2][fd.v] = v1;
                        vp[3][fd.d] = isWT ? waterY[3] : d_val;
                        vp[3][fd.u] = u1;
                        vp[3][fd.v] = v0;

                        bool isWaterSide = (liquid && f != 4 && f != 5 && fd.v == 1);
                        if (isWaterSide && waterLevels) {
                            int bc[3];
                            bc[fd.d] = d;
                            bc[fd.u] = u;
                            bc[fd.v] = v;
                            float topCorners[4];
                            computeWaterTopCorners(blocks, waterLevels.get(), bc[0], bc[1], bc[2], 1, -1, topCorners,
                                                   nc, fluid);
                            vp[1][fd.v] = topCorners[SIDE_TOP_IDX[f][0]];
                            vp[2][fd.v] = topCorners[SIDE_TOP_IDX[f][1]];
                        }

                        const float uvs[4][2] = {{0.f, 0.f}, {0.f, (float)h}, {(float)w, (float)h}, {(float)w, 0.f}};

                        // Per-vertex AO: check 3 corner neighbors per vertex
                        // For each vertex, find the block at that corner and the
                        // two side + one diagonal neighbor in the face's normal direction.
                        int skyLightVals[4], blockLightVals[4];
                        int bu[4], bv[4], cu[4], cv[4];
                        bu[0] = bu[1] = (fd.u_sign > 0) ? u : u + w - 1;
                        bu[2] = bu[3] = (fd.u_sign > 0) ? u + w - 1 : u;
                        bv[0] = bv[3] = (fd.v_sign > 0) ? v : v + h - 1;
                        bv[1] = bv[2] = (fd.v_sign > 0) ? v + h - 1 : v;
                        cu[0] = cu[1] = -fd.u_sign;
                        cu[2] = cu[3] = fd.u_sign;
                        cv[0] = cv[3] = -fd.v_sign;
                        cv[1] = cv[2] = fd.v_sign;

                        int ao[4];
                        for (int vi = 0; vi < 4; vi++) {
                            int bc[3];
                            bc[fd.d] = d;
                            bc[fd.u] = bu[vi];
                            bc[fd.v] = bv[vi];
                            int n[3] = {0, 0, 0};
                            n[fd.d] = fd.d_sign;
                            int su[3] = {0, 0, 0};
                            su[fd.u] = cu[vi];
                            int sv[3] = {0, 0, 0};
                            sv[fd.v] = cv[vi];

                            // Fast AO lookup using precomputed opacity cache
                            int px = bc[0] + n[0], py = bc[1] + n[1], pz = bc[2] + n[2];
                            int s1 = (py + su[1] >= 0 && py + su[1] < opaqueH)
                                         ? opaq[oIdx(px + su[0], py + su[1], pz + su[2])]
                                         : 0;
                            int s2 = (py + sv[1] >= 0 && py + sv[1] < opaqueH)
                                         ? opaq[oIdx(px + sv[0], py + sv[1], pz + sv[2])]
                                         : 0;
                            int cr = (py + su[1] + sv[1] >= 0 && py + su[1] + sv[1] < opaqueH)
                                         ? opaq[oIdx(px + su[0] + sv[0], py + su[1] + sv[1], pz + su[2] + sv[2])]
                                         : 0;
                            int aoVal = (s1 && s2) ? 0 : 3 - (s1 + s2 + cr);

                            ao[vi] = aoVal;

                            skyLightVals[vi] = slDirect(bc[0] + n[0], bc[1] + n[1], bc[2] + n[2]);
                            blockLightVals[vi] = blDirect(bc[0] + n[0], bc[1] + n[1], bc[2] + n[2]);
                        }

                        // Both liquids go in the liquid pass (lava draws opaque there).
                        bool isWater = liquid;

                        // Compute flow direction for liquid top faces.
                        // Packed into the ao byte's upper bits so the
                        // fragment shader can scroll the UV directionally.
                        uint8_t flowBits = 0;
                        if (isWater && f == 4 && waterLevels) {
                            size_t wi = static_cast<size_t>(u) * CHUNK_HEIGHT * CHUNK_SIZE + d * CHUNK_SIZE + v;
                            uint8_t raw = waterLevels.get()[wi];
                            if (!waterIsSource(raw) && !waterIsFalling(raw)) {
                                int myLvl = waterFlowLevel(raw);
                                float fx = 0, fz = 0;
                                // Minecraft flow direction: accumulate a vector pointing
                                // downhill (from higher water toward lower water).
                                // For each neighbor:
                                //   - lower level (more water) → push away from it (outward)
                                //   - higher level (less water) → pull toward it (outward)
                                //   - AIR → strong pull toward it (cliff edge)
                                // +X / -X neighbors
                                for (int dx : {-1, 1}) {
                                    int nx = u + dx;
                                    block_type nbt;
                                    uint8_t nraw = 0;
                                    if (nx >= 0 && nx < CHUNK_SIZE) {
                                        nbt = getBlock(nx, d, v)->getType();
                                        if (nbt == fluid)
                                            nraw =
                                                waterLevels.get()[static_cast<size_t>(nx) * CHUNK_HEIGHT * CHUNK_SIZE +
                                                                  d * CHUNK_SIZE + v];
                                    } else {
                                        Cube* nb = getBlockCross(this, nx, d, v, nx_neg, nx_pos, nz_neg, nz_pos);
                                        nbt = nb ? nb->getType() : STONE;
                                        if (nbt == fluid) {
                                            Chunk* nc = (dx < 0) ? nx_neg : nx_pos;
                                            if (nc) nraw = nc->getWaterLevel(dx < 0 ? CHUNK_SIZE - 1 : 0, d, v);
                                        }
                                    }
                                    if (nbt == AIR) {
                                        fx += dx * 8;
                                    } else if (nbt == fluid) {
                                        int nLvl = waterIsSource(nraw) ? 0 : waterFlowLevel(nraw);
                                        // Flow points from low level (strong) to high level (weak)
                                        // dx points toward neighbor, so if neighbor has more water
                                        // (lower level), flow is away from it (subtract)
                                        fx += dx * (nLvl - myLvl);
                                    }
                                }
                                // +Z / -Z neighbors
                                for (int dz : {-1, 1}) {
                                    int nz = v + dz;
                                    block_type nbt;
                                    uint8_t nraw = 0;
                                    if (nz >= 0 && nz < CHUNK_SIZE) {
                                        nbt = getBlock(u, d, nz)->getType();
                                        if (nbt == fluid)
                                            nraw =
                                                waterLevels.get()[static_cast<size_t>(u) * CHUNK_HEIGHT * CHUNK_SIZE +
                                                                  d * CHUNK_SIZE + nz];
                                    } else {
                                        Cube* nb = getBlockCross(this, u, d, nz, nx_neg, nx_pos, nz_neg, nz_pos);
                                        nbt = nb ? nb->getType() : STONE;
                                        if (nbt == fluid) {
                                            Chunk* nc = (dz < 0) ? nz_neg : nz_pos;
                                            if (nc) nraw = nc->getWaterLevel(u, d, dz < 0 ? CHUNK_SIZE - 1 : 0);
                                        }
                                    }
                                    if (nbt == AIR) {
                                        fz += dz * 8;
                                    } else if (nbt == fluid) {
                                        int nLvl = waterIsSource(nraw) ? 0 : waterFlowLevel(nraw);
                                        fz += dz * (nLvl - myLvl);
                                    }
                                }
                                if (fx != 0 || fz != 0) {
                                    int angleIdx = ((int)roundf(atan2f(fz, fx) / (3.14159265f / 8.0f)) + 16) % 16;
                                    flowBits = FLOW_HAS_DIR_BIT | ((angleIdx & FLOW_ANGLE_MASK) << FLOW_ANGLE_SHIFT);
                                }
                            }
                        }

                        auto& idx = isWater ? sm.waterIdx : sm.opaqueIdx;
                        unsigned int& base = isWater ? waterBase : opaqueBase;

                        if (isWater) {
                            size_t off = sm.waterVerts.size();
                            sm.waterVerts.resize(off + 4 * WATER_BYTES_PER_VERT);
                            WaterVertex* wdst = reinterpret_cast<WaterVertex*>(&sm.waterVerts[off]);
                            for (int vi = 0; vi < 4; vi++) {
                                wdst->px = (vp[vi][0] + worldOff[0]) * 2.0f;
                                wdst->py = (vp[vi][1] + worldOff[1]) * 2.0f;
                                wdst->pz = (vp[vi][2] + worldOff[2]) * 2.0f;
                                wdst->u = (uint8_t)uvs[vi][0];
                                wdst->v = (uint8_t)uvs[vi][1];
                                wdst->normalIdx = (uint8_t)f;
                                wdst->texLayer = (uint8_t)layer;
                                wdst->ao = (uint8_t)(ao[vi] & 0x03) | flowBits;
                                wdst->packedLight = (uint8_t)(skyLightVals[vi] * 16 + blockLightVals[vi]);
                                wdst++;
                            }
                        } else {
                            size_t off = sm.verts.size();
                            sm.verts.resize(off + 4 * BYTES_PER_VERT);
                            PackedVertex* dst = reinterpret_cast<PackedVertex*>(&sm.verts[off]);
                            for (int vi = 0; vi < 4; vi++) {
                                dst->px = (int16_t)((vp[vi][0] + worldOff[0]) * 2.0f);
                                dst->py = (int16_t)((vp[vi][1] + worldOff[1]) * 2.0f);
                                dst->pz = (int16_t)((vp[vi][2] + worldOff[2]) * 2.0f);
                                dst->u = (uint8_t)uvs[vi][0];
                                dst->v = (uint8_t)uvs[vi][1];
                                dst->normalIdx = (uint8_t)f;
                                dst->texLayer = (uint8_t)layer;
                                dst->ao = (uint8_t)ao[vi];
                                dst->packedLight = (uint8_t)(skyLightVals[vi] * 16 + blockLightVals[vi]);
                                dst++;
                            }
                        }
                        bool flipDiag = (ao[0] + ao[2] > ao[1] + ao[3]);
                        if (flipDiag) {
                            idx.push_back(base);
                            idx.push_back(base + 1);
                            idx.push_back(base + 2);
                            idx.push_back(base + 2);
                            idx.push_back(base + 3);
                            idx.push_back(base);
                        } else {
                            idx.push_back(base + 1);
                            idx.push_back(base + 2);
                            idx.push_back(base + 3);
                            idx.push_back(base + 3);
                            idx.push_back(base);
                            idx.push_back(base + 1);
                        }
                        base += 4;

                        if (useGreedy) {
                            for (int du = 0; du < w; du++)
                                for (int dv = 0; dv < h; dv++) mask[u + du][v + dv] = mkey[u + du][v + dv] = -1;
                        }
                        v += h;
                    }
                }
            }
        }

        // --- Cross-quad pass for plants in this section ---
        // Each plane emits 4 verts and a doubled index list (6 forward + 6
        // reversed) so the plant is double-sided without duplicating
        // vertex data. Two planes per plant = 8 verts + 24 indices.
        for (int x = 0; x < CHUNK_SIZE; ++x) {
            for (int y = yMin; y < yMax; ++y) {
                for (int z = 0; z < CHUNK_SIZE; ++z) {
                    block_type bt = getBlock(x, y, z)->getType();
                    // Torches are 3D sticks drawn by TorchModel, not meshed.
                    if (!hasFlag(bt, BF_CROSS) || bt == TORCH) continue;
                    float layer = (float)TextureArray::layerForFace(bt, 0);
                    uint8_t packedLight = (uint8_t)(getSkyLight(x, y, z) * 16 + getBlockLight(x, y, z));
                    float wx = (float)(x + chunkX * CHUNK_SIZE);
                    float wy = (float)y;
                    float wz = (float)z + chunkY * CHUNK_SIZE;
                    // `aoVals`: per-corner AO (snow layer tops); null = full bright.
                    auto emitPlane = [&](float p[4][3], uint8_t normalIdx, const uint8_t* aoVals = nullptr) {
                        size_t off = sm.verts.size();
                        sm.verts.resize(off + 4 * BYTES_PER_VERT);
                        PackedVertex* dst = reinterpret_cast<PackedVertex*>(&sm.verts[off]);
                        constexpr uint8_t uv[4][2] = {{0, 0}, {0, 1}, {1, 1}, {1, 0}};
                        for (int vi = 0; vi < 4; ++vi) {
                            dst->px = (int16_t)(p[vi][0] * 2.0f);
                            dst->py = (int16_t)(p[vi][1] * 2.0f);
                            dst->pz = (int16_t)(p[vi][2] * 2.0f);
                            dst->u = uv[vi][0];
                            dst->v = uv[vi][1];
                            dst->normalIdx = normalIdx;
                            dst->texLayer = (uint8_t)layer;
                            dst->ao = aoVals ? static_cast<uint8_t>(aoVals[vi] | AO_TWO_SIDED) : CROSS_QUAD_AO;
                            dst->packedLight = packedLight;
                            dst++;
                        }
                        unsigned int b = opaqueBase;
                        // Split along the diagonal that keeps AO smooth.
                        const bool flip = aoVals && aoVals[0] + aoVals[2] < aoVals[1] + aoVals[3];
                        const unsigned int r = flip ? 1u : 0u;
                        sm.crossIdx.push_back(b + r);
                        sm.crossIdx.push_back(b + ((1 + r) & 3));
                        sm.crossIdx.push_back(b + ((2 + r) & 3));
                        sm.crossIdx.push_back(b + ((2 + r) & 3));
                        sm.crossIdx.push_back(b + ((3 + r) & 3));
                        sm.crossIdx.push_back(b + r);
                        opaqueBase += 4;
                    };
                    if (bt == SNOW_LAYER) {
                        // A box lowered to a 2/16 slab in vert.shd (snow_layer.h).
                        for (int f = 0; f < snow_layer::FACE_COUNT; ++f) {
                            if (f < 4) {
                                Cube* nb = getBlockCross(this, x + snow_layer::NEIGHBOR[f][0], y,
                                                         z + snow_layer::NEIGHBOR[f][2], nx_neg, nx_pos, nz_neg, nz_pos);
                                if (!snow_layer::sideVisible(nb ? nb->getType() : STONE)) continue;
                            }
                            float quad[4][3];
                            snow_layer::faceCorners(wx, wy, wz, f, quad);
                            if (f == 4) {
                                uint8_t aoVals[4];
                                snow_layer::topCornerAO(
                                    x, y, z,
                                    [&](int i, int j, int k) { return j >= 0 && j < opaqueH && opaq[oIdx(i, j, k)]; },
                                    aoVals);
                                emitPlane(quad, 4, aoVals);
                            } else {
                                emitPlane(quad, static_cast<uint8_t>(f));
                            }
                        }
                        continue;
                    }
                    if (bt == FIRE) {
                        // Not standing on anything: a sheet of flame on each
                        // flammable side, laid like a vine (fire_rules.h).
                        auto typeAt = [&](int i, int j, int k) -> block_type {
                            if (j < 0 || j >= CHUNK_HEIGHT) return AIR;
                            Cube* c = getBlockCross(this, i, j, k, nx_neg, nx_pos, nz_neg, nz_pos);
                            return c ? c->getType() : STONE;
                        };
                        if (const uint8_t sheets = fire::sideSheets(x, y, z, typeAt)) {
                            for (int s = 0; s < 4; ++s) {
                                if ((sheets & (1u << s)) == 0) continue;
                                float quad[4][3];
                                vine::quadCorners(wx, wy, wz, s, quad);
                                emitPlane(quad, vine::NORMAL_IDX[s]);
                            }
                            continue;
                        }
                    }
                    if (bt == VINE) {
                        // One flat quad per covered side (vine.h).
                        uint8_t sides = getWaterLevel(x, y, z);
                        if (!vine::validState(sides)) sides = vine::ALL_SIDES;
                        for (int s = 0; s < 4; ++s) {
                            if ((sides & (1u << s)) == 0) continue;
                            float quad[4][3];
                            vine::quadCorners(wx, wy, wz, s, quad);
                            emitPlane(quad, vine::NORMAL_IDX[s]);
                        }
                        continue;
                    }
                    float planeA[4][3], planeB[4][3];
                    crossQuadCorners(wx, wy, wz, planeA, planeB);
                    emitPlane(planeA, 4);
                    emitPlane(planeB, 4);
                }
            }
        }
    } // end per-section loop

    // ---- Stitch section meshes into pendingMesh ----
    // Opaque and water are now separate: opaque uses PackedVertex (int16),
    // water uses WaterVertex (float32). Each gets its own VBO.
    {
        pendingMesh.verts.clear();
        pendingMesh.waterVerts.clear();
        pendingMesh.opaqueIdx.clear();
        pendingMesh.crossIdx.clear();
        pendingMesh.waterIdx.clear();

        unsigned int opaqueVertOff = 0, waterVertOff = 0;
        for (int s = 0; s < NUM_SECTIONS; s++) {
            auto& sm = sectionMeshes[s];
            // Record each section's index subrange (per region) so cave
            // culling can draw a subset of sections later.
            auto& r = pendingMesh.ranges[s];
            r.opaqueStart = (uint32_t)pendingMesh.opaqueIdx.size();
            r.crossStart = (uint32_t)pendingMesh.crossIdx.size();
            r.waterStart = (uint32_t)pendingMesh.waterIdx.size();
            // Opaque + cross plants share the same VBO, so both use opaqueVertOff.
            pendingMesh.verts.insert(pendingMesh.verts.end(), sm.verts.begin(), sm.verts.end());
            for (auto idx_val : sm.opaqueIdx) pendingMesh.opaqueIdx.push_back(idx_val + opaqueVertOff);
            for (auto idx_val : sm.crossIdx) pendingMesh.crossIdx.push_back(idx_val + opaqueVertOff);
            opaqueVertOff += (unsigned int)(sm.verts.size() / BYTES_PER_VERT);
            // Water
            pendingMesh.waterVerts.insert(pendingMesh.waterVerts.end(), sm.waterVerts.begin(), sm.waterVerts.end());
            for (auto idx_val : sm.waterIdx) pendingMesh.waterIdx.push_back(idx_val + waterVertOff);
            lavaTrianglesFirst(pendingMesh.waterIdx, r.waterStart, pendingMesh.waterIdx.size(), sm.waterVerts.data(),
                               waterVertOff);
            waterVertOff += (unsigned int)(sm.waterVerts.size() / WATER_BYTES_PER_VERT);
            r.opaqueCount = (uint32_t)pendingMesh.opaqueIdx.size() - r.opaqueStart;
            r.crossCount = (uint32_t)pendingMesh.crossIdx.size() - r.crossStart;
            r.waterCount = (uint32_t)pendingMesh.waterIdx.size() - r.waterStart;
        }
        // Section connectivity: recompute only sections rebuilt this pass;
        // clean sections keep their previously computed mask.
        for (int s = 0; s < NUM_SECTIONS; s++) {
            pendingMesh.sectionConn[s] = (sectionDirty & (1u << s))
                                             ? secvis::computeSectionConnectivity(sections[s].get())
                                             : sectionConn[s];
        }
        pendingMesh.ready = true;
    }

    g_frame.meshBuildMs += (glfwGetTime() - _buildStart) * 1000.0;
    g_frame.meshBuilds++;
}

void Chunk::buildMesh(const NeighborChunks& nc) {
    buildMeshData(nc);
}

Chunk::NeighborBorders Chunk::snapshotBorders(const NeighborChunks& nc) {
    NeighborBorders nb;
    // Snapshot one cardinal edge column of a neighbor chunk.
    // (lx,lz) is which local column to read (the edge facing us).
    // edgeIdx(x,z) picks the flat iteration index (X or Z, whichever runs).
    auto snapshotEdge = [](Chunk* n, bool xAxis, int edgeLocal, NeighborBorder& out) {
        if (!n) return;
        out.valid = true;
        // Read light from flat skyLight when it's allocated (may contain
        // recent BFS writes not yet compressed into sparse). Fall back to
        // sparse otherwise — both forms stay in sync except during active
        // BFS mutation windows.
        const uint8_t* flat = n->skyLight.get();
        for (int i = 0; i < CHUNK_SIZE; i++)
            for (int y = 0; y < CHUNK_HEIGHT; y++) {
                int lx = xAxis ? edgeLocal : i;
                int lz = xAxis ? i : edgeLocal;
                out.types[i][y] = n->getBlock(lx, y, lz)->getType();
                out.lightBorder[i][y] = flat ? flat[lightIdx(lx, y, lz)] : n->sparseLight.get(lx, y, lz);
                out.waterBorder[i][y] = n->getWaterLevel(lx, y, lz);
            }
    };
    snapshotEdge(nc.nxNeg, true, CHUNK_SIZE - 1, nb.xNeg);
    snapshotEdge(nc.nxPos, true, 0, nb.xPos);
    snapshotEdge(nc.nzNeg, false, CHUNK_SIZE - 1, nb.zNeg);
    snapshotEdge(nc.nzPos, false, 0, nb.zPos);
    auto snapshotDiag = [](Chunk* dc, int lx, int lz, DiagonalCorner& out) {
        if (!dc) return;
        out.valid = true;
        for (int y = 0; y < CHUNK_HEIGHT; y++) {
            out.types[y] = dc->getBlock(lx, y, lz)->getType();
            out.waterBorder[y] = dc->getWaterLevel(lx, y, lz);
        }
    };
    snapshotDiag(nc.dNN, CHUNK_SIZE - 1, CHUNK_SIZE - 1, nb.dNN);
    snapshotDiag(nc.dNP, CHUNK_SIZE - 1, 0, nb.dNP);
    snapshotDiag(nc.dPN, 0, CHUNK_SIZE - 1, nb.dPN);
    snapshotDiag(nc.dPP, 0, 0, nb.dPP);
    return nb;
}

// buildMeshFromData and its border-sampler helpers live in src/chunk_mesh.cpp
// (GL-free TU so tests can exercise the builder without an OpenGL context).

void Chunk::buildMeshDataAsync(const NeighborBorders& borders) {
    auto start = std::chrono::steady_clock::now();
    auto flat = decompressBlocks();
    ensureSkyLightFlat();
    pendingMesh = buildMeshFromData(flat.get(), skyLight.get(), waterLevels.get(), maxSolidY, chunkX, chunkY, borders);
    auto end = std::chrono::steady_clock::now();
    g_frame.meshBuildMs += std::chrono::duration<double, std::milli>(end - start).count();
    g_frame.meshBuilds++;
}

void Chunk::uploadMesh() {
    if (!pendingMesh.ready) return;

    // --- Opaque VBO/VAO (int16 positions, 12-byte PackedVertex) ---
    if (chunkVAO == 0) {
        glGenVertexArrays(1, &chunkVAO);
        glGenBuffers(1, &chunkVBO);
        glGenBuffers(1, &chunkEBO);
    }
    glBindVertexArray(chunkVAO);
    glBindBuffer(GL_ARRAY_BUFFER, chunkVBO);
    glBufferData(GL_ARRAY_BUFFER, pendingMesh.verts.size(), pendingMesh.verts.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, chunkEBO);
    // Pack opaque cube-face indices first, then cross-plant indices. Render
    // splits the draw at the boundary so we can disable GL_CULL_FACE for
    // the plant tail without emitting reverse-winding duplicates.
    size_t opaqueIdxBytes = pendingMesh.opaqueIdx.size() * sizeof(unsigned int);
    size_t crossIdxBytes = pendingMesh.crossIdx.size() * sizeof(unsigned int);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, opaqueIdxBytes + crossIdxBytes, nullptr, GL_STATIC_DRAW);
    if (opaqueIdxBytes) glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0, opaqueIdxBytes, pendingMesh.opaqueIdx.data());
    if (crossIdxBytes)
        glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, opaqueIdxBytes, crossIdxBytes, pendingMesh.crossIdx.data());
    constexpr int STRIDE = 12;
    glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, STRIDE, nullptr);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_UNSIGNED_BYTE, GL_FALSE, STRIDE, (void*)6);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 1, GL_UNSIGNED_BYTE, GL_FALSE, STRIDE, (void*)8);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(3, 1, GL_UNSIGNED_BYTE, GL_FALSE, STRIDE, (void*)9);
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(4, 1, GL_UNSIGNED_BYTE, GL_FALSE, STRIDE, (void*)10);
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(5, 1, GL_UNSIGNED_BYTE, GL_FALSE, STRIDE, (void*)11);
    glEnableVertexAttribArray(5);
    glBindVertexArray(0);

    // --- Water VBO/VAO (float32 positions, 18-byte WaterVertex) ---
    if (waterVAO == 0) {
        glGenVertexArrays(1, &waterVAO);
        glGenBuffers(1, &waterVBO);
        glGenBuffers(1, &waterEBO);
    }
    glBindVertexArray(waterVAO);
    glBindBuffer(GL_ARRAY_BUFFER, waterVBO);
    glBufferData(GL_ARRAY_BUFFER, pendingMesh.waterVerts.size(), pendingMesh.waterVerts.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, waterEBO);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, pendingMesh.waterIdx.size() * sizeof(unsigned int),
                 pendingMesh.waterIdx.data(), GL_STATIC_DRAW);
    constexpr int WSTRIDE = 20;
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, WSTRIDE, nullptr); // float pos at offset 0
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_UNSIGNED_BYTE, GL_FALSE, WSTRIDE, (void*)12);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 1, GL_UNSIGNED_BYTE, GL_FALSE, WSTRIDE, (void*)14);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(3, 1, GL_UNSIGNED_BYTE, GL_FALSE, WSTRIDE, (void*)15);
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(4, 1, GL_UNSIGNED_BYTE, GL_FALSE, WSTRIDE, (void*)16);
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(5, 1, GL_UNSIGNED_BYTE, GL_FALSE, WSTRIDE, (void*)17);
    glEnableVertexAttribArray(5);
    glBindVertexArray(0);

    opaqueIndexCount = (int)pendingMesh.opaqueIdx.size();
    crossIndexCount = (int)pendingMesh.crossIdx.size();
    waterIndexCount = (int)pendingMesh.waterIdx.size();
    // Cave-culling metadata travels with the mesh so ranges always match
    // the buffers uploaded just above. Sections dirtied after this mesh
    // was built keep CONN_ALL via markSectionDirty (never wrongly cull).
    for (int s = 0; s < NUM_SECTIONS; s++) {
        sectionRanges[s] = pendingMesh.ranges[s];
        if (!(dirtyDuringBuild & (1u << s))) sectionConn[s] = pendingMesh.sectionConn[s];
    }
    // Clear the bits that the uploaded mesh was built from, then restore
    // any bits that were re-set during the build (e.g., by the water sim
    // creating new cells in the same section). Without the restore, rapid
    // changes in the same section get silently dropped.
    sectionDirty &= ~builtDirtyMask;
    sectionDirty |= dirtyDuringBuild;
    builtDirtyMask = 0;
    dirtyDuringBuild = 0;

    // Free all CPU-side vectors in one shot via destructor of the old
    // MeshData. Replaces the previous manual clear()/shrink_to_fit()
    // dance that was easy to miss fields in (waterVerts got leaked).
    pendingMesh = MeshData{};
    // Compress skyLight to sparse form to reclaim the 32 KB flat buffer.
    // Next access (mesh rebuild, BFS) will decompress on demand.
    compressSkyLight();
}

std::vector<Cube*> Chunk::render(const Shader& /*shaderProgram*/, const NeighborChunks& nc) {
    framesSinceRender = 0;
    if (pendingMesh.ready) {
        uploadMesh();
    } else if (isMeshDirty() && !meshBuildInFlight && g_frame.meshBuildBudget > 0) {
        buildMesh(nc);
        uploadMesh();
        g_frame.meshBuildBudget--;
    }

    // Cave culling: draw only BFS-visible sections. Contiguous visible
    // sections merge into one glDrawElements to keep draw calls low; the
    // all-visible mask takes the same single-draw path as before culling.
    // `emit(startIdx, count, regionBaseIdx)` issues one ranged draw.
    auto drawRuns = [this](auto&& rangeOf, auto&& emit) {
        int runStart = -1;
        uint32_t runFirst = 0, runCount = 0;
        for (int s = 0; s <= NUM_SECTIONS; s++) {
            bool vis = s < NUM_SECTIONS && (visibleSections & (1u << s));
            uint32_t cnt = vis ? rangeOf(s).second : 0;
            if (vis && cnt > 0) {
                if (runStart < 0) {
                    runStart = s;
                    runFirst = rangeOf(s).first;
                    runCount = 0;
                }
                runCount += cnt;
            } else if (runStart >= 0) {
                emit(runFirst, runCount);
                runStart = -1;
            }
        }
    };

    if ((opaqueIndexCount > 0 || crossIndexCount > 0) && visibleSections != 0) {
        glBindVertexArray(chunkVAO);
        if (opaqueIndexCount > 0) {
            if (visibleSections == 0xFF) {
                glDrawElements(GL_TRIANGLES, opaqueIndexCount, GL_UNSIGNED_INT, nullptr);
                g_frame.opaqueTriangles += opaqueIndexCount / 3;
                g_frame.vertexCount += opaqueIndexCount / 6 * 4;
                g_frame.opaqueDrawCalls++;
            } else {
                drawRuns(
                    [this](int s) {
                        return std::pair<uint32_t, uint32_t>{sectionRanges[s].opaqueStart,
                                                             sectionRanges[s].opaqueCount};
                    },
                    [](uint32_t first, uint32_t count) {
                        glDrawElements(GL_TRIANGLES, (GLsizei)count, GL_UNSIGNED_INT,
                                       (const void*)(static_cast<size_t>(first) * sizeof(unsigned int)));
                        g_frame.opaqueTriangles += (int)count / 3;
                        g_frame.vertexCount += (int)count / 6 * 4;
                        g_frame.opaqueDrawCalls++;
                    });
            }
        }
        if (crossIndexCount > 0) {
            // Cross-plant pass: disable cull so each quad is visible from
            // both sides without duplicating reverse-winding indices.
            // Cross region sits after the opaque region in the same EBO.
            glDisable(GL_CULL_FACE);
            const size_t crossBase = static_cast<size_t>(opaqueIndexCount);
            if (visibleSections == 0xFF) {
                glDrawElements(GL_TRIANGLES, crossIndexCount, GL_UNSIGNED_INT,
                               (const void*)(crossBase * sizeof(unsigned int)));
                g_frame.opaqueTriangles += crossIndexCount / 3;
                g_frame.vertexCount += crossIndexCount / 6 * 4;
                g_frame.opaqueDrawCalls++;
            } else {
                drawRuns(
                    [this](int s) {
                        return std::pair<uint32_t, uint32_t>{sectionRanges[s].crossStart, sectionRanges[s].crossCount};
                    },
                    [crossBase](uint32_t first, uint32_t count) {
                        glDrawElements(GL_TRIANGLES, (GLsizei)count, GL_UNSIGNED_INT,
                                       (const void*)((crossBase + first) * sizeof(unsigned int)));
                        g_frame.opaqueTriangles += (int)count / 3;
                        g_frame.vertexCount += (int)count / 6 * 4;
                        g_frame.opaqueDrawCalls++;
                    });
            }
            glEnable(GL_CULL_FACE);
        }
    }
    return {};
}

void Chunk::renderWater(const Shader& /*shaderProgram*/, Chunk* /*nx_neg*/, Chunk* /*nx_pos*/, Chunk* /*nz_neg*/,
                        Chunk* /*nz_pos*/) {
    if (waterIndexCount <= 0 || visibleSections == 0) return;
    glBindVertexArray(waterVAO);
    if (visibleSections == 0xFF) {
        glDrawElements(GL_TRIANGLES, waterIndexCount, GL_UNSIGNED_INT, nullptr);
        g_frame.waterTriangles += waterIndexCount / 3;
        g_frame.waterDrawCalls++;
        return;
    }
    int runStart = -1;
    uint32_t runFirst = 0, runCount = 0;
    for (int s = 0; s <= NUM_SECTIONS; s++) {
        bool vis = s < NUM_SECTIONS && (visibleSections & (1u << s));
        uint32_t cnt = vis ? sectionRanges[s].waterCount : 0;
        if (vis && cnt > 0) {
            if (runStart < 0) {
                runStart = s;
                runFirst = sectionRanges[s].waterStart;
                runCount = 0;
            }
            runCount += cnt;
        } else if (runStart >= 0) {
            glDrawElements(GL_TRIANGLES, (GLsizei)runCount, GL_UNSIGNED_INT,
                           (const void*)(static_cast<size_t>(runFirst) * sizeof(unsigned int)));
            g_frame.waterTriangles += (int)runCount / 3;
            g_frame.waterDrawCalls++;
            runStart = -1;
        }
    }
}

void Chunk::destroyBlock(int x, int y, int z) {
    // setBlockType marks the affected section (+ boundary neighbors) dirty.
    setBlockType(x, y, z, AIR);
}

// Sky light darkening: light removal BFS when a block is placed
static void darkenSkyLightLocal(Cube* blocks, uint8_t* skyLight, int x, int y, int z) {
    auto idx = [](int bx, int by, int bz) -> size_t {
        return static_cast<size_t>(bx) * CHUNK_HEIGHT * CHUNK_SIZE + static_cast<size_t>(by) * CHUNK_SIZE + bz;
    };
    static const int DIRS[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};

    // Phase 1: zero the placed block's sky light and any direct sky column below it
    {
        size_t i = idx(x, y, z);
        skyLight[i] = skyLight[i] & 0xF;
    } // zero sky nibble, keep block

    struct Node {
        int x, y, z;
        uint8_t oldLight;
    };
    std::vector<Node> removeQueue;
    removeQueue.reserve(256);

    // Walk column downward — block breaks the sky column
    for (int by = y - 1; by >= 0; by--) {
        if (hasFlag(blocks[idx(x, by, z)].getType(), BF_OPAQUE)) break;
        size_t bi = idx(x, by, z);
        if (unpackSky(skyLight[bi]) != 15) break;
        uint8_t old = unpackSky(skyLight[bi]);
        skyLight[bi] = skyLight[bi] & 0xF; // zero sky nibble
        removeQueue.push_back({x, by, z, old});
    }

    // Seed removal from the placed block's neighbors too
    for (auto& d : DIRS) {
        int nx = x + d[0], ny = y + d[1], nz = z + d[2];
        if (nx < 0 || nx >= CHUNK_SIZE || ny < 0 || ny >= CHUNK_HEIGHT || nz < 0 || nz >= CHUNK_SIZE) continue;
        if (hasFlag(blocks[idx(nx, ny, nz)].getType(), BF_OPAQUE)) continue;
        // Only seed neighbors that had less than max light (those derived from this block)
    }

    // Phase 2: BFS light removal from zeroed positions
    std::vector<Node> relightSeeds;
    relightSeeds.reserve(64);
    size_t head = 0;
    while (head < removeQueue.size()) {
        auto [cx, cy, cz, oldLight] = removeQueue[head++];
        for (auto& d : DIRS) {
            int nx = cx + d[0], ny = cy + d[1], nz = cz + d[2];
            if (nx < 0 || nx >= CHUNK_SIZE || ny < 0 || ny >= CHUNK_HEIGHT || nz < 0 || nz >= CHUNK_SIZE) continue;
            if (hasFlag(blocks[idx(nx, ny, nz)].getType(), BF_OPAQUE)) continue;
            size_t ni = idx(nx, ny, nz);
            uint8_t neighborLight = unpackSky(skyLight[ni]);
            if (neighborLight > 0 && neighborLight < oldLight) {
                skyLight[ni] = skyLight[ni] & 0xF; // zero sky nibble
                removeQueue.push_back({nx, ny, nz, neighborLight});
            } else if (neighborLight >= oldLight && neighborLight > 0) {
                relightSeeds.push_back({nx, ny, nz, neighborLight});
            }
        }
    }

    // Phase 3: BFS re-propagation from boundary seeds
    struct LightNode {
        int x, y, z;
    };
    std::vector<LightNode> lightQueue;
    lightQueue.reserve(256);
    for (auto& s : relightSeeds) {
        lightQueue.push_back({s.x, s.y, s.z});
    }
    head = 0;
    while (head < lightQueue.size()) {
        auto [cx, cy, cz] = lightQueue[head++];
        uint8_t light = unpackSky(skyLight[idx(cx, cy, cz)]);
        if (light <= 1) continue;
        for (auto& d : DIRS) {
            int nx = cx + d[0], ny = cy + d[1], nz = cz + d[2];
            if (nx < 0 || nx >= CHUNK_SIZE || ny < 0 || ny >= CHUNK_HEIGHT || nz < 0 || nz >= CHUNK_SIZE) continue;
            if (hasFlag(blocks[idx(nx, ny, nz)].getType(), BF_OPAQUE)) continue;
            // Sky column: light=15 propagates downward without attenuation
            uint8_t propagated = (light == 15 && d[1] == -1) ? 15 : (light - 1);
            size_t ni = idx(nx, ny, nz);
            if (unpackSky(skyLight[ni]) >= propagated) continue;
            skyLight[ni] = (propagated << 4) | (skyLight[ni] & 0xF);
            lightQueue.push_back({nx, ny, nz});
        }
    }
}

const std::vector<glm::ivec3>& Chunk::torchCells() {
    if (!torchCellsDirty) return torchCellCache;
    torchCellsDirty = false;
    torchCellCache.clear();
    for (int s = 0; s < NUM_SECTIONS; s++) {
        if (!sections[s]) continue;
        const auto& palette = sections[s]->getPalette();
        // The palette can list types no longer present; the scan settles it.
        if (std::find(palette.begin(), palette.end(), static_cast<uint8_t>(TORCH)) == palette.end()) continue;
        for (int x = 0; x < CHUNK_SIZE; x++)
            for (int ly = 0; ly < 16; ly++)
                for (int z = 0; z < CHUNK_SIZE; z++)
                    if (sections[s]->getBlock(x, ly, z) == TORCH) torchCellCache.emplace_back(x, s * 16 + ly, z);
    }
    return torchCellCache;
}

void Chunk::placeBlock(int x, int y, int z, block_type type) {
    // setBlockType marks the affected section (+ boundary neighbors) dirty.
    setBlockType(x, y, z, type);
    setWaterLevel(x, y, z, 0);
    if (y > maxSolidY) maxSolidY = y;
    // Plants and torches don't block the sky.
    if (hasFlag(type, BF_CROSS)) return;
    auto flat = decompressBlocks();
    ensureSkyLightFlat(); // BFS modifies the flat skyLight
    darkenSkyLightLocal(flat.get(), skyLight.get(), x, y, z);
    sparseLight.loadFromFlat(skyLight.get()); // persist changes back to sparse
    // Note: darkenSkyLightLocal may modify light in adjacent sections,
    // so mark all sections dirty for light-affected rebuilds.
    // TODO: track which sections darkenSkyLightLocal touches for finer-grained dirtyness.
    sectionDirty = 0xFF;
}

int Chunk::getLocalHeight(int x, int y) {
    return heights[x][y];
}

int Chunk::getGlobalHeight(int x, int y) {
    int lx = ((x % CHUNK_SIZE) + CHUNK_SIZE) % CHUNK_SIZE;
    int lz = ((y % CHUNK_SIZE) + CHUNK_SIZE) % CHUNK_SIZE;
    return heights[lx][lz];
}

void Chunk::destroy() {
    if (chunkVAO) {
        glDeleteVertexArrays(1, &chunkVAO);
        chunkVAO = 0;
    }
    if (chunkVBO) {
        glDeleteBuffers(1, &chunkVBO);
        chunkVBO = 0;
    }
    if (chunkEBO) {
        glDeleteBuffers(1, &chunkEBO);
        chunkEBO = 0;
    }
    if (waterVAO) {
        glDeleteVertexArrays(1, &waterVAO);
        waterVAO = 0;
    }
    if (waterVBO) {
        glDeleteBuffers(1, &waterVBO);
        waterVBO = 0;
    }
    if (waterEBO) {
        glDeleteBuffers(1, &waterEBO);
        waterEBO = 0;
    }
    for (int i = 0; i < NUM_SECTIONS; i++) sections[i].reset();
    skyLight.reset();
}

Chunk::~Chunk() {
    if (skyLight) destroy();
}
