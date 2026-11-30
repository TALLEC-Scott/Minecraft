#include "fire_rules.h"
#include "fire_spread.h"
#include "world.h"
#include "entity_manager.h"
#include "frustum.h"
#include "block_effects.h"
#include "double_plant.h"
#include "light_data.h"
#include "light_propagation.h"
#include "mob_manager.h"
#include "particle_system.h"
#include "profiler.h"
#include "tnt_entity.h"
#include "snow_layer.h"
#include "vine.h"
#include "torch.h"
#include "torch_model.h"
#include "tracy_shim.h"
#include <array>
#include <algorithm>
#include <cmath>
#include <random>

World::World(unsigned int seed) : seed(seed) {
    this->terrainGenerator = new TerrainGenerator(seed, 0.1, 0, CHUNK_HEIGHT);
    this->chunkManager = new ChunkManager(RENDER_DISTANCE, CHUNK_SIZE, *terrainGenerator);
    this->waterSimulator = new WaterSimulator(this);
    this->entityManager = new EntityManager();
    this->particles = new ParticleSystem();
    this->blockEffects = new BlockEffects();
    this->fireSpread = new FireSpread(seed ^ 0xF1AEu);
    this->mobManager = new MobManager(this, seed);
}

static void markBorderNeighborsDirty(ChunkManager* cm, int chunkX, int chunkZ, int lx, int y, int lz) {
    // When an edge block changes, direct X/Z neighbor's corner averaging
    // reads into this block. Diagonal-corner blocks change affects the
    // diagonal chunk too (4-chunk intersection at corner vertices).
    int sy = y / 16;
    auto mark = [&](int dx, int dz) {
        Chunk* n = cm->getChunk(chunkX + dx, chunkZ + dz);
        if (!n) return;
        n->markSectionDirty(sy);
    };
    bool onXNeg = (lx == 0), onXPos = (lx == CHUNK_SIZE - 1);
    bool onZNeg = (lz == 0), onZPos = (lz == CHUNK_SIZE - 1);
    if (onXNeg) mark(-1, 0);
    if (onXPos) mark(1, 0);
    if (onZNeg) mark(0, -1);
    if (onZPos) mark(0, 1);
    // Diagonal neighbors at 4-chunk corner intersections
    if (onXNeg && onZNeg) mark(-1, -1);
    if (onXNeg && onZPos) mark(-1, 1);
    if (onXPos && onZNeg) mark(1, -1);
    if (onXPos && onZPos) mark(1, 1);
}

void World::setBlock(int x, int y, int z, block_type type, uint8_t waterLevel) const {
    if (y < 0 || y >= CHUNK_HEIGHT) return;

    int cx = worldToChunk(x);
    int cz = worldToChunk(z);
    int lx = worldToLocal(x, cx);
    int lz = worldToLocal(z, cz);

    Chunk* chunk = chunkManager->getChunk(cx, cz);
    if (!chunk) return;

    // setBlockType marks only the affected section (+ boundary neighbors)
    // dirty via markSectionDirty. Don't call markDirty() here — that would
    // set ALL sections dirty and defeat the incremental rebuild.
    block_type oldType = chunk->getBlockType(lx, y, lz);
    if (hasFlag(type, BF_OPAQUE) && !hasFlag(oldType, BF_OPAQUE)) {
        // Liquid hardening into stone / cobblestone / obsidian: placeBlock
        // also shades the sky light below, as a placed block would.
        chunk->placeBlock(lx, y, lz, type);
    } else {
        chunk->setBlockType(lx, y, lz, type);
        chunk->setWaterLevel(lx, y, lz, waterLevel);
    }
    markBorderNeighborsDirty(chunkManager, cx, cz, lx, y, lz);
    // Lava that flows in, drains away or hardens adds / takes its light.
    if (oldType == type) return;
    if (lightBatching)
        pendingLight.push_back({x, y, z, oldType, type});
    else
        relightBlockChange(chunkManager, x, y, z, oldType, type);
}

void World::endLightBatch() const {
    lightBatching = false;
    if (pendingLight.empty()) return;
    relightBlockChanges(chunkManager, pendingLight);
    pendingLight.clear();
}

