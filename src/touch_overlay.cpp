#include "touch_overlay.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include <memory>

namespace touch_overlay {

#ifdef __EMSCRIPTEN__
namespace {

// clang-format off
EM_JS(int, tov_is_touch_device, (), {
    var coarse = window.matchMedia && window.matchMedia("(pointer: coarse)").matches;
    return (coarse && ((navigator.maxTouchPoints || 0) > 0 || "ontouchstart" in window)) ? 1 : 0;
});

// Keys go in like real key presses; mouse buttons are GLFW's button state,
// which the game polls (glfwGetMouseButton).
EM_JS(void, tov_key, (int code, int down), { if (typeof GLFW !== "undefined") GLFW.onKeyChanged(code, down); });
EM_JS(void, tov_mouse, (int button, int down), {
    if (typeof GLFW === "undefined" || !GLFW.active) return;
    if (down) GLFW.active.buttons |= (1 << button);
    else GLFW.active.buttons &= ~(1 << button);
});

EM_JS(void, tov_install_dom, (), {
    if (document.getElementById("touchUi")) return;
    var css = document.createElement("style");
    css.textContent =
        "#touchUi{position:fixed;left:0;top:0;right:0;bottom:0;pointer-events:none;z-index:10;display:none;" +
        "-webkit-user-select:none;user-select:none;-webkit-touch-callout:none;touch-action:none}" +
        "#touchUi.on{display:block}" +
        "#tWorld{position:absolute;left:0;top:0;right:0;bottom:0;pointer-events:auto;touch-action:none}" +
        ".tBtn{position:absolute;pointer-events:auto;touch-action:none;border-radius:50%;" +
        "background:rgba(255,255,255,0.16);border:2px solid rgba(255,255,255,0.45);color:#fff;" +
        "font:bold 15px monospace;display:flex;align-items:center;justify-content:center;text-shadow:0 0 3px #000}" +
        ".tBtn.down{background:rgba(255,255,255,0.42)}" +
        "#tStick{position:absolute;left:28px;bottom:28px;width:150px;height:150px;border-radius:50%;" +
        "background:rgba(255,255,255,0.10);border:2px solid rgba(255,255,255,0.35);pointer-events:auto;touch-action:none}" +
        "#tKnob{position:absolute;left:43px;top:43px;width:64px;height:64px;border-radius:50%;" +
        "background:rgba(255,255,255,0.45)}" +
        "#tJump{right:34px;bottom:44px;width:88px;height:88px}" +
        "#tHit{right:44px;bottom:148px;width:74px;height:74px}" +
        "#tDown{right:138px;bottom:34px;width:66px;height:66px;display:none}" +
        "#tPause{right:16px;top:16px;width:54px;height:54px}" +
        "#tInv{right:82px;top:16px;width:54px;height:54px}" +
        "#tTalk{right:148px;top:16px;width:54px;height:54px;display:none}" +
        "#touchUi.flying #tDown,#touchUi.mp #tTalk{display:flex}" +
        "#touchUi.inv #tWorld,#touchUi.inv #tStick,#touchUi.inv #tJump,#touchUi.inv #tDown," +
        "#touchUi.inv #tTalk,#touchUi.inv #tPause,#touchUi.inv #tHit{display:none}";
    document.head.appendChild(css);

    var ui = document.createElement("div");
    ui.id = "touchUi";
    ui.innerHTML = "<div id='tWorld'></div><div id='tStick'><div id='tKnob'></div></div>" +
                   "<div class='tBtn' id='tJump' data-key='32'>Jump</div>" +
                   "<div class='tBtn' id='tHit' data-hit='1'>Hit</div>" +
                   "<div class='tBtn' id='tDown' data-key='16'>Down</div>" +
                   "<div class='tBtn' id='tPause' data-key='77'>II</div>" +
                   "<div class='tBtn' id='tInv' data-key='69'>Inv</div>" +
                   "<div class='tBtn' id='tTalk' data-key='86'>Talk</div>";
    document.body.appendChild(ui);

    /* Safari only starts audio inside a gesture: wake the voice chat's too. */
    var wakeAudio = function() {
        var v = Module._voice;
        if (v && v.ctx && v.ctx.state === "suspended") v.ctx.resume();
    };
    var toCanvas = function(t) {
        var c = Module.canvas, r = c.getBoundingClientRect();
        return [(t.clientX - r.left) * c.width / r.width, (t.clientY - r.top) * c.height / r.height];
    };
    var now = function() { return performance.now() / 1000; };

    var world = document.getElementById("tWorld");
    var onWorld = function(phase) {
        return function(e) {
            e.preventDefault();
            for (var i = 0; i < e.changedTouches.length; i++) {
                var t = e.changedTouches[i], p = toCanvas(t);
                _tov_world(phase, t.identifier, p[0], p[1], now());
            }
            if (phase === 2) wakeAudio();
        };
    };
    world.addEventListener("touchstart", onWorld(0), {passive : false});
    world.addEventListener("touchmove", onWorld(1), {passive : false});
    world.addEventListener("touchend", onWorld(2), {passive : false});
    world.addEventListener("touchcancel", onWorld(2), {passive : false});

    var stick = document.getElementById("tStick"), knob = document.getElementById("tKnob"), stickId = null;
    var moveStick = function(t) {
        var r = stick.getBoundingClientRect(), rad = r.width / 2;
        var nx = (t.clientX - r.left - rad) / rad, ny = (t.clientY - r.top - rad) / rad;
        var len = Math.sqrt(nx * nx + ny * ny), k = len > 1 ? 1 / len : 1;
        knob.style.transform = "translate(" + (nx * k * rad * 0.7) + "px," + (ny * k * rad * 0.7) + "px)";
        _tov_stick(nx, ny, 0);
    };
    stick.addEventListener("touchstart", function(e) {
        e.preventDefault();
        var t = e.changedTouches[0];
        stickId = t.identifier;
        moveStick(t);
    }, {passive : false});
    stick.addEventListener("touchmove", function(e) {
        e.preventDefault();
        for (var i = 0; i < e.changedTouches.length; i++)
            if (e.changedTouches[i].identifier === stickId) moveStick(e.changedTouches[i]);
    }, {passive : false});
    var endStick = function(e) {
        e.preventDefault();
        for (var i = 0; i < e.changedTouches.length; i++)
            if (e.changedTouches[i].identifier === stickId) {
                stickId = null;
                knob.style.transform = "";
                _tov_stick(0, 0, 1);
            }
        wakeAudio();
    };
    stick.addEventListener("touchend", endStick, {passive : false});
    stick.addEventListener("touchcancel", endStick, {passive : false});

    ui.querySelectorAll(".tBtn").forEach(function(b) {
        var hit = b.getAttribute("data-hit") === "1", code = parseInt(b.getAttribute("data-key"), 10);
        var press = function(down) { if (hit) _tov_hit(down); else _tov_button(code, down); };
        b.addEventListener("touchstart", function(e) {
            e.preventDefault();
            b.classList.add("down");
            press(1);
        }, {passive : false});
        var up = function(e) {
            e.preventDefault();
            b.classList.remove("down");
            press(0);
            wakeAudio();
        };
        b.addEventListener("touchend", up, {passive : false});
        b.addEventListener("touchcancel", up, {passive : false});
    });
});

EM_JS(void, tov_show, (int on, int inventory, int flying, int multiplayer), {
    var ui = document.getElementById("touchUi");
    if (!ui) return;
    ui.classList.toggle("on", !!on);
    ui.classList.toggle("inv", !!inventory);
    ui.classList.toggle("flying", !!flying);
    ui.classList.toggle("mp", !!multiplayer);
});
// clang-format on

struct WebOutput final : touch::TouchOutput {
    std::function<void(float, float)> lookFn;
    void key(int code, bool down) override { tov_key(code, down ? 1 : 0); }
    void mouseButton(int button, bool down) override { tov_mouse(button, down ? 1 : 0); }
    void look(float dx, float dy) override {
        if (lookFn) lookFn(dx, dy);
    }
};

WebOutput g_output;
std::unique_ptr<touch::TouchControls> g_controls;
int g_shown = -1; // last tov_show flags packed, to touch the DOM only on change

} // namespace
#endif

bool isTouchDevice() {
#ifdef __EMSCRIPTEN__
    return tov_is_touch_device() != 0;
#else
    return false;
#endif
}

void install(std::function<void(float dx, float dy)> look) {
#ifdef __EMSCRIPTEN__
    g_output.lookFn = std::move(look);
    g_controls = std::make_unique<touch::TouchControls>(g_output);
    tov_install_dom();
#else
    (void)look;
#endif
}

void update(const State& state, double now) {
#ifdef __EMSCRIPTEN__
    if (!g_controls) return;
    const bool active = state.playing && !state.inventoryOpen;
    if (!active) g_controls->releaseAll();
    g_controls->setHotbar(state.hotbar);
    g_controls->tick(now);
    const int flags = (state.playing ? 1 : 0) | (state.inventoryOpen ? 2 : 0) | (state.flying ? 4 : 0) |
                      (state.multiplayer ? 8 : 0);
    if (flags != g_shown) {
        g_shown = flags;
        tov_show(state.playing ? 1 : 0, state.inventoryOpen ? 1 : 0, state.flying ? 1 : 0, state.multiplayer ? 1 : 0);
    }
#else
    (void)state;
    (void)now;
#endif
}

} // namespace touch_overlay

