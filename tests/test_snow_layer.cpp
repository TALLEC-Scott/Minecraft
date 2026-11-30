// Snow layer rules (snow_layer.h): what it rests on, its sides, its sound,
// and the slab the crosshair hits.

#include <gtest/gtest.h>

#include "cube.h"
#include "snow_layer.h"

TEST(SnowLayer, RestsOnGroundAndLeavesNotIceOrPlants) {
    EXPECT_TRUE(snow_layer::canRestOn(SNOW));
    EXPECT_TRUE(snow_layer::canRestOn(STONE));
    EXPECT_TRUE(snow_layer::canRestOn(SPRUCE_LEAVES));
    EXPECT_FALSE(snow_layer::canRestOn(ICE));
    EXPECT_FALSE(snow_layer::canRestOn(TALL_GRASS));
    EXPECT_FALSE(snow_layer::canRestOn(AIR));
    EXPECT_FALSE(snow_layer::canRestOn(WATER));
}

TEST(SnowLayer, SidesHideAgainstSnowLayersAndOpaqueBlocks) {
    EXPECT_TRUE(snow_layer::sideVisible(AIR));
    EXPECT_TRUE(snow_layer::sideVisible(SPRUCE_LEAVES));
    EXPECT_FALSE(snow_layer::sideVisible(SNOW_LAYER));
    EXPECT_FALSE(snow_layer::sideVisible(STONE));
}

TEST(SnowLayer, SoundsLikeSnow) {
    EXPECT_EQ(getStepSound(SNOW_LAYER), STEP_SNOW) << "break and step sound";
}

TEST(SnowLayer, StepSoundIsTheLayersOverTheBlockBelow) {
    EXPECT_EQ(snow_layer::stepSurface(GRASS, SNOW_LAYER), SNOW_LAYER);
    EXPECT_EQ(snow_layer::stepSurface(GRASS, AIR), GRASS);
    EXPECT_EQ(snow_layer::stepSurface(STONE, TALL_GRASS), STONE) << "only snow layers take over";
}

TEST(SnowLayer, CrosshairHitsOnlyTheSlab) {
    const int cell[3] = {0, 10, 0}; // slab spans y 9.5 .. 9.625
    // Looking straight down onto it from above.
    const float down[3] = {0.0f, -1.0f, 0.0f};
    const float above[3] = {0.0f, 12.0f, 0.0f};
    EXPECT_TRUE(snow_layer::rayHitsSlab(above, down, cell, 5.0f));
    EXPECT_FALSE(snow_layer::rayHitsSlab(above, down, cell, 2.0f)) << "out of reach";
    // Level through the cell well above the slab: passes over it.
    const float east[3] = {1.0f, 0.0f, 0.0f};
    const float high[3] = {-2.0f, 10.2f, 0.0f};
    EXPECT_FALSE(snow_layer::rayHitsSlab(high, east, cell, 5.0f));
    // Level through the slab itself.
    const float low[3] = {-2.0f, 9.55f, 0.0f};
    EXPECT_TRUE(snow_layer::rayHitsSlab(low, east, cell, 5.0f));
}