void World::destroyBlock(glm::vec3 position, std::vector<glm::ivec3>* popped) const {
    int bx = (int)std::floor(position.x);
    int by = (int)std::floor(position.y);
    int bz = (int)std::floor(position.z);
    if (by < 0 || by >= CHUNK_HEIGHT) return;

    int chunkX = worldToChunk(bx);
    int chunkZ = worldToChunk(bz);
    int lx = worldToLocal(bx, chunkX);
    int lz = worldToLocal(bz, chunkZ);

    auto chunk = this->chunkManager->getChunk(chunkX, chunkZ);
    if (!chunk) return;

    block_type oldType = chunk->getBlockType(lx, by, lz);
    chunk->destroyBlock(lx, by, lz);
    if (oldType == TORCH) chunk->setWaterLevel(lx, by, lz, 0); // the state byte goes with it
    markBorderNeighborsDirty(chunkManager, chunkX, chunkZ, lx, by, lz);

    // World-space light updates — cross chunk boundaries
    floodSkyLightWorld(chunkManager, bx, by, bz);
    if (getBlockLightEmission(oldType) > 0) {
        removeBlockLightWorld(chunkManager, bx, by, bz);
    } else {
        // Non-emissive block removed: the now-exposed cell may need block
        // light from an adjacent emitter (e.g. glowstone next door). Seed
        // a BFS from the max of the 6 neighbor block-light values minus 1.
        WorldResolver resolve(chunkManager);
        uint8_t maxNeighbor = 0;
        for (auto& d : DIRS_6) {
            auto [nc, ni] = resolve(bx + d[0], by + d[1], bz + d[2]);
            if (!nc) continue;
            nc->ensureSkyLightFlat();
            uint8_t nl = unpackBlock(nc->skyLight.get()[ni]);
            if (nl > maxNeighbor) maxNeighbor = nl;
        }
        if (maxNeighbor > 0) {
            floodBlockLight(chunkManager, bx, by, bz, maxNeighbor - 1);
        }
    }

    // Trigger water simulation for neighbors (water may flow into the gap)
    waterSimulator->activateNeighbors(bx, by, bz);

    popTorchesSupportedBy({bx, by, bz}, popped);

    // A snow layer lies on the block below it, so it goes with that block.
    if (by + 1 < CHUNK_HEIGHT) {
        Cube* above = getBlock(bx, by + 1, bz);
        if (above && above->getType() == SNOW_LAYER) destroyBlock(glm::vec3(bx, by + 1, bz));
    }

    // A two-block plant goes as a whole: break its other half too (that
    // call finds this cell already air, so it stops there).
    int dy = 0;
    block_type other = AIR;
    if (double_plant::partner(oldType, dy, other)) {
        Cube* half = getBlock(bx, by + dy, bz);
        if (half && half->getType() == other) destroyBlock(glm::vec3(bx, by + dy, bz));
    }
}

void World::popTorchesSupportedBy(glm::ivec3 b, std::vector<glm::ivec3>* popped) const {
    for (int s = 0; s <= 4; ++s) {
        // The torch that block b would support in state s sits opposite
        // that state's support offset.
        int tx = b.x - torch::SUPPORT[s][0], ty = b.y - torch::SUPPORT[s][1], tz = b.z - torch::SUPPORT[s][2];
        if (ty < 0 || ty >= CHUNK_HEIGHT) continue;
        int tcx = worldToChunk(tx), tcz = worldToChunk(tz);
        Chunk* tc = chunkManager->getChunk(tcx, tcz);
        if (!tc) continue;
        int tlx = worldToLocal(tx, tcx), tlz = worldToLocal(tz, tcz);
        if (tc->getBlockType(tlx, ty, tlz) != TORCH || tc->getWaterLevel(tlx, ty, tlz) != s) continue;
        destroyBlock(glm::vec3(tx, ty, tz));
        if (popped) popped->emplace_back(tx, ty, tz);
    }
}

uint8_t World::torchStateAt(glm::ivec3 p) const {
    // Standing if the block below holds it, else the first wall that does
    // (how a network peer, which only gets the block type, places it).
    for (uint8_t s = 0; s <= 4; ++s) {
        Cube* b = getBlock(p.x + torch::SUPPORT[s][0], p.y + torch::SUPPORT[s][1], p.z + torch::SUPPORT[s][2]);
        if (b && torch::canSupport(b->getType())) return s;
    }
    return torch::INVALID;
}

