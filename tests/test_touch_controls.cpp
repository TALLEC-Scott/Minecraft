// Touch controls (touch_controls.h): stick, buttons, tap / hold / drag on
// the world, hotbar taps, against a recording TouchOutput.

#include <gtest/gtest.h>

#include <set>

#include "touch_controls.h"

namespace {

struct Recorder : touch::TouchOutput {
    std::set<int> keysDown;
    bool mouse[2] = {false, false};
    int rightClicks = 0;
    float lookX = 0, lookY = 0;
    void key(int code, bool down) override {
        if (down)
            keysDown.insert(code);
        else
            keysDown.erase(code);
    }
    void mouseButton(int b, bool down) override {
        if (b == 1 && down && !mouse[1]) rightClicks++;
        mouse[b] = down;
    }
    void look(float dx, float dy) override {
        lookX += dx;
        lookY += dy;
    }
    bool held(int code) const { return keysDown.count(code) != 0; }
};

using touch::TouchControls;
namespace key = touch::key;

} // namespace

TEST(TouchControls, StickMovesInEightDirections) {
    Recorder r;
    TouchControls c(r);
    c.stickMove(0.0f, -0.6f);
    EXPECT_TRUE(r.held(key::W));
    EXPECT_FALSE(r.held(key::A) || r.held(key::D) || r.held(key::S));
    c.stickMove(0.5f, -0.5f); // up-right diagonal
    EXPECT_TRUE(r.held(key::W) && r.held(key::D));
    c.stickMove(-0.7f, 0.1f); // mostly left: stays straight
    EXPECT_TRUE(r.held(key::A));
    EXPECT_FALSE(r.held(key::W) || r.held(key::S));
    c.stickMove(0.0f, 0.6f);
    EXPECT_TRUE(r.held(key::S));
    c.stickMove(0.1f, 0.1f); // inside the dead zone
    EXPECT_TRUE(r.keysDown.empty());
}

TEST(TouchControls, StickAtTheRimSprintsForwardOnly) {
    Recorder r;
    TouchControls c(r);
    c.stickMove(0.0f, -1.0f);
    EXPECT_TRUE(r.held(key::W) && r.held(key::R));
    c.stickMove(0.0f, -0.6f);
    EXPECT_FALSE(r.held(key::R)) << "eased off: walking";
    c.stickMove(0.0f, 1.0f);
    EXPECT_FALSE(r.held(key::R)) << "no sprinting backwards";
    c.stickEnd();
    EXPECT_TRUE(r.keysDown.empty());
}

TEST(TouchControls, QuickTapUsesAndPlaces) {
    Recorder r;
    TouchControls c(r);
    c.worldStart(1, 500, 300, 0.0);
    c.tick(0.05);
    c.worldEnd(1, 0.1);
    EXPECT_EQ(r.rightClicks, 1);
    EXPECT_TRUE(r.mouse[1]) << "held a moment so the game sees it";
    c.tick(0.1 + TouchControls::CLICK_SECONDS);
    EXPECT_FALSE(r.mouse[1]);
    EXPECT_FALSE(r.mouse[0]) << "a tap never breaks";
}

TEST(TouchControls, HoldingStillBreaksUntilLifted) {
    Recorder r;
    TouchControls c(r);
    c.worldStart(1, 500, 300, 0.0);
    c.tick(0.1);
    EXPECT_FALSE(r.mouse[0]);
    c.tick(TouchControls::HOLD_SECONDS + 0.01);
    EXPECT_TRUE(r.mouse[0]);
    c.worldMove(1, 520, 300, 1.0); // aiming while breaking
    EXPECT_TRUE(r.mouse[0]);
    EXPECT_FLOAT_EQ(r.lookX, 20.0f);
    c.worldEnd(1, 2.0);
    EXPECT_FALSE(r.mouse[0]);
    EXPECT_EQ(r.rightClicks, 0) << "a hold isn't a tap";
}

TEST(TouchControls, DraggingLooksAround) {
    Recorder r;
    TouchControls c(r);
    c.worldStart(1, 500, 300, 0.0);
    c.worldMove(1, 505, 302, 0.02); // within the slop: still a tap
    EXPECT_FLOAT_EQ(r.lookX, 0.0f);
    c.worldMove(1, 560, 280, 0.05);
    EXPECT_FLOAT_EQ(r.lookX, 60.0f) << "the whole drag from the touch point";
    EXPECT_FLOAT_EQ(r.lookY, -20.0f);
    c.tick(1.0);
    EXPECT_FALSE(r.mouse[0]) << "a drag never starts breaking";
    c.worldEnd(1, 1.0);
    EXPECT_EQ(r.rightClicks, 0);
}

TEST(TouchControls, HotbarTapsSelectSlots) {
    Recorder r;
    TouchControls c(r);
    touch::HotbarRect bar;
    bar.x = 100;
    bar.y = 600;
    bar.w = 500;
    bar.h = 50;
    bar.slots = 10;
    c.setHotbar(bar);
    c.worldStart(1, 120, 620, 0.0); // slot 1
    EXPECT_TRUE(r.held(key::DIGIT_1));
    c.worldEnd(1, 0.1);
    EXPECT_TRUE(r.keysDown.empty());
    c.worldStart(2, 590, 620, 0.2); // the tenth slot is 0
    EXPECT_TRUE(r.held(key::DIGIT_0));
    c.worldMove(2, 400, 300, 0.3);
    EXPECT_FLOAT_EQ(r.lookX, 0.0f) << "hotbar touches don't look";
    c.worldEnd(2, 0.4);
    EXPECT_EQ(r.rightClicks, 0);
}

TEST(TouchControls, ButtonsHoldTheirKey) {
    Recorder r;
    TouchControls c(r);
    c.buttonStart(key::SPACE);
    EXPECT_TRUE(r.held(key::SPACE));
    c.buttonEnd(key::SPACE);
    EXPECT_FALSE(r.held(key::SPACE));
}

TEST(TouchControls, HitButtonHoldsTheLeftButton) {
    Recorder r;
    TouchControls c(r);
    c.hitStart();
    EXPECT_TRUE(r.mouse[0]) << "attacks at once, no hold delay";
    c.hitEnd();
    EXPECT_FALSE(r.mouse[0]);
}

TEST(TouchControls, HitAndHoldToBreakShareTheLeftButton) {
    Recorder r;
    TouchControls c(r);
    c.worldStart(1, 500, 300, 0.0);
    c.tick(1.0); // holding the world: breaking
    c.hitStart();
    c.hitEnd();
    EXPECT_TRUE(r.mouse[0]) << "still held by the finger on the world";
    c.hitStart();
    c.worldEnd(1, 2.0);
    EXPECT_TRUE(r.mouse[0]) << "still held by the Hit button";
    c.hitEnd();
    EXPECT_FALSE(r.mouse[0]);
}

TEST(TouchControls, ReleaseAllLetsGoOfEverything) {
    Recorder r;
    TouchControls c(r);
    c.stickMove(0.0f, -1.0f);
    c.worldStart(1, 500, 300, 0.0);
    c.tick(1.0); // breaking
    c.worldStart(2, 400, 300, 1.0);
    c.worldEnd(2, 1.05); // a tap's click still held
    c.releaseAll();
    EXPECT_TRUE(r.keysDown.empty());
    EXPECT_FALSE(r.mouse[0]);
    EXPECT_FALSE(r.mouse[1]);
}
