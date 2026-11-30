// Fire (fire_rules.h, fire_spread.h), flint and steel (item.h, recipes.h,
// mining.h): Minecraft's flammability values, spread rules and lava
// ignition, run against an in-memory world.

#include <gtest/gtest.h>

#include <map>
#include <tuple>

#include "fire_rules.h"
#include "fire_spread.h"
#include "inventory_model.h"
#include "item.h"
#include "mining.h"
#include "recipes.h"

namespace {

// A sparse world: everything unset is air, below y = 0 is bedrock.
class FakeFireWorld : public FireWorld {
  public:
    std::map<std::tuple<int, int, int>, std::pair<block_type, uint8_t>> cells;
    int primed = 0;
    bool isHumid = false;

    void put(int x, int y, int z, block_type t) { cells[{x, y, z}] = {t, 0}; }
    block_type blockAt(int x, int y, int z) const override {
        if (y < 0) return BEDROCK;
        auto it = cells.find({x, y, z});
        return it == cells.end() ? AIR : it->second.first;
    }
    uint8_t stateAt(int x, int y, int z) const override {
        auto it = cells.find({x, y, z});
        return it == cells.end() ? 0 : it->second.second;
    }
    void setBlock(int x, int y, int z, block_type t, uint8_t state) override {
        if (t == AIR)
            cells.erase({x, y, z});
        else
            cells[{x, y, z}] = {t, state};
    }
    void primeTnt(int x, int y, int z) override {
        ++primed;
        cells.erase({x, y, z});
    }
    bool humid(int, int) const override { return isHumid; }
    int count(block_type t) const {
        int n = 0;
        for (const auto& [k, v] : cells) n += v.first == t;
        return n;
    }
};

// Stone floor of `r` around the origin at y = 0.
void floor(FakeFireWorld& w, int r) {
    for (int x = -r; x <= r; ++x)
        for (int z = -r; z <= r; ++z) w.put(x, 0, z, STONE);
}

// Runs the automaton for `ticks` game ticks.
void run(FireSpread& f, FakeFireWorld& w, int ticks, uint64_t start = 1) {
    for (int t = 0; t < ticks; ++t) f.tick(w, start + static_cast<uint64_t>(t));
}

} // namespace

TEST(FireRules, MinecraftFlammability) {
    EXPECT_EQ(fire::flammability(WOOD).ignite, 5);
    EXPECT_EQ(fire::flammability(WOOD).burn, 5);
    EXPECT_EQ(fire::flammability(PLANKS).burn, 20);
    EXPECT_EQ(fire::flammability(JUNGLE_LEAVES).ignite, 30);
    EXPECT_EQ(fire::flammability(JUNGLE_LEAVES).burn, 60);
    EXPECT_EQ(fire::flammability(TALL_GRASS).ignite, 60);
    EXPECT_EQ(fire::flammability(TALL_GRASS).burn, 100);
    EXPECT_EQ(fire::flammability(VINE).ignite, 15);
    EXPECT_TRUE(fire::isFlammable(TNT));
    for (block_type t : {STONE, DIRT, GRASS, SAND, COBBLESTONE, CRAFTING_TABLE, SNOW, ICE, WATER, AIR, FIRE})
        EXPECT_FALSE(fire::isFlammable(t)) << static_cast<int>(t);
}

TEST(FireRules, SpreadOddsFollowMinecraftsFormula) {
    // (ignite + 40 + difficulty 2 × 7) / (age + 30)
    EXPECT_EQ(fire::spreadOdds(60, 0, false), (60 + 40 + 14) / 30);
    EXPECT_EQ(fire::spreadOdds(30, 15, false), (30 + 40 + 14) / 45);
    EXPECT_EQ(fire::spreadOdds(60, 0, true), (60 + 40 + 14) / 30 / 2) << "humid biomes halve it";
    EXPECT_EQ(fire::spreadOdds(0, 0, false), 0);
    EXPECT_EQ(fire::spreadLimit(1), 100);
    EXPECT_EQ(fire::spreadLimit(4), 400) << "harder to spread far up";
}

TEST(FireRules, StandsOnSolidGroundOrNextToFuel) {
    FakeFireWorld w;
    auto at = [&](int x, int y, int z) { return w.blockAt(x, y, z); };
    w.put(0, 0, 0, STONE);
    EXPECT_TRUE(fire::canStand(0, 1, 0, at));
    EXPECT_FALSE(fire::canStand(5, 5, 5, at)) << "mid-air";
    w.put(5, 5, 6, OAK_LOG_X);
    EXPECT_TRUE(fire::canStand(5, 5, 5, at)) << "on the side of a log";
}

TEST(FireRules, SheetsOnBurningSidesUnlessStandingOnSomething) {
    FakeFireWorld w;
    auto at = [&](int x, int y, int z) { return w.blockAt(x, y, z); };
    w.put(0, 0, 0, STONE);
    w.put(1, 1, 0, WOOD);
    EXPECT_EQ(fire::sideSheets(0, 1, 0, at), 0) << "on the ground: standing flames";
    w.put(1, 5, 0, WOOD);   // +X (bit 0)
    w.put(0, 5, -1, LEAVES); // -Z (bit 3)
    w.put(-1, 5, 0, STONE); // not flammable: no sheet
    EXPECT_EQ(fire::sideSheets(0, 5, 0, at), (1 << 0) | (1 << 3)) << "in the air: a sheet per burning side";
    w.put(0, 4, 0, LEAVES);
    EXPECT_EQ(fire::sideSheets(0, 5, 0, at), 0) << "on top of leaves: standing";
}