uint8_t World::vineStateAt(glm::ivec3 p) const {
    // Every side with a block to lie on, else hang on in the plane of the
    // vine above (how a network peer, which only gets the block type, places it).
    uint8_t sides = 0;
    for (int s = 0; s < 4; ++s) {
        Cube* b = getBlock(p.x + vine::SIDE[s][0], p.y, p.z + vine::SIDE[s][2]);
        if (b && vine::canSupport(b->getType())) sides |= static_cast<uint8_t>(1u << s);
    }
    if (sides != 0) return sides;
    const int cx = worldToChunk(p.x), cz = worldToChunk(p.z);
    const Chunk* c = chunkManager->getChunk(cx, cz);
    if (c && p.y + 1 < CHUNK_HEIGHT && c->getBlockType(worldToLocal(p.x, cx), p.y + 1, worldToLocal(p.z, cz)) == VINE)
        return c->getWaterLevel(worldToLocal(p.x, cx), p.y + 1, worldToLocal(p.z, cz));
    return vine::INVALID;
}

bool World::placeBlock(glm::ivec3 position, block_type type, uint8_t state, uint8_t* placedState) const {
    int bx = position.x;
    int by = position.y;
    int bz = position.z;
    if (by < 0 || by >= CHUNK_HEIGHT) return false;

    int chunkX = worldToChunk(bx);
    int chunkZ = worldToChunk(bz);
    int lx = worldToLocal(bx, chunkX);
    int lz = worldToLocal(bz, chunkZ);

    auto chunk = this->chunkManager->getChunk(chunkX, chunkZ);
    if (!chunk) return false;
    // Placing goes into air or, since aiming passes through liquids, into
    // water or lava: whatever was there takes its light with it.
    block_type oldType = chunk->getBlockType(lx, by, lz);
    if (type == TORCH && !torch::validState(state)) {
        // No facing given: keep an existing torch's, else find a support.
        state = oldType == TORCH ? chunk->getWaterLevel(lx, by, lz) : torchStateAt(position);
    }
    if (type == TORCH && !torch::validState(state)) return false; // nothing to hang on
    if (type == VINE && !vine::validState(state))
        state = oldType == VINE ? chunk->getWaterLevel(lx, by, lz) : vineStateAt(position);
    if (type == VINE && !vine::validState(state)) return false;
    if (type != TORCH && type != VINE) state = 0;
    if (placedState) *placedState = state;
    chunk->placeBlock(lx, by, lz, type);
    if (type == TORCH || type == VINE) chunk->setWaterLevel(lx, by, lz, state);
    markBorderNeighborsDirty(chunkManager, chunkX, chunkZ, lx, by, lz);

    // Block light in world space, crossing chunk boundaries
    relightBlockChange(chunkManager, bx, by, bz, oldType, type);

    // Wake the water simulator so placed water sources spread, and so that
    // any adjacent water reacts to a newly-placed solid block (it may now
    // be blocked off from flowing). destroyBlock has the symmetric call.
    if (hasFlag(type, BF_LIQUID)) {
        waterSimulator->activate(bx, by, bz);
    }
    waterSimulator->activateNeighbors(bx, by, bz);

    // A two-block plant's lower half brings its upper half, if there's room
    // (the player only places one where there is).
    if (double_plant::isLower(type)) {
        Cube* above = getBlock(bx, by + 1, bz);
        if (above && above->getType() == AIR) placeBlock({bx, by + 1, bz}, double_plant::upperOf(type));
    }
    return true;
}

World::~World() {
    delete this->mobManager;
    delete this->blockEffects;
    delete this->fireSpread;
    delete this->particles;
    delete this->entityManager;
    delete this->waterSimulator;
    delete this->terrainGenerator;
    delete this->chunkManager;
}

Chunk* World::getChunk(int x, int y) {
    return this->chunkManager->getChunk(x, y);
}

