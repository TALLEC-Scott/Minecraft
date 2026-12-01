#include "touch_controls.h"

namespace touch {

void TouchControls::setStickKey(int index, int keyCode, bool down) {
    if (stickKeys_[index] == down) return;
    stickKeys_[index] = down;
    out_.key(keyCode, down);
}

void TouchControls::stickMove(float nx, float ny) {
    const float len = std::sqrt(nx * nx + ny * ny);
    const bool active = len > DEAD_ZONE;
    // Each axis on its own past the dead zone gives 8 directions; a mostly
    // straight push stays straight (the other axis must reach half of it).
    const float ax = std::fabs(nx), ay = std::fabs(ny);
    const bool horizontal = active && ax > DEAD_ZONE * 0.5f && ax >= ay * 0.5f;
    const bool vertical = active && ay > DEAD_ZONE * 0.5f && ay >= ax * 0.5f;
    setStickKey(0, key::W, vertical && ny < 0.0f);
    setStickKey(2, key::S, vertical && ny > 0.0f);
    setStickKey(1, key::A, horizontal && nx < 0.0f);
    setStickKey(3, key::D, horizontal && nx > 0.0f);
    setStickKey(4, key::R, vertical && ny < 0.0f && len >= SPRINT_AT);
}

void TouchControls::startBreaking() {
    if (!breaking_) out_.mouseButton(0, true);
    breaking_ = true;
}

void TouchControls::hitStart() {
    hitHeld_ = true;
    startBreaking();
}

void TouchControls::hitEnd() {
    hitHeld_ = false;
    stopBreakingIfIdle();
}

void TouchControls::stopBreakingIfIdle() {
    if (!breaking_ || hitHeld_) return;
    for (const auto& [id, t] : world_)
        if (t.kind == Kind::Breaking) return;
    out_.mouseButton(0, false);
    breaking_ = false;
}

void TouchControls::worldStart(int id, float x, float y, double now) {
    WorldTouch t;
    t.startX = t.lastX = x;
    t.startY = t.lastY = y;
    t.startTime = now;
    if (hotbar_.contains(x, y)) {
        // Slots 1..9 are keys 1..9, the tenth is 0.
        const int slot = hotbar_.slotAt(x);
        t.kind = Kind::Hotbar;
        t.hotbarKey = slot == 9 ? key::DIGIT_0 : key::DIGIT_1 + slot;
        out_.key(t.hotbarKey, true);
    }
    world_[id] = t;
}

void TouchControls::worldMove(int id, float x, float y, double /*now*/) {
    auto it = world_.find(id);
    if (it == world_.end()) return;
    WorldTouch& t = it->second;
    if (t.kind == Kind::Hotbar) return;
    if (t.kind == Kind::Pending) {
        const float dx = x - t.startX, dy = y - t.startY;
        if (dx * dx + dy * dy <= TAP_SLOP * TAP_SLOP) return;
        t.kind = Kind::Look;
        t.lastX = t.startX;
        t.lastY = t.startY;
    }
    // Looking, or aiming while breaking.
    out_.look(x - t.lastX, y - t.lastY);
    t.lastX = x;
    t.lastY = y;
}

void TouchControls::worldEnd(int id, double now) {
    auto it = world_.find(id);
    if (it == world_.end()) return;
    const WorldTouch t = it->second;
    world_.erase(it);
    switch (t.kind) {
    case Kind::Hotbar:
        out_.key(t.hotbarKey, false);
        break;
    case Kind::Pending:
        // A quick tap: use / place.
        out_.mouseButton(1, true);
        clickUntil_ = now + CLICK_SECONDS;
        break;
    case Kind::Breaking:
        stopBreakingIfIdle();
        break;
    case Kind::Look:
        break;
    }
}

void TouchControls::tick(double now) {
    for (auto& [id, t] : world_)
        if (t.kind == Kind::Pending && now - t.startTime >= HOLD_SECONDS) {
            t.kind = Kind::Breaking;
            startBreaking();
        }
    if (clickUntil_ >= 0.0 && now >= clickUntil_) {
        out_.mouseButton(1, false);
        clickUntil_ = -1.0;
    }
}

void TouchControls::releaseAll() {
    stickEnd();
    for (const auto& [id, t] : world_)
        if (t.kind == Kind::Hotbar) out_.key(t.hotbarKey, false);
    world_.clear();
    hitHeld_ = false;
    if (breaking_) out_.mouseButton(0, false);
    breaking_ = false;
    if (clickUntil_ >= 0.0) out_.mouseButton(1, false);
    clickUntil_ = -1.0;
}

} // namespace touch
