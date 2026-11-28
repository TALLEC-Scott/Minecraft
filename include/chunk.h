/**
 * @file chunk.h
 * @brief Defines the Chunk class, representing a chunk of a 3D world.
 */

#pragma once

#include <cstring>
#include <memory>
#include <vector>
#include <cstdint>
#include "gl_header.h"
#include <glm/glm.hpp>
#include "cube.h"
#include "chunk_section.h"
#include "light_data.h"
#include "mesh_types.h"
#include "chunk_mesh.h"
#include "shader.h"
#include "skylight.h"
#include "sparse_skylight.h"
#include "TerrainGenerator.h"
#include "biome_tint.h"

static constexpr int NUM_SECTIONS = CHUNK_HEIGHT / 16;

// CPU-side chunk data — no GL resources, safe to build on worker threads
struct ChunkData {
    std::unique_ptr<ChunkSection> sections[NUM_SECTIONS];
    std::shared_ptr<uint8_t[]> skyLight;    // packed: high nibble = sky, low nibble = block
    std::shared_ptr<uint8_t[]> waterLevels; // per-block water level (0=source, 1-7=flow)
    int heights[CHUNK_SIZE][CHUNK_SIZE]{};
    Biome biomes[CHUNK_SIZE][CHUNK_SIZE]{};
    BiomeTints tints{}; // blended grass / foliage colours, uploaded by ChunkManager
    int chunkX = 0, chunkZ = 0;
    int maxSolidY = 0;

    ChunkData() = default;
    ChunkData(ChunkData&& o) noexcept
        : skyLight(std::move(o.skyLight)), waterLevels(std::move(o.waterLevels)), chunkX(o.chunkX), chunkZ(o.chunkZ),
          maxSolidY(o.maxSolidY) {
        for (int i = 0; i < NUM_SECTIONS; i++) sections[i] = std::move(o.sections[i]);
        std::memcpy(heights, o.heights, sizeof(heights));
        std::memcpy(biomes, o.biomes, sizeof(biomes));
        tints = o.tints;
    }
    ChunkData& operator=(ChunkData&& o) noexcept {
        if (this != &o) {
            for (int i = 0; i < NUM_SECTIONS; i++) sections[i] = std::move(o.sections[i]);
            skyLight = std::move(o.skyLight);
            waterLevels = std::move(o.waterLevels);
            chunkX = o.chunkX;
            chunkZ = o.chunkZ;
            maxSolidY = o.maxSolidY;
            std::memcpy(heights, o.heights, sizeof(heights));
            std::memcpy(biomes, o.biomes, sizeof(biomes));
            tints = o.tints;
        }
        return *this;
    }
    ChunkData(const ChunkData&) = delete;
    ChunkData& operator=(const ChunkData&) = delete;
    ~ChunkData() = default;
};

// Generate chunk data on any thread (no GL calls)
ChunkData generateChunkData(int chunkX, int chunkZ, TerrainGenerator& terrain);
// Compute sky + block light on flat arrays (safe for worker threads)
void computeSkyLightData(Cube* blocks, uint8_t* skyLight, int maxSolidY);
// computeBlockLightData moved to light_propagation.h so the tests (which
// can't link the GL-dependent chunk.cpp) can call it via the test target.

// Per-frame budget for chunk mesh bytes sent to the GPU (Chunk::uploadMesh).
// WebGL (Chrome/ANGLE) moves a new buffer's data at the first draw that uses
// it, so a burst of large re-meshes (a jungle chunk is ~250 KB) stalls that
// frame's draws; spreading uploads over frames keeps frame times even.
// World::render refills it each frame and draws front to back, so the
// nearest chunks upload first; ChunkManager's flush of meshes for chunks
// out of view only gets what the previous frame's render left over. An
// upload is allowed while the budget is positive, so one larger than the
// whole budget still goes through. Desktop drivers absorb bursts: no limit.
#ifdef __EMSCRIPTEN__
constexpr long long MESH_UPLOAD_BUDGET_BYTES = 256LL * 1024;
#else
constexpr long long MESH_UPLOAD_BUDGET_BYTES = 1LL << 40;
#endif
struct MeshUploadBudget {
    long long bytes = MESH_UPLOAD_BUDGET_BYTES; // left this frame
    long long flushUsed = 0;                    // spent by the out-of-view flush since the last refill
    void refill() {
        bytes = MESH_UPLOAD_BUDGET_BYTES - flushUsed;
        flushUsed = 0;
    }
};
inline MeshUploadBudget g_uploadBudget;