Cube* World::getBlock(int x, int y, int z) const {
    if (y < 0 || y >= CHUNK_HEIGHT) return nullptr;

    int chunkX = worldToChunk(x);
    int chunkZ = worldToChunk(z);

    auto res = this->chunkManager->getChunk(chunkX, chunkZ);
    if (res == nullptr) return nullptr;

    // Delegate to Chunk::getBlock (uses thread-local scratch)
    return res->getBlock(x - chunkX * CHUNK_SIZE, y, z - chunkZ * CHUNK_SIZE);
}

bool World::sectionVisible(glm::ivec3 block) const {
    if (!caveCullValid || block.y < 0 || block.y >= CHUNK_HEIGHT) return true;
    const Chunk* c = chunkManager->getChunk(worldToChunk(block.x), worldToChunk(block.z));
    return c && (c->visibleSections & (1u << (block.y >> 4))) != 0;
}

int World::render(const Shader& shaderProgram, glm::mat4 viewProjection, glm::vec3 cameraPos, TorchModel* torchModel,
                  double time) const {
    ZoneScopedN("World::render");
    g_frame.meshBuildBudget = 4; // reset per frame
    auto planes = extractFrustumPlanes(viewProjection);

    // Collect visible chunks and sort front-to-back for early-Z rejection
    struct VisibleChunk {
        glm::ivec2 pos;
        Chunk* chunk;
        float distSq;
    };
    std::vector<VisibleChunk> visible;
    visible.reserve(chunkManager->chunks.size());

    // Fog fully hides chunks beyond this distance — skip rendering them
    float fogEnd = (float)(chunkManager->getRenderDistance() * CHUNK_SIZE);
    float maxRenderDistSq = fogEnd * fogEnd;

    for (auto& [pos, chunk] : chunkManager->chunks) {
        glm::vec3 minP(pos.x * CHUNK_SIZE, 0, pos.y * CHUNK_SIZE);
        glm::vec3 maxP(minP.x + CHUNK_SIZE, CHUNK_HEIGHT, minP.z + CHUNK_SIZE);
        if (!aabbInFrustum(planes, minP, maxP)) continue;
        glm::vec3 center(minP.x + CHUNK_SIZE * 0.5f, CHUNK_HEIGHT * 0.5f, minP.z + CHUNK_SIZE * 0.5f);
        float dx = center.x - cameraPos.x, dz = center.z - cameraPos.z;
        float distSq = dx * dx + dz * dz;
        if (distSq > maxRenderDistSq) continue; // fully fogged, skip
        visible.push_back({pos, const_cast<Chunk*>(&chunk), distSq});
    }

    std::sort(visible.begin(), visible.end(),
              [](const VisibleChunk& a, const VisibleChunk& b) { return a.distSq < b.distSq; });

    // Cave culling: BFS from the camera's section through the per-section
    // air-connectivity graph; only reached sections emit draws. Runs over
    // loaded chunks (not just frustum survivors) because sight lines can
    // re-enter the frustum through chunks behind the camera.
    caveCullValid = false;
    if (g_caveCulling) {
        int camCx = worldToChunk((int)std::floor(cameraPos.x + 0.5f));
        int camCz = worldToChunk((int)std::floor(cameraPos.z + 0.5f));
        int camSy = std::clamp((int)std::floor(cameraPos.y) >> 4, 0, secvis::NUM_SECTIONS - 1);
        if (chunkManager->getChunk(camCx, camCz) == nullptr) {
            // Camera chunk not loaded (teleport/startup): degrade to no culling.
            for (auto& vc : visible) vc.chunk->visibleSections = 0xFF;
        } else {
            // Every loaded chunk's mask is cleared (not just the frustum
            // survivors') so sectionVisible() is exact for mobs too.
            caveCullValid = true;
            // Flat chunk-pointer grid: one hash pass over the chunk map up
            // front, then the BFS's per-section lookups are array reads
            // (it would otherwise do two map lookups per visited section).
            const int radius = chunkManager->getRenderDistance() + 1;
            const int side = 2 * radius + 1;
            static std::vector<Chunk*> grid;
            grid.assign(static_cast<size_t>(side) * side, nullptr);
            for (auto& [pos, chunk] : chunkManager->chunks) {
                const_cast<Chunk&>(chunk).visibleSections = 0;
                int dx = pos.x - camCx, dz = pos.y - camCz;
                if (dx < -radius || dx > radius || dz < -radius || dz > radius) continue;
                grid[static_cast<size_t>(dx + radius) * side + (dz + radius)] = const_cast<Chunk*>(&chunk);
            }
            auto cellAt = [&](int cx, int cz) -> Chunk* {
                int dx = cx - camCx, dz = cz - camCz;
                if (dx < -radius || dx > radius || dz < -radius || dz > radius) return nullptr;
                return grid[static_cast<size_t>(dx + radius) * side + (dz + radius)];
            };
            secvis::caveCullBFS(
                camCx, camCz, camSy, radius,
                [&](int cx, int cz, int sy, bool& loaded) -> uint16_t {
                    Chunk* c = cellAt(cx, cz);
                    if (!c) {
                        loaded = false;
                        return 0;
                    }
                    g_frame.caveBfsVisited++;
                    return c->sectionConn[sy];
                },
                [&](int cx, int cz, int sy) {
                    Chunk* c = cellAt(cx, cz);
                    if (c) c->visibleSections |= (uint8_t)(1u << sy);
                });
        }
    } else {
        for (auto& vc : visible) vc.chunk->visibleSections = 0xFF;
    }
    for (auto& vc : visible) {
        uint8_t vs = vc.chunk->visibleSections;
        for (int s = 0; s < secvis::NUM_SECTIONS; s++) {
            if (vs & (1u << s))
                g_frame.sectionsRendered++;
            else
                g_frame.sectionsCulled++;
        }
    }
    // Pass 1: opaque geometry (front-to-back)
    shaderProgram.setInt("materialType", 0);
    int rendered = 0;
    for (auto& vc : visible) {
        Chunk::NeighborChunks nc;
        nc.nxNeg = chunkManager->getChunk(vc.pos.x - 1, vc.pos.y);
        nc.nxPos = chunkManager->getChunk(vc.pos.x + 1, vc.pos.y);
        nc.nzNeg = chunkManager->getChunk(vc.pos.x, vc.pos.y - 1);
        nc.nzPos = chunkManager->getChunk(vc.pos.x, vc.pos.y + 1);
        nc.dNN = chunkManager->getChunk(vc.pos.x - 1, vc.pos.y - 1);
        nc.dNP = chunkManager->getChunk(vc.pos.x - 1, vc.pos.y + 1);
        nc.dPN = chunkManager->getChunk(vc.pos.x + 1, vc.pos.y - 1);
        nc.dPP = chunkManager->getChunk(vc.pos.x + 1, vc.pos.y + 1);
        vc.chunk->render(shaderProgram, nc);
        rendered++;
        g_frame.chunksRendered++;
    }

    // Torches: 3D sticks, not in the chunk mesh. Drawn before the water so
    // water in front of one blends over it.
    if (torchModel) {
        const torch::TipColors tip = torch::tipColor(time); // all torches pulse in sync
        for (auto& vc : visible) {
            Chunk& c = *vc.chunk;
            for (const glm::ivec3& t : c.torchCells()) {
                if (!(c.visibleSections & (1u << (t.y >> 4)))) continue;
                glm::ivec3 cell(vc.pos.x * CHUNK_SIZE + t.x, t.y, vc.pos.y * CHUNK_SIZE + t.z);
                if (!aabbInFrustum(planes, glm::vec3(cell) - 0.5f, glm::vec3(cell) + 0.5f)) continue;
                auto light = static_cast<float>(c.getSkyLight(t.x, t.y, t.z) * 16 + c.getBlockLight(t.x, t.y, t.z));
                torchModel->drawWorld(shaderProgram, torch::placedModel(cell, c.getWaterLevel(t.x, t.y, t.z)), light,
                                      tip);
            }
        }
        shaderProgram.setMat4("model", glm::mat4(1.0f));
    }

    // Pass 2: transparent geometry (water) back-to-front.
    // Double-sided so water edges are visible from both directions.
    shaderProgram.setInt("materialType", 1);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    for (int i = (int)visible.size() - 1; i >= 0; i--) {
        auto& vc = visible[i];
        Chunk* nx_neg = chunkManager->getChunk(vc.pos.x - 1, vc.pos.y);
        Chunk* nx_pos = chunkManager->getChunk(vc.pos.x + 1, vc.pos.y);
        Chunk* nz_neg = chunkManager->getChunk(vc.pos.x, vc.pos.y - 1);
        Chunk* nz_pos = chunkManager->getChunk(vc.pos.x, vc.pos.y + 1);
        vc.chunk->renderWater(shaderProgram, nx_neg, nx_pos, nz_neg, nz_pos);
    }
    glDisable(GL_BLEND);

    return rendered;
}