#ifdef __EMSCRIPTEN__
// Called by the overlay (tov_install_dom).
extern "C" {
EMSCRIPTEN_KEEPALIVE void tov_world(int phase, int id, float x, float y, double now) {
    using touch_overlay::g_controls;
    if (!g_controls) return;
    if (phase == 0)
        g_controls->worldStart(id, x, y, now);
    else if (phase == 1)
        g_controls->worldMove(id, x, y, now);
    else
        g_controls->worldEnd(id, now);
}
EMSCRIPTEN_KEEPALIVE void tov_stick(float nx, float ny, int end) {
    using touch_overlay::g_controls;
    if (!g_controls) return;
    if (end)
        g_controls->stickEnd();
    else
        g_controls->stickMove(nx, ny);
}
EMSCRIPTEN_KEEPALIVE void tov_hit(int down) {
    using touch_overlay::g_controls;
    if (!g_controls) return;
    if (down)
        g_controls->hitStart();
    else
        g_controls->hitEnd();
}
EMSCRIPTEN_KEEPALIVE void tov_button(int keyCode, int down) {
    using touch_overlay::g_controls;
    if (!g_controls) return;
    if (down)
        g_controls->buttonStart(keyCode);
    else
        g_controls->buttonEnd(keyCode);
}
}
#endif