class Chunk {
  public:
    Chunk() {
        skyLight =
            std::shared_ptr<uint8_t[]>(new uint8_t[static_cast<size_t>(CHUNK_SIZE) * CHUNK_HEIGHT * CHUNK_SIZE]());
        chunkX = -1;
        chunkY = -1;
    }

    Chunk(int chunkX, int chunkY, TerrainGenerator& terrainGenerator);
    Chunk(ChunkData&& data);

    // Move only
    // Init order matches member declaration order to satisfy -Wreorder.
    Chunk(Chunk&& other) noexcept
        : skyLight(std::move(other.skyLight)), waterLevels(std::move(other.waterLevels)),
          sparseLight(std::move(other.sparseLight)), maxSolidY(other.maxSolidY), chunkX(other.chunkX),
          chunkY(other.chunkY), modified(other.modified), meshBuildInFlight(other.meshBuildInFlight),
          sectionDirty(other.sectionDirty), chunkVAO(other.chunkVAO), chunkVBO(other.chunkVBO),
          chunkEBO(other.chunkEBO), opaqueIndexCount(other.opaqueIndexCount), crossIndexCount(other.crossIndexCount),
          waterVAO(other.waterVAO), waterVBO(other.waterVBO), waterEBO(other.waterEBO),
          waterIndexCount(other.waterIndexCount), pendingMesh(std::move(other.pendingMesh)) {
        for (int i = 0; i < NUM_SECTIONS; i++) {
            sections[i] = std::move(other.sections[i]);
            sectionMeshes[i] = std::move(other.sectionMeshes[i]);
        }
        std::memcpy(heights, other.heights, sizeof(heights));
        std::memcpy(sectionConn, other.sectionConn, sizeof(sectionConn));
        std::memcpy(sectionRanges, other.sectionRanges, sizeof(sectionRanges));
        visibleSections = other.visibleSections;
        copyGpuLayout(other);
        other.chunkVAO = other.chunkVBO = other.chunkEBO = 0;
        other.waterVAO = other.waterVBO = other.waterEBO = 0;
    }

    Chunk& operator=(Chunk&& other) noexcept {
        if (this != &other) {
            if (chunkVAO) glDeleteVertexArrays(1, &chunkVAO);
            if (chunkVBO) glDeleteBuffers(1, &chunkVBO);
            if (chunkEBO) glDeleteBuffers(1, &chunkEBO);
            if (waterVAO) glDeleteVertexArrays(1, &waterVAO);
            if (waterVBO) glDeleteBuffers(1, &waterVBO);
            if (waterEBO) glDeleteBuffers(1, &waterEBO);

            for (int i = 0; i < NUM_SECTIONS; i++) {
                sections[i] = std::move(other.sections[i]);
                sectionMeshes[i] = std::move(other.sectionMeshes[i]);
            }
            skyLight = std::move(other.skyLight);
            waterLevels = std::move(other.waterLevels);
            sparseLight = std::move(other.sparseLight);
            chunkX = other.chunkX;
            chunkY = other.chunkY;
            modified = other.modified;
            chunkVAO = other.chunkVAO;
            chunkVBO = other.chunkVBO;
            chunkEBO = other.chunkEBO;
            waterVAO = other.waterVAO;
            waterVBO = other.waterVBO;
            waterEBO = other.waterEBO;
            opaqueIndexCount = other.opaqueIndexCount;
            crossIndexCount = other.crossIndexCount;
            waterIndexCount = other.waterIndexCount;
            sectionDirty = other.sectionDirty;
            maxSolidY = other.maxSolidY;
            pendingMesh = std::move(other.pendingMesh);
            meshBuildInFlight = other.meshBuildInFlight;
            std::memcpy(heights, other.heights, sizeof(heights));
            std::memcpy(sectionConn, other.sectionConn, sizeof(sectionConn));
            std::memcpy(sectionRanges, other.sectionRanges, sizeof(sectionRanges));
            visibleSections = other.visibleSections;
            torchCellsDirty = true;
            copyGpuLayout(other);

            other.chunkVAO = other.chunkVBO = other.chunkEBO = 0;
            other.waterVAO = other.waterVBO = other.waterEBO = 0;
        }
        return *this;
    }