namespace {

// The world as fire sees it (fire_spread.h).
class WorldFireAccess final : public FireWorld {
  public:
    WorldFireAccess(const World& w, double now) : world(w), now(now) {}
    block_type blockAt(int x, int y, int z) const override {
        if (y < 0 || y >= CHUNK_HEIGHT) return AIR;
        const Cube* c = world.getBlock(x, y, z);
        return c ? c->getType() : STONE; // unloaded: treat as inert rock
    }
    uint8_t stateAt(int x, int y, int z) const override {
        const int cx = worldToChunk(x), cz = worldToChunk(z);
        Chunk* c = world.chunkManager->getChunk(cx, cz);
        return c ? c->getWaterLevel(worldToLocal(x, cx), y, worldToLocal(z, cz)) : 0;
    }
    void setBlock(int x, int y, int z, block_type t, uint8_t state) override {
        const block_type old = blockAt(x, y, z);
        // A block burning away: destroyBlock lets sky and block light back
        // in, wakes liquids and pops what it held (torches, snow).
        if (old != AIR && old != FIRE && old != t) world.destroyBlock(glm::vec3(x, y, z));
        if (t == FIRE || old == FIRE) world.setBlock(x, y, z, t, state);
    }
    void primeTnt(int x, int y, int z) override { world.igniteTnt({x, y, z}, now); }
    bool humid(int x, int z) const override {
        const Biome b = world.terrainGenerator->getBiome(x, z);
        return b == BIOME_JUNGLE || b == BIOME_SWAMPLAND;
    }

