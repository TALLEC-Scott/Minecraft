#pragma once

// Touch controls for phones and tablets (web builds), in the style of
// Minecraft's mobile edition. An HTML overlay (touch_overlay.cpp) draws a
// movement stick, buttons and a see-through "world" layer over the canvas,
// and forwards each touch here. TouchControls turns them into the game's
// own input through TouchOutput: keys (WASD, Space...), mouse buttons and
// look, so the rest of the game reads them like a keyboard and mouse.
//
//   stick              -> W / A / S / D (8 directions), R (sprint) pushed to the rim
//   button             -> its key, held while touched (jump, fly down, E, M, V)
//   world: drag        -> look around
//   world: quick tap   -> right click (use / place)
//   world: hold still  -> left button held until lifted (break / attack)
//   world: on hotbar   -> that slot's number key
//   Hit button         -> left button held while touched (attack / mine)
//
// Pure (no GL, no DOM), so it is unit-tested with a fake TouchOutput.

#include <cmath>
#include <map>

namespace touch {

// Browser key codes the controls press (GLFW maps them to its own).
namespace key {
inline constexpr int W = 87, A = 65, S = 83, D = 68, R = 82, SPACE = 32, SHIFT = 16;
inline constexpr int DIGIT_1 = 49, DIGIT_0 = 48;
} // namespace key

class TouchOutput {
  public:
    virtual ~TouchOutput() = default;
    virtual void key(int keyCode, bool down) = 0;
    virtual void mouseButton(int button, bool down) = 0; // 0 left, 1 right
    virtual void look(float dx, float dy) = 0;           // canvas pixels, like a mouse
};

// The hotbar as drawn (canvas pixels), for taps on it.
struct HotbarRect {
    float x = 0, y = 0, w = 0, h = 0;
    int slots = 10;
    bool contains(float px, float py) const { return w > 0 && px >= x && px < x + w && py >= y && py < y + h; }
    // Slot 0..slots-1 under px.
    int slotAt(float px) const {
        int s = static_cast<int>((px - x) / (w / static_cast<float>(slots)));
        return s < 0 ? 0 : s >= slots ? slots - 1 : s;
    }
};

class TouchControls {
  public:
    // Stick: offsets past DEAD_ZONE (of the radius) on an axis press that
    // axis' key; past SPRINT_AT forward also holds sprint.
    static constexpr float DEAD_ZONE = 0.35f;
    static constexpr float SPRINT_AT = 0.9f;
    // World touches: moving more than TAP_SLOP pixels makes it a look drag;
    // held still HOLD_SECONDS it starts breaking.
    static constexpr float TAP_SLOP = 12.0f;
    static constexpr double HOLD_SECONDS = 0.3;
    // A tap's right click is held this long so the game's per-frame polling
    // sees it.
    static constexpr double CLICK_SECONDS = 0.1;

    explicit TouchControls(TouchOutput& out) : out_(out) {}

    void setHotbar(const HotbarRect& h) { hotbar_ = h; }

    // Stick: (nx, ny) is the finger's offset from its centre over its
    // radius (screen axes: +y down), any length; released at end.
    void stickMove(float nx, float ny);
    void stickEnd() { stickMove(0.0f, 0.0f); }

    // A button with key `keyCode`, held while touched.
    void buttonStart(int keyCode) { out_.key(keyCode, true); }
    void buttonEnd(int keyCode) { out_.key(keyCode, false); }

    // The Hit button: the left button, held while touched. Shares it with
    // hold-to-break, so neither lets go while the other still holds it.
    void hitStart();
    void hitEnd();

    // World layer touches, in canvas pixels.
    void worldStart(int id, float x, float y, double now);
    void worldMove(int id, float x, float y, double now);
    void worldEnd(int id, double now);

    // Once a frame: starts holds, ends tap clicks.
    void tick(double now);

    // Lets go of everything (controls hidden: menus, inventory, pause).
    void releaseAll();

  private:
    enum class Kind { Pending, Look, Breaking, Hotbar };
    struct WorldTouch {
        Kind kind = Kind::Pending;
        float startX = 0, startY = 0, lastX = 0, lastY = 0;
        double startTime = 0;
        int hotbarKey = 0;
    };
    TouchOutput& out_;
    HotbarRect hotbar_;
    std::map<int, WorldTouch> world_;
    bool stickKeys_[5] = {}; // W A S D R held
    double clickUntil_ = -1.0; // right click held until
    bool breaking_ = false;   // left button down (hold-to-break or Hit)
    bool hitHeld_ = false;

    void setStickKey(int index, int keyCode, bool down);
    void startBreaking();
    void stopBreakingIfIdle();
};

} // namespace touch
