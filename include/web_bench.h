#pragma once

// Web measurement harness (off by default). Driven by URL query parameters
// on the web build and by `--webbench "<query>"` on desktop (same code path,
// for checking the harness itself and CPU-side numbers natively):
//
//   minecraft.html?seed=42&at=X,Y,Z&yaw=DEG&pitch=DEG&bench=SECONDS
//
//   seed=N        world seed (default 42)
//   at=X,Y,Z      eye position; without it the player spawns normally
//   yaw=, pitch=  degrees (camera convention: yaw 0 = +X, 90 = +Z)
//   bench=S       wait for chunk streaming to settle, measure S seconds,
//                 then console.log one "[webbench] ..." line. 0 / absent =
//                 only stage the scene (camera is then free).
//   label=TEXT    echoed in the result line (default "web")
//   rd=N          render distance override (else settings.txt)
//   fancy=0|1, greedy=0|1, cave=0|1   mesher / cave-culling overrides
//   fly=B         fly along yaw at B blocks/s while measuring (streaming load)
//   uncapped=1    run the main loop via setImmediate instead of rAF, so the
//                 frame rate isn't capped at the display refresh
//   glcount=0     don't wrap the WebGL context to count calls (the wrapper
//                 adds a little JS overhead per call; default on)
//   mute=1        mute music + sounds
//   settle=S      give up waiting for streaming after S seconds (default 60)
//   uploads=legacy|smooth   chunk mesh uploads as before the upload budget
//                 (no budget, 32-bit indices, glBufferData per upload) or
//                 smoothed (upload_budget.h); default per build
//
// The world is a throwaway Creative world (saves/_webbench, never synced
// to IndexedDB), mobs don't spawn, time is pinned to noon at the start.
// Pure parsing + statistics here (unit-tested); the glue is in main.cpp.

#include <array>
#include <string>
#include <vector>

#include <glm/glm.hpp>

namespace webbench {

struct Options {
    bool enabled = false; // `at` or `bench` present
    unsigned int seed = 42;
    bool hasPose = false;
    glm::vec3 eye{0.0f};
    float yaw = 0.0f, pitch = 0.0f;
    double benchSeconds = 0.0;
    std::string label = "web";
    int renderDistance = 0; // 0 = keep settings
    int fancyLeaves = -1, greedy = -1, caveCulling = -1; // -1 = keep settings
    float fly = 0.0f;
    bool uncapped = false;
    bool glCount = true;
    bool mute = false;
    double settleTimeout = 60.0;
    int legacyUploads = -1; // uploads=legacy|smooth; -1 = build default
};

// Parse "?a=1&b=2" (leading '?' optional). Unknown keys are ignored;
// a malformed value for a known key fails with `error` set.
bool parseQuery(const std::string& query, Options& out, std::string& error);

// Main-loop sections, timed back to back so they partition the frame body.
enum class Section {
    Pre,      // audio poll, menu-state checks, clear, sky colour
    Player,   // player update, input, uniforms, multiplayer poll
    World,    // World::update: chunk streaming/integration, water, mobs, particles
    Sky,      // stars, sun, moon billboards
    Terrain,  // World::render: culling, opaque + plant pass, torches, liquids
    Entities, // TNT, dropped items, mobs, remote players
    Clouds,
    Effects,  // particles, block highlight, crack, place pop
    Hand,     // first-person item / arm
    Ui,       // HUD, hotbar, chat, menus
    Swap,     // glfwSwapBuffers + glfwPollEvents
    Count
};
constexpr int SECTION_COUNT = static_cast<int>(Section::Count);
const char* sectionName(Section s);

// One measured frame.
struct Frame {
    double busyMs = 0;                          // main-loop body duration
    std::array<double, SECTION_COUNT> sec{};    // per-section ms
    // Nested zones (inside the sections above).
    double chunkUpdateMs = 0, drainMs = 0, cullMs = 0, opaqueMs = 0, torchMs = 0, liquidMs = 0;
    double uploadMs = 0, syncMeshMs = 0;
    int meshUploads = 0, syncMeshBuilds = 0, chunksIntegrated = 0, meshQueued = 0;
    int uploadsDeferred = 0; // visible chunks that waited for the upload budget
    double backlogBytes = 0, budgetBytes = 0; // upload_budget.h state
    double uploadBytes = 0;
    int chunkDrawCalls = 0, tris = 0, chunksRendered = 0;
    // From the WebGL wrapper (-1 = not counted).
    double glDraws = -1, glCalls = -1, glUniforms = -1, glState = -1, glBufferBytes = -1, glTexUploads = -1;
};

// Nearest-rank percentile (p in [0, 100]) of an unsorted sample; 0 if empty.
double percentile(std::vector<double> v, double p);

class Recorder {
  public:
    void clear() {
        frames.clear();
        intervals.clear();
    }
    void addFrame(const Frame& f) { frames.push_back(f); }
    // Time between successive main-loop starts (the browser frame interval).
    void addInterval(double ms) { intervals.push_back(ms); }
    size_t frameCount() const { return frames.size(); }

    // GPU frame times (ms) from EXT_disjoint_timer_query, if available.
    std::vector<double> gpuMs;

    // The one-line result: "[webbench] label=... frames=... ..." followed
    // by `extra` (scene configuration) verbatim.
    std::string summary(const std::string& label, double seconds, int chunksLoaded, const std::string& extra) const;

  private:
    std::vector<Frame> frames;
    std::vector<double> intervals;
};

} // namespace webbench