  private:
    const World& world;
    double now;
};

// Minecraft's random ticks, for lava lighting fires: 3 random cells per
// 16³ section per game tick, in chunks within RANDOM_TICK_RADIUS of the
// camera. A fire they find that isn't scheduled (loaded from a save) is
// picked up again.
constexpr int RANDOM_TICK_RADIUS = 8; // chunks, Minecraft's default simulation distance
constexpr int RANDOM_TICKS_PER_SECTION = 3;

void randomTicks(const World& world, WorldFireAccess& access, glm::vec3 camera, uint64_t tick, std::mt19937& rng) {
    const int ccx = worldToChunk(static_cast<int>(std::floor(camera.x + 0.5f)));
    const int ccz = worldToChunk(static_cast<int>(std::floor(camera.z + 0.5f)));
    std::uniform_int_distribution<int> cell(0, 4095);
    for (int cx = ccx - RANDOM_TICK_RADIUS; cx <= ccx + RANDOM_TICK_RADIUS; ++cx)
        for (int cz = ccz - RANDOM_TICK_RADIUS; cz <= ccz + RANDOM_TICK_RADIUS; ++cz) {
            Chunk* chunk = world.chunkManager->getChunk(cx, cz);
            if (!chunk) continue;
            for (int sy = 0; sy < CHUNK_HEIGHT / 16; ++sy)
                for (int i = 0; i < RANDOM_TICKS_PER_SECTION; ++i) {
                    const int r = cell(rng), lx = r & 15, ly = sy * 16 + ((r >> 4) & 15), lz = r >> 8;
                    const block_type t = chunk->getBlockType(lx, ly, lz);
                    if (t != LAVA && t != FIRE) continue;
                    const glm::ivec3 p(cx * CHUNK_SIZE + lx, ly, cz * CHUNK_SIZE + lz);
                    if (t == LAVA)
                        world.fireSpread->lavaRandomTick(access, p, tick);
                    else
                        world.fireSpread->track(p, tick);
                }
        }
}

} // namespace