    Chunk(const Chunk&) = delete;
    Chunk& operator=(const Chunk&) = delete;

    // 8 neighbor chunks (4 cardinal + 4 diagonal) used for cross-chunk
    // mesh-building lookups. Diagonals are required so 4-chunk corner
    // water-height averaging produces matching values on all sides.
    struct NeighborChunks {
        Chunk* nxNeg = nullptr;
        Chunk* nxPos = nullptr;
        Chunk* nzNeg = nullptr;
        Chunk* nzPos = nullptr;
        Chunk* dNN = nullptr; // (-X,-Z)
        Chunk* dNP = nullptr; // (-X,+Z)
        Chunk* dPN = nullptr; // (+X,-Z)
        Chunk* dPP = nullptr; // (+X,+Z)
    };

    // Neighbor-border / mesh-data types live at namespace scope in
    // mesh_types.h so chunk_mesh.cpp can depend on them without pulling
    // in class Chunk. These aliases preserve the existing
    // `Chunk::NeighborBorders` call sites.
    using NeighborBorder = ::NeighborBorder;
    using DiagonalCorner = ::DiagonalCorner;
    using NeighborBorders = ::NeighborBorders;
    using MeshData = ::MeshData;

    static NeighborBorders snapshotBorders(const NeighborChunks& nc);

    // Per-section cached mesh — used for incremental rebuilds.
    struct SectionMesh {
        std::vector<uint8_t> verts;      // opaque (PackedVertex)
        std::vector<uint8_t> waterVerts; // water (WaterVertex)
        std::vector<unsigned int> opaqueIdx;
        std::vector<unsigned int> crossIdx; // cross-quad plants, drawn cull-off
        std::vector<unsigned int> waterIdx;
    };

    void buildMesh(const NeighborChunks& nc);
    void buildMeshData(const NeighborChunks& nc);
    void buildMeshDataAsync(const NeighborBorders& borders);
    void uploadMesh();
    std::vector<Cube*> render(const Shader& shaderProgram, const NeighborChunks& nc);
    void renderWater(const Shader& shaderProgram, Chunk* nx_neg, Chunk* nx_pos, Chunk* nz_neg, Chunk* nz_pos);
    void markDirty() { sectionDirty = 0xFF; }
    void markSectionDirty(int sy) {
        if (sy < 0 || sy >= NUM_SECTIONS) return;
        sectionDirty |= (1u << sy);
        // An edit may have opened a passage — treat the section as fully
        // connected until its mesh (and mask) are rebuilt, so cave
        // culling never blanks a freshly dug hole for a frame.
        sectionConn[sy] = secvis::CONN_ALL;
        // If a build is in flight or pending upload, also record this
        // bit so uploadMesh can restore it — otherwise the upload's
        // builtDirtyMask clear wipes changes made after the snapshot.
        if (meshBuildInFlight || builtDirtyMask != 0) dirtyDuringBuild |= (1u << sy);
    }
    bool isMeshDirty() const { return sectionDirty != 0; }
    void destroy();
    void destroyBlock(int x, int y, int z);
    void placeBlock(int x, int y, int z, block_type type);

