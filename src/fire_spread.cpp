#include "fire_spread.h"

#include <algorithm>

#include "fire_rules.h"

void FireSpread::schedule(glm::ivec3 p, uint64_t due) {
    auto it = scheduled.find(key(p));
    if (it != scheduled.end()) queue.erase({it->second, it->first});
    scheduled[key(p)] = due;
    queue.insert({due, key(p)});
}

void FireSpread::untrack(glm::ivec3 p) {
    auto it = scheduled.find(key(p));
    if (it == scheduled.end()) return;
    queue.erase({it->second, it->first});
    scheduled.erase(it);
}

void FireSpread::track(glm::ivec3 p, uint64_t now) {
    if (tracked(p)) return;
    schedule(p, now + fire::TICK_BASE + static_cast<uint64_t>(rand(fire::TICK_RANGE)));
}

void FireSpread::ignite(FireWorld& world, glm::ivec3 p, uint8_t age, uint64_t now) {
    world.setBlock(p.x, p.y, p.z, FIRE, age);
    untrack(p);
    track(p, now);
}

void FireSpread::tick(FireWorld& world, uint64_t now) {
    // Fires lit during this pass are due 30+ ticks later, so the loop ends.
    while (!queue.empty() && queue.begin()->first <= now) {
        const auto [x, y, z] = queue.begin()->second;
        untrack({x, y, z});
        tickFire(world, {x, y, z}, now);
    }
}

void FireSpread::burnOut(FireWorld& world, glm::ivec3 n, int chance, int age, uint64_t now) {
    const block_type t = world.blockAt(n.x, n.y, n.z);
    if (rand(chance) >= fire::flammability(t).burn) return;
    if (t == TNT) {
        world.primeTnt(n.x, n.y, n.z);
        return;
    }
    // Burnt: either the fire takes the cell over or it is gone.
    if (rand(age + 10) < 5)
        ignite(world, n, static_cast<uint8_t>(fire::childAge(age, rand(5))), now);
    else
        world.setBlock(n.x, n.y, n.z, AIR, 0);
}

void FireSpread::tickFire(FireWorld& world, glm::ivec3 p, uint64_t now) {
    if (world.blockAt(p.x, p.y, p.z) != FIRE) return; // put out / built over meanwhile
    auto blockAt = [&](int x, int y, int z) { return world.blockAt(x, y, z); };
    if (!fire::canStand(p.x, p.y, p.z, blockAt)) {
        world.setBlock(p.x, p.y, p.z, AIR, 0);
        return;
    }
    const int age = std::min<int>(world.stateAt(p.x, p.y, p.z), fire::MAX_AGE);
    const int newAge = std::min(fire::MAX_AGE, age + rand(3) / 2);
    if (newAge != age) world.setBlock(p.x, p.y, p.z, FIRE, static_cast<uint8_t>(newAge));

    const block_type below = world.blockAt(p.x, p.y - 1, p.z);
    if (!fire::hasFlammableNeighbour(p.x, p.y, p.z, blockAt)) {
        // On bare ground it flickers out after a while.
        if (!hasFlag(below, BF_SOLID) || age > 3) {
            world.setBlock(p.x, p.y, p.z, AIR, 0);
            return;
        }
    } else if (age == fire::MAX_AGE && rand(4) == 0 && !fire::isFlammable(below)) {
        world.setBlock(p.x, p.y, p.z, AIR, 0);
        return;
    }

    const bool humid = world.humid(p.x, p.z);
    const int bonus = humid ? fire::HUMID_BURNOUT : 0;
    for (int d = 0; d < 6; ++d) {
        const glm::ivec3 n(p.x + fire::DIRS[d][0], p.y + fire::DIRS[d][1], p.z + fire::DIRS[d][2]);
        if (n.y < 0 || n.y >= CHUNK_HEIGHT) continue;
        burnOut(world, n, (d >= 4 ? fire::VERTICAL_BURNOUT : fire::SIDE_BURNOUT) + bonus, newAge, now);
    }

    // Spread into air within 3×3 around, from 1 below to 4 above.
    for (int dx = -1; dx <= 1; ++dx)
        for (int dz = -1; dz <= 1; ++dz)
            for (int dy = -1; dy <= 4; ++dy) {
                if (dx == 0 && dy == 0 && dz == 0) continue;
                const glm::ivec3 c(p.x + dx, p.y + dy, p.z + dz);
                if (c.y < 1 || c.y >= CHUNK_HEIGHT - 1) continue;
                if (world.blockAt(c.x, c.y, c.z) != AIR) continue;
                const int odds = fire::spreadOdds(fire::igniteOddsAt(c.x, c.y, c.z, blockAt), newAge, humid);
                if (odds > 0 && rand(fire::spreadLimit(dy)) <= odds)
                    ignite(world, c, static_cast<uint8_t>(fire::childAge(newAge, rand(5))), now);
            }

    if (world.blockAt(p.x, p.y, p.z) == FIRE) track(p, now);
}

void FireSpread::lavaRandomTick(FireWorld& world, glm::ivec3 p, uint64_t now) {
    auto blockAt = [&](int x, int y, int z) { return world.blockAt(x, y, z); };
    const int steps = rand(3);
    if (steps > 0) {
        // Up to two hops up and sideways: light the first air cell that
        // touches something flammable, stop at anything solid.
        glm::ivec3 c = p;
        for (int i = 0; i < steps; ++i) {
            c += glm::ivec3(rand(3) - 1, 1, rand(3) - 1);
            if (c.y < 1 || c.y >= CHUNK_HEIGHT - 1) return;
            const block_type t = world.blockAt(c.x, c.y, c.z);
            if (t == AIR) {
                if (fire::hasFlammableNeighbour(c.x, c.y, c.z, blockAt)) {
                    ignite(world, c, 0, now);
                    return;
                }
            } else if (hasFlag(t, BF_SOLID)) {
                return;
            }
        }
    } else {
        // Or set the top of a flammable block beside it alight.
        for (int i = 0; i < 3; ++i) {
            const glm::ivec3 c = p + glm::ivec3(rand(3) - 1, 0, rand(3) - 1);
            if (c.y + 1 >= CHUNK_HEIGHT - 1) return;
            if (world.blockAt(c.x, c.y + 1, c.z) == AIR && fire::isFlammable(world.blockAt(c.x, c.y, c.z)))
                ignite(world, c + glm::ivec3(0, 1, 0), 0, now);
        }
    }
}