bool World::igniteFire(glm::ivec3 p) const {
    WorldFireAccess access(*this, lastUpdateTime);
    if (access.blockAt(p.x, p.y, p.z) != AIR) return false;
    auto blockAt = [&](int x, int y, int z) { return access.blockAt(x, y, z); };
    if (!fire::canStand(p.x, p.y, p.z, blockAt)) return false;
    fireSpread->ignite(access, p, 0, fireTicks);
    return true;
}

void World::update(glm::vec3 cameraPosition, float dt, double now) const {
    ZoneScopedN("World::update");
    lastCameraPos = cameraPosition;
    this->chunkManager->update(cameraPosition);
    {
        ZoneScopedN("Water::tick");
        this->waterSimulator->tick();
    }
    {
        ZoneScopedN("Water::updateAmbient");
        this->waterSimulator->updateAmbient(cameraPosition);
    }
    {
        // Fire at Minecraft's 20 TPS; at most a few catch-up ticks a frame.
        ZoneScopedN("Fire::tick");
        lastUpdateTime = now;
        fireAccumulator += dt;
        static std::mt19937 tickRng(0x5EEDu);
        WorldFireAccess access(*this, now);
        for (int steps = 0; fireAccumulator >= 0.05f && steps < 4; ++steps) {
            fireAccumulator -= 0.05f;
            ++fireTicks;
            fireSpread->tick(access, fireTicks);
            randomTicks(*this, access, cameraPosition, fireTicks, tickRng);
        }
        if (fireAccumulator > 0.2f) fireAccumulator = 0.0f; // after a hitch, don't race to catch up
    }
    {
        ZoneScopedN("Block::effects");
        this->blockEffects->update(*this, cameraPosition, dt);
    }
    {
        ZoneScopedN("Entities::tick");
        this->entityManager->tick(const_cast<World*>(this), dt, now);
    }
    {
        ZoneScopedN("Mobs::tick");
        this->mobManager->update(dt, now);
    }
    {
        ZoneScopedN("Particles::update");
        this->particles->update(dt);
    }
    // Decay camera shake toward zero so a single explode() call produces a
    // finite rattle rather than a permanent one.
    if (cameraShake > 0.0f) {
        cameraShake -= dt * 1.8f;
        if (cameraShake < 0.0f) cameraShake = 0.0f;
    }
}

void World::igniteTnt(glm::ivec3 pos, double now) const {
    Cube* b = getBlock(pos.x, pos.y, pos.z);
    if (!b || b->getType() != TNT) return;
    setBlock(pos.x, pos.y, pos.z, AIR);
    floodSkyLightWorld(chunkManager, pos.x, pos.y, pos.z);
    waterSimulator->activateNeighbors(pos.x, pos.y, pos.z);
    popTorchesSupportedBy(pos);
    // Spawn entity at block center so it sits flush with the world grid.
    entityManager->spawnTnt(glm::vec3(pos.x, pos.y, pos.z), TntEntity::DEFAULT_FUSE, now);
}