    void setPendingMesh(MeshData&& m) {
        pendingMesh = std::move(m);
        pendingMesh.ready = true;
        meshBuildInFlight = false;
        // The async mesh replaces the sync mesh, so invalidate
        // section caches — the next sync rebuild must repopulate them.
        sectionCachesPopulated = false;
    }

    int getLocalHeight(int x, int y);
    int getGlobalHeight(int x, int y);
    Cube* getBlock(int i, int j, int k);

    // Section-based block access (preferred over getBlock)
    block_type getBlockType(int x, int y, int z) const {
        if (x < 0 || x >= CHUNK_SIZE || y < 0 || y >= CHUNK_HEIGHT || z < 0 || z >= CHUNK_SIZE) return AIR;
        int sy = y / 16;
        if (!sections[sy]) return AIR;
        return sections[sy]->getBlock(x, y % 16, z);
    }

    void setBlockType(int x, int y, int z, block_type t) {
        if (y < 0 || y >= CHUNK_HEIGHT) return;
        int sy = y / 16;
        if (!sections[sy]) {
            if (t == AIR) return;
            sections[sy] = std::make_unique<ChunkSection>();
        }
        sections[sy]->setBlock(x, y % 16, z, t);
        modified = true;
        torchCellsDirty = true;
        // Extend maxSolidY so the mesh builder's iteration range includes
        // this block. Without this, water/blocks placed above the terrain
        // height (e.g., falling water columns) would be outside the face
        // loop's Y range and never get meshed.
        if (t != AIR && y > maxSolidY) maxSolidY = y;
        markSectionDirty(sy);
        if (y % 16 == 0) markSectionDirty(sy - 1);
        if (y % 16 == 15) markSectionDirty(sy + 1);
    }

    // Decompress all sections into a flat Cube[] buffer (for BFS/mesh algorithms)
    // Layout: blocks[x * CHUNK_HEIGHT * CHUNK_SIZE + y * CHUNK_SIZE + z]
    std::shared_ptr<Cube[]> decompressBlocks() const {
        auto buf = std::shared_ptr<Cube[]>(new Cube[static_cast<size_t>(CHUNK_SIZE) * CHUNK_HEIGHT * CHUNK_SIZE]);
        for (int s = 0; s < NUM_SECTIONS; s++) {
            if (!sections[s]) continue; // default Cube() is AIR
            int baseY = s * 16;
            for (int x = 0; x < CHUNK_SIZE; x++)
                for (int ly = 0; ly < 16; ly++)
                    for (int z = 0; z < CHUNK_SIZE; z++) {
                        int y = baseY + ly;
                        size_t idx = static_cast<size_t>(x) * CHUNK_HEIGHT * CHUNK_SIZE + y * CHUNK_SIZE + z;
                        buf[idx].setType(sections[s]->getBlock(x, ly, z));
                    }
        }
        return buf;
    }

    ~Chunk();

    uint8_t getSkyLight(int x, int y, int z) const;
    uint8_t getBlockLight(int x, int y, int z) const;
    void propagateBorderLight(Chunk* nx_neg, Chunk* nx_pos, Chunk* nz_neg, Chunk* nz_pos);

    // Section-based block storage — null sections mean all-air
    std::unique_ptr<ChunkSection> sections[NUM_SECTIONS];
    std::shared_ptr<uint8_t[]> skyLight;    // packed: high nibble = sky, low nibble = block
    std::shared_ptr<uint8_t[]> waterLevels; // per-block water level (0=source, 1-7=flow)
    // Permanent sparse storage for light values (~8-12 KB per chunk vs
    // flat 32 KB). Authoritative: skyLight flat array is a transient
    // decompression used only during mesh builds and BFS operations,
    // dropped by compressSkyLight() after uploadMesh.
    SparseSkyLight sparseLight;
    int maxSolidY = 0;