TEST(FireSpread, BurnsOutOnBareGround) {
    FakeFireWorld w;
    floor(w, 3);
    FireSpread f(1);
    f.ignite(w, {0, 1, 0}, 0, 0);
    run(f, w, 20 * 60);
    EXPECT_EQ(w.count(FIRE), 0) << "nothing to burn: it ages and dies";
    EXPECT_EQ(f.trackedCount(), 0u);
}

TEST(FireSpread, DiesWithoutSupport) {
    FakeFireWorld w;
    FireSpread f(2);
    w.put(0, 5, 0, FIRE);
    f.track({0, 5, 0}, 0);
    run(f, w, 60);
    EXPECT_EQ(w.blockAt(0, 5, 0), AIR);
}

TEST(FireSpread, SpreadsThroughAForestAndBurnsItDown) {
    FakeFireWorld w;
    floor(w, 8);
    // A 5×5 grove of logs topped with leaves.
    for (int x = -2; x <= 2; ++x)
        for (int z = -2; z <= 2; ++z) {
            w.put(x * 2, 1, z * 2, WOOD);
            w.put(x * 2, 2, z * 2, WOOD);
            for (int dx = -1; dx <= 1; ++dx)
                for (int dz = -1; dz <= 1; ++dz) w.put(x * 2 + dx, 3, z * 2 + dz, LEAVES);
        }
    const int fuel = w.count(WOOD) + w.count(LEAVES);
    FireSpread f(3);
    f.ignite(w, {-5, 1, -4}, 0, 0); // at the edge, next to a log
    int maxFires = 0;
    for (int t = 1; t <= 20 * 600; ++t) {
        f.tick(w, static_cast<uint64_t>(t));
        maxFires = std::max(maxFires, w.count(FIRE));
    }
    EXPECT_GT(maxFires, 5) << "it spread";
    EXPECT_LT(w.count(WOOD) + w.count(LEAVES), fuel / 2) << "most of the grove burnt";
}

TEST(FireSpread, HumidBiomesBurnSlower) {
    auto burnt = [](bool humid) {
        int total = 0;
        for (uint32_t seed = 1; seed <= 6; ++seed) {
            FakeFireWorld w;
            w.isHumid = humid;
            floor(w, 10);
            for (int x = -6; x <= 6; ++x)
                for (int z = -6; z <= 6; ++z) w.put(x, 1, z, LEAVES);
            FireSpread f(seed);
            w.put(0, 2, 0, FIRE);
            f.track({0, 2, 0}, 0);
            run(f, w, 20 * 60);
            total += 169 - w.count(LEAVES);
        }
        return total;
    };
    EXPECT_LT(burnt(true), burnt(false));
}

TEST(FireSpread, PrimesTnt) {
    FakeFireWorld w;
    floor(w, 3);
    w.put(1, 1, 0, TNT);
    w.put(-1, 1, 0, TNT);
    w.put(0, 1, 1, TNT);
    w.put(0, 1, -1, TNT);
    FireSpread f(4);
    f.ignite(w, {0, 1, 0}, 0, 0); // surrounded by TNT on four sides
    run(f, w, 20 * 120);
    EXPECT_GT(w.primed, 0);
}

TEST(FireSpread, LavaLightsFuelAboveIt) {
    int lit = 0;
    for (uint32_t seed = 0; seed < 50; ++seed) {
        FakeFireWorld w;
        w.put(0, 0, 0, LAVA);
        w.put(0, 2, 1, LEAVES); // overhanging leaves, an air cell above the lava touches them
        FireSpread f(seed);
        for (int t = 0; t < 40; ++t) f.lavaRandomTick(w, {0, 0, 0}, static_cast<uint64_t>(t));
        lit += w.count(FIRE) > 0;
    }
    EXPECT_GT(lit, 25) << "most runs set it alight";
}

TEST(FireSpread, LavaLightsNothingWithoutFuel) {
    FakeFireWorld w;
    w.put(0, 0, 0, LAVA);
    for (int x = -3; x <= 3; ++x)
        for (int z = -3; z <= 3; ++z)
            if (x || z) w.put(x, 0, z, STONE);
    FireSpread f(9);
    for (int t = 0; t < 2000; ++t) f.lavaRandomTick(w, {0, 0, 0}, static_cast<uint64_t>(t));
    EXPECT_EQ(w.count(FIRE), 0);
}

TEST(FlintAndSteel, CraftedShapelessFromIronAndFlint) {
    const ItemId I = ITEM_IRON_INGOT, F = ITEM_FLINT, _ = ITEM_EMPTY;
    const ItemId side[4] = {I, F, _, _}, diag[4] = {F, _, _, I};
    EXPECT_EQ(craftResult(side, 2).id, ITEM_FLINT_AND_STEEL);
    EXPECT_EQ(craftResult(diag, 2).id, ITEM_FLINT_AND_STEEL);
    const ItemId spread[9] = {I, _, _, _, _, _, _, _, F};
    EXPECT_EQ(craftResult(spread, 3).id, ITEM_FLINT_AND_STEEL) << "any cells";
    const ItemId extra[4] = {I, F, F, _};
    EXPECT_EQ(craftResult(extra, 2).count, 0) << "exactly the two items";
    EXPECT_EQ(maxStackSize(ITEM_FLINT_AND_STEEL), 1);
    EXPECT_EQ(maxStackSize(ITEM_FLINT), 64);
}

TEST(FlintAndSteel, GravelDropsFlintOneTimeInTen) {
    EXPECT_EQ(blockDrop(GRAVEL, ITEM_EMPTY, 0.05f).id, ITEM_FLINT);
    EXPECT_EQ(blockDrop(GRAVEL, ITEM_EMPTY, 0.5f).id, blockItem(GRAVEL));
    EXPECT_EQ(blockDrop(FIRE, ITEM_EMPTY, 0.5f).count, 0) << "fire drops nothing";
}
