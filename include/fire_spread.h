#pragma once

// Fire spread (Minecraft Java FireBlock.tick, LavaFluid.randomTick), on
// the rules in fire_rules.h. Each fire cell has a scheduled tick every
// 30..39 game ticks; on it the fire ages, may die out, burns its
// neighbours away and spreads into nearby air. Lava, on random ticks,
// lights air next to flammable blocks above and around it.
//
// GL-free and world-agnostic (FireWorld), so it is unit-tested. World owns
// one and runs it at 20 TPS (World::update), adapting itself as FireWorld.

#include <cstdint>
#include <map>
#include <random>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include <glm/glm.hpp>

#include "cube.h"

class FireWorld {
  public:
    virtual ~FireWorld() = default;
    virtual block_type blockAt(int x, int y, int z) const = 0;
    virtual uint8_t stateAt(int x, int y, int z) const = 0; // a fire cell's age
    virtual void setBlock(int x, int y, int z, block_type t, uint8_t state) = 0;
    // A TNT block caught fire: prime it (it is still in place).
    virtual void primeTnt(int x, int y, int z) = 0;
    // Jungle / swamp: fire spreads and eats blocks more slowly.
    virtual bool humid(int x, int z) const = 0;
};

class FireSpread {
  public:
    explicit FireSpread(uint32_t seed = 0xF1AEu) : rng(seed) {}

    // A fire cell to tick (placed, spread, or found by a random tick).
    // Idempotent: a cell already scheduled keeps its time.
    void track(glm::ivec3 p, uint64_t now);
    bool tracked(glm::ivec3 p) const { return scheduled.count(key(p)) != 0; }
    size_t trackedCount() const { return scheduled.size(); }

    // Runs every fire whose tick is due at game tick `now`.
    void tick(FireWorld& world, uint64_t now);
    // One fire's scheduled tick (public for tests).
    void tickFire(FireWorld& world, glm::ivec3 p, uint64_t now);
    // Lava's random tick at `p` (the cell holds lava).
    void lavaRandomTick(FireWorld& world, glm::ivec3 p, uint64_t now);

    // Fire placed at game tick `now` by the player or a spread, age `age`.
    void ignite(FireWorld& world, glm::ivec3 p, uint8_t age, uint64_t now);

  private:
    using Key = std::tuple<int, int, int>;
    static Key key(glm::ivec3 p) { return {p.x, p.y, p.z}; }
    std::map<Key, uint64_t> scheduled;              // cell -> due tick
    std::set<std::pair<uint64_t, Key>> queue;       // (due tick, cell), soonest first
    std::mt19937 rng;

    int rand(int n) { return std::uniform_int_distribution<int>(0, n - 1)(rng); }
    void schedule(glm::ivec3 p, uint64_t due);
    void untrack(glm::ivec3 p);
    void burnOut(FireWorld& world, glm::ivec3 n, int chance, int age, uint64_t now);
};