    // Compress flat skyLight into sparseLight and free the 32 KB buffer.
    // Called after uploadMesh to reclaim memory; skyLight is decompressed
    // again on the next access via ensureSkyLightFlat().
    void compressSkyLight();
    // Allocate skyLight and populate from sparseLight. No-op if already flat.
    void ensureSkyLightFlat();
    // Estimated CPU-side memory in bytes (sections + skyLight + waterLevels
    // + cached meshes). Used for profiling/benchmark output.
    size_t memoryUsage() const;
    // Per-component breakdown (bytes). Useful for profiling bottlenecks.
    struct MemBreakdown {
        size_t sections = 0;
        size_t skyLight = 0;
        size_t waterLevels = 0;
        size_t meshCache = 0;
        size_t pendingMesh = 0;
    };
    MemBreakdown memoryBreakdown() const;

    uint8_t getWaterLevel(int x, int y, int z) const {
        if (!waterLevels || x < 0 || x >= CHUNK_SIZE || y < 0 || y >= CHUNK_HEIGHT || z < 0 || z >= CHUNK_SIZE)
            return 0;
        return waterLevels[static_cast<size_t>(x) * CHUNK_HEIGHT * CHUNK_SIZE + static_cast<size_t>(y) * CHUNK_SIZE +
                           z];
    }

    void setWaterLevel(int x, int y, int z, uint8_t level) {
        if (x < 0 || x >= CHUNK_SIZE || y < 0 || y >= CHUNK_HEIGHT || z < 0 || z >= CHUNK_SIZE) return;
        if (!waterLevels) {
            waterLevels =
                std::shared_ptr<uint8_t[]>(new uint8_t[static_cast<size_t>(CHUNK_SIZE) * CHUNK_HEIGHT * CHUNK_SIZE]());
        }
        waterLevels[static_cast<size_t>(x) * CHUNK_HEIGHT * CHUNK_SIZE + static_cast<size_t>(y) * CHUNK_SIZE + z] =
            level;
        modified = true;
    }
    // Local cells holding a TORCH (drawn as 3D sticks by TorchModel, not
    // meshed). Rescanned on the first call after a block write; only
    // sections whose palette lists TORCH are read.
    const std::vector<glm::ivec3>& torchCells();

    int chunkX = -1;
    int chunkY = -1;
    bool modified = false;
    bool meshBuildInFlight = false;
    // Frames since render() was last called. Used by ChunkManager to
    // flush pendingMesh to GPU for chunks that went invisible (otherwise
    // their ~hundreds-of-KB mesh data would sit in CPU memory forever).
    int framesSinceRender = 0;
    bool hasPendingMesh() const { return pendingMesh.ready; }
    // Per-section dirty bitmask: bit i is set when section i needs a
    // mesh rebuild. Starts 0xFF (all dirty) so the initial full build
    // happens. Cleared to 0 after uploadMesh. Block edits set only the
    // affected bit(s) via markSectionDirty.
    uint8_t sectionDirty = 0xFF;
    bool sectionCachesPopulated = false; // set after first sync full rebuild
    // Which dirty bits the in-flight / pending mesh was built from.
    // uploadMesh clears only these bits so new dirty bits set during
    // the async build (or between buildMeshData and uploadMesh) survive.
    uint8_t builtDirtyMask = 0;
    uint8_t dirtyDuringBuild = 0;
    // Cached per-section mesh data. Clean sections are reused across
    // incremental rebuilds; only dirty sections get re-meshed.
    SectionMesh sectionMeshes[NUM_SECTIONS];

