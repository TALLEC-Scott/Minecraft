#pragma once

// The on-screen touch controls (web builds on phones / tablets): an HTML
// overlay over the canvas whose touches drive touch::TouchControls
// (touch_controls.h), which presses the game's own keys and mouse buttons
// through GLFW. Desktop builds compile no-ops.

#include <functional>

#include "touch_controls.h"

namespace touch_overlay {

// A phone or tablet: a coarse (finger) pointer and touch points. Always
// false on desktop builds.
bool isTouchDevice();

// Builds the overlay and wires it up. `look` turns the view by a drag (canvas
// pixels, like mouse movement).
void install(std::function<void(float dx, float dy)> look);

// What the controls should show this frame.
struct State {
    bool playing = false;       // in the world, not in a menu or dead
    bool inventoryOpen = false; // only a close button; taps reach the inventory
    bool flying = false;        // fly-down button
    bool multiplayer = false;   // push-to-talk button
    touch::HotbarRect hotbar;
};
void update(const State& state, double now);

} // namespace touch_overlay