void World::explode(glm::vec3 center, float power, double now) const {
    static std::mt19937 rng(0xD06F00Du);
    std::uniform_int_distribution<int> chainFuse(TntEntity::CHAIN_FUSE_MIN, TntEntity::CHAIN_FUSE_MAX);

    int ir = static_cast<int>(std::ceil(power));
    int cx = static_cast<int>(std::floor(center.x + 0.5f));
    int cy = static_cast<int>(std::floor(center.y + 0.5f));
    int cz = static_cast<int>(std::floor(center.z + 0.5f));

    for (int dx = -ir; dx <= ir; ++dx) {
        for (int dy = -ir; dy <= ir; ++dy) {
            for (int dz = -ir; dz <= ir; ++dz) {
                int bx = cx + dx;
                int by = cy + dy;
                int bz = cz + dz;
                if (by < 0 || by >= CHUNK_HEIGHT) continue;
                float d = std::sqrt(static_cast<float>(dx * dx + dy * dy + dz * dz));
                if (d > power) continue;
                Cube* b = getBlock(bx, by, bz);
                if (!b) continue;
                block_type t = b->getType();
                if (t == AIR) continue;
                if (t == BEDROCK) continue; // indestructible
                if (hasFlag(t, BF_LIQUID)) continue; // don't consume water or lava
                if (t == TNT) {
                    // Chain reaction — replace with a short-fused primed entity.
                    // Mirror igniteTnt()'s full transition: light flood +
                    // water wake, otherwise the now-empty cell keeps its
                    // stale skyLight=0 byte and adjacent water doesn't learn
                    // it can flow into the gap until its next scheduled tick.
                    setBlock(bx, by, bz, AIR);
                    floodSkyLightWorld(chunkManager, bx, by, bz);
                    waterSimulator->activateNeighbors(bx, by, bz);
                    popTorchesSupportedBy({bx, by, bz});
                    entityManager->spawnTnt(glm::vec3(bx, by, bz), chainFuse(rng), now);
                    continue;
                }
                destroyBlock(glm::vec3(bx, by, bz));
            }
        }
    }

    // Entity damage + knockback (mobs and, via its hook, the player).
    mobManager->applyExplosion(center, power);

    // Smoke plume + audio
    particles->spawnSmokePlume(center);
    entityManager->playExplosion(center);

    // Camera shake: closer = stronger. Max out at magnitude 0.6 when
    // standing on top of the charge.
    glm::vec3 toPlayer = lastCameraPos - center;
    float dist = glm::length(toPlayer);
    float shake = 0.6f / (1.0f + dist * 0.15f);
    if (shake > cameraShake) cameraShake = shake;
}

bool World::raycast(glm::vec3 origin, glm::vec3 direction, float maxDist, glm::ivec3& hitPos,
                    glm::ivec3& prevPos) const {
    // DDA voxel traversal (blocks are centered on integers: block n spans n-0.5 to n+0.5)
    direction = glm::normalize(direction);
    glm::vec3 shifted = origin + glm::vec3(0.5f);
    glm::ivec3 pos = glm::ivec3(std::floor(shifted.x), std::floor(shifted.y), std::floor(shifted.z));
    glm::ivec3 prev = pos;
    glm::ivec3 step;
    glm::vec3 tMax, tDelta;

    for (int i = 0; i < 3; i++) {
        if (direction[i] > 0) {
            step[i] = 1;
            tMax[i] = ((pos[i] + 1) - shifted[i]) / direction[i];
        } else if (direction[i] < 0) {
            step[i] = -1;
            tMax[i] = (pos[i] - shifted[i]) / direction[i];
        } else {
            step[i] = 0;
            tMax[i] = 1e30f;
        }
        tDelta[i] = (direction[i] != 0) ? std::abs(1.0f / direction[i]) : 1e30f;
    }

    float dist = 0;
    while (dist < maxDist) {
        // Check current block
        if (pos.y >= 0 && pos.y < CHUNK_HEIGHT) {
            int chunkX = worldToChunk(pos.x);
            int chunkZ = worldToChunk(pos.z);
            Chunk* chunk = chunkManager->getChunk(chunkX, chunkZ);
            if (chunk) {
                int lx = worldToLocal(pos.x, chunkX);
                int lz = worldToLocal(pos.z, chunkZ);
                Cube* block = chunk->getBlock(lx, pos.y, lz);
                block_type bt = block ? block->getType() : AIR;
                // A snow layer is hit only through its slab (snow_layer.h).
                bool hit = bt != AIR && !hasFlag(bt, BF_LIQUID);
                if (hit && bt == SNOW_LAYER) {
                    const float o[3] = {origin.x, origin.y, origin.z}, d[3] = {direction.x, direction.y, direction.z};
                    const int c[3] = {pos.x, pos.y, pos.z};
                    hit = snow_layer::rayHitsSlab(o, d, c, maxDist);
                }
                if (hit) {
                    hitPos = pos;
                    prevPos = prev;
                    return true;
                }
            }
        }

        // Step to next voxel boundary
        prev = pos;
        if (tMax.x < tMax.y && tMax.x < tMax.z) {
            dist = tMax.x;
            tMax.x += tDelta.x;
            pos.x += step.x;
        } else if (tMax.y < tMax.z) {
            dist = tMax.y;
            tMax.y += tDelta.y;
            pos.y += step.y;
        } else {
            dist = tMax.z;
            tMax.z += tDelta.z;
            pos.z += step.z;
        }
    }
    return false;
}