    // --- Cave culling ---
    // Per-section air connectivity from the last uploaded mesh (CONN_ALL
    // until known, so unmeshed sections are never wrongly culled) and the
    // per-section index subranges of the currently uploaded buffers.
    // visibleSections is rewritten each frame by World::render's BFS.
    uint16_t sectionConn[NUM_SECTIONS] = {secvis::CONN_ALL, secvis::CONN_ALL, secvis::CONN_ALL, secvis::CONN_ALL,
                                          secvis::CONN_ALL, secvis::CONN_ALL, secvis::CONN_ALL, secvis::CONN_ALL};
    SectionDrawRanges sectionRanges[NUM_SECTIONS];
    uint8_t visibleSections = 0xFF;

  private:
    void computeSkyLight();
    int heights[CHUNK_SIZE][CHUNK_SIZE]{};
    Biome biomes[CHUNK_SIZE][CHUNK_SIZE]{};

    // Chunk-level GPU mesh — opaque geometry
    GLuint chunkVAO = 0;
    GLuint chunkVBO = 0;
    GLuint chunkEBO = 0;
    int opaqueIndexCount = 0;
    // Plant indices live in the same EBO, appended after cube-face indices.
    // Drawn in a second glDrawElements call with GL_CULL_FACE disabled so
    // each cross quad shows from both sides with only 6 indices.
    int crossIndexCount = 0;
    // Water geometry — separate VBO with float32 positions for sub-block precision
    GLuint waterVAO = 0;
    GLuint waterVBO = 0;
    GLuint waterEBO = 0;
    int waterIndexCount = 0;
    // Element type of each EBO (uint16 when the mesh's vertex count allows,
    // packIndices16) and the allocated size of each buffer, so a re-mesh that
    // fits is written with glBufferSubData instead of reallocating.
    GLenum solidIdxType = GL_UNSIGNED_INT;
    GLenum waterIdxType = GL_UNSIGNED_INT;
    GLsizeiptr chunkVBOCap = 0, chunkEBOCap = 0, waterVBOCap = 0, waterEBOCap = 0;
    void copyGpuLayout(const Chunk& o) {
        solidIdxType = o.solidIdxType;
        waterIdxType = o.waterIdxType;
        chunkVBOCap = o.chunkVBOCap;
        chunkEBOCap = o.chunkEBOCap;
        waterVBOCap = o.waterVBOCap;
        waterEBOCap = o.waterEBOCap;
    }
    MeshData pendingMesh;
    std::vector<glm::ivec3> torchCellCache;
    bool torchCellsDirty = true;
};

// buildMeshFromData is declared in chunk_mesh.h (included above).

// Live-neighbor variant of the packed-light sampler (see light_sampler.h for
// the snapshot-based variant). Used by the sync mesh rebuild path in
// Chunk::buildMeshData, where we have Chunk* pointers to each cardinal
// neighbor directly rather than a captured NeighborBorders.
inline uint8_t sampleLightNeighbors(const uint8_t* light, Chunk* xNeg, Chunk* xPos, Chunk* zNeg, Chunk* zPos,
                                    int x, int y, int z) {
    if (y < 0 || y >= CHUNK_HEIGHT) return packLight(15, 0);
    if (x >= 0 && x < CHUNK_SIZE && z >= 0 && z < CHUNK_SIZE) {
        return light[lightIdx(x, y, z)];
    }
    auto fromNeighbor = [y](Chunk* n, int lx, int lz) -> uint8_t {
        if (!n) return packLight(15, 0);
        if (n->skyLight) return n->skyLight.get()[lightIdx(lx, y, lz)];
        return n->sparseLight.get(lx, y, lz);
    };
    if (x < 0) return fromNeighbor(xNeg, CHUNK_SIZE - 1, z);
    if (x >= CHUNK_SIZE) return fromNeighbor(xPos, 0, z);
    if (z < 0) return fromNeighbor(zNeg, x, CHUNK_SIZE - 1);
    if (z >= CHUNK_SIZE) return fromNeighbor(zPos, x, 0);
    return packLight(15, 0);
}
