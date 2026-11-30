#include <climits>
#include <cstring>
#include <iostream>
#include "gl_header.h"
#include <GLFW/glfw3.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/html5.h>
#endif
#ifdef _WIN32
// SetCurrentProcessExplicitAppUserModelID lives in shell32 since Windows 7.
// Request the header by bumping _WIN32_WINNT before including windows.h.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#include <shobjidl.h>
#endif

#include <glm/glm.hpp>
#include <glm/geometric.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <stb/stb_image.h>

#include <vector>
#include <iomanip>
#include <fstream>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <thread>
#include <unordered_map>

#include "audio_output.h"
#include "profiler.h"
#include "tracy_shim.h"

#include "shader.h"
#include "texture.h"
#include "cube.h"
#include "chunk.h"
#include "camera.h"
#include "world.h"
#include "ChunkManager.h"
#include "TerrainGenerator.h"
#include "texture_array.h"
#include "biome_tint_map.h"
#include "screenshot_options.h"
#include "web_bench.h"
#include "player.h"
#include "game_state.h"
#include "ui_renderer.h"
#include "menu.h"
#include "inventory.h"
#include "world_save.h"
#include "world_directory.h"
#include "entity_cube_renderer.h"
#include "entity_manager.h"
#include "block_effects.h"
#include "mob_manager.h"
#include "mob_registry.h"
#include "particle_system.h"
#include "player_renderer.h"
#include "net/chat_overlay.h"
#include "chat_commands.h"
#include "chat_history.h"
#include "held_item_model.h"
#include "held_item_pose.h"
#include "held_light.h"
#include "torch.h"
#include "torch_model.h"
#include "day_cycle.h"
#include "net/net_session.h"
#include "net/multiplayer_menu.h"

#define CURSOR_MODE GLFW_CURSOR

#define WINDOW_WIDTH 1000
#define WINDOW_HEIGHT 1000

int windowWidth = WINDOW_WIDTH;
int windowHeight = WINDOW_HEIGHT;

// On web the settings file has to live under /saves/ (the IDBFS-mounted
// directory), otherwise it sits in MEMFS and is wiped on page reload.
// Desktop keeps it next to the executable for easy manual editing.
#ifdef __EMSCRIPTEN__
constexpr const char* SETTINGS_PATH = "saves/settings.txt";
constexpr const char* CHAT_HISTORY_PATH = "saves/chat_history.txt";
#else
constexpr const char* SETTINGS_PATH = "settings.txt";
constexpr const char* CHAT_HISTORY_PATH = "chat_history.txt";
#endif

// Fallback window size used when "Auto" is selected but neither the
// browser viewport nor the desktop monitor can report a usable size.
constexpr int FALLBACK_WINDOW_WIDTH = 1280;
constexpr int FALLBACK_WINDOW_HEIGHT = 720;

// Cap the frame rate to ~60 FPS in menu / loading / pause states so we don't
// burn GPU cycles when nothing in the world is changing. Uses the idle slack
// just before the swap+poll at the bottom of each menu handler. Returns how
// long the frame should wait — 0 if we've already blown the budget.
static double menuFrameBudgetSeconds() {
#ifdef __EMSCRIPTEN__
    // Browser rAF already paces the main loop; any extra wait would only
    // pile up in the event queue.
    return 0.0;
#else
    using Clock = std::chrono::steady_clock;
    static auto lastFrame = Clock::now();
    constexpr std::chrono::microseconds TARGET{16667}; // ~1/60 s
    auto now = Clock::now();
    auto elapsed = now - lastFrame;
    lastFrame = now;
    if (elapsed >= TARGET) return 0.0;
    auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(TARGET - elapsed);
    return remaining.count() / 1'000'000.0;
#endif
}

// Flush MEMFS → IndexedDB on web so anything we just wrote survives a
// page reload. No-op on desktop.
static void syncToPersistentStorage() {
#ifdef __EMSCRIPTEN__
    if (!WorldSave::persistenceEnabled) return;
    EM_ASM(FS.syncfs(false, function(err) {
        if (err) console.error('IDBFS sync error:', err);
    }););
#endif
}

Player player;
World* w = nullptr;

// Short HUD message (debug mob spawner feedback).
static std::string g_toastText;
static double g_toastTime = -100.0;
#ifndef __EMSCRIPTEN__
static void showToast(const std::string& text) {
    g_toastText = text;
    g_toastTime = glfwGetTime();
}

// Desktop debug spawner state (F7 cycles, F6 spawns).
static int g_debugMobType = 0;
#endif

static bool isSolidAt(int x, int y, int z) {
    if (!w) return false;
    Cube* c = w->getBlock(x, y, z);
    return c && hasFlag(c->getType(), BF_SOLID);
}

// Respawn point: top of the column at the world spawn (15, 15), on the
// water surface if the column is sea (not the sea floor). Falls back to a
// high fly-mode spawn when that chunk isn't loaded (player died far away)
// so the player can't drop through an unloaded column.
static glm::vec3 worldSpawnEye(bool& loaded) {
    constexpr int SPAWN_X = 15, SPAWN_Z = 15;
    loaded = w && w->chunkManager->getChunk(worldToChunk(SPAWN_X), worldToChunk(SPAWN_Z)) != nullptr;
    if (loaded) {
        for (int y = CHUNK_HEIGHT - 1; y >= 0; --y) {
            Cube* c = w->getBlock(SPAWN_X, y, SPAWN_Z);
            if (isSolidAt(SPAWN_X, y, SPAWN_Z) || (c && c->getType() == WATER))
                return glm::vec3(SPAWN_X, static_cast<float>(y) + 0.5f + PLAYER_HEIGHT + 0.01f, SPAWN_Z);
        }
    }
    return glm::vec3(SPAWN_X, 90.0f, SPAWN_Z);
}

// Minecraft-style pixel heart (9x9). X = outline, R = fill, W = highlight.
static const char* const HEART_PIXELS[9] = {
    ".XX...XX.", "XRRX.XRRX", "XRWRXRRRX", "XRRRRRRRX", "XRRRRRRRX",
    ".XRRRRRX.", "..XRRRX..", "...XRX...", "....X....",
};

// Ten hearts (20 half-hearts) left-aligned at (x, y). Outlines blink white
// while `flash` > 0; at <= 4 HP the hearts jitter like Minecraft's.
static void drawHearts(UIRenderer& ui, float x, float y, float health, float flash, double now) {
    constexpr float PX = 2.0f;
    constexpr float HEART_STEP = 9 * PX + 2.0f;
    const glm::vec4 RED(0.86f, 0.08f, 0.10f, 1.0f);
    const glm::vec4 SHINE(1.0f, 0.62f, 0.62f, 1.0f);
    const glm::vec4 EMPTY(0.18f, 0.04f, 0.05f, 0.85f);
    bool blink = flash > 0.0f && (static_cast<int>(now * 10.0) % 2 == 0);
    const glm::vec4 OUTLINE = blink ? glm::vec4(1.0f) : glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
    int hp = static_cast<int>(std::ceil(health));
    for (int i = 0; i < 10; ++i) {
        float hx = x + i * HEART_STEP;
        float hy = y;
        if (hp <= 4) hy += std::round(std::sin(now * 25.0 + i * 1.7) * 1.5);
        int value = hp - i * 2; // >= 2 full, 1 half, <= 0 empty
        for (int r = 0; r < 9; ++r) {
            for (int c = 0; c < 9; ++c) {
                char p = HEART_PIXELS[r][c];
                if (p == '.') continue;
                glm::vec4 col = OUTLINE;
                if (p != 'X') {
                    bool filled = value >= 2 || (value == 1 && c <= 4);
                    col = filled ? (p == 'W' ? SHINE : RED) : EMPTY;
                }
                ui.drawRect(hx + c * PX, hy + r * PX, PX, PX, col);
            }
        }
    }
}

// Pixel drumstick (9x9) for the food bar. X = outline, M = meat,
// W = highlight, B = bone.
static const char* const FOOD_PIXELS[9] = {
    ".....XXX.", "....XMMMX", "...XMWMMX", "...XMMMMX", "..XMMMMX.",
    ".XBXXXX..", "XBBX.....", "XBX......", ".X.......",
};

// Ten drumsticks (20 half points) right-aligned so the rightmost sits at
// x + width. They shake when saturation has run out, as in Minecraft.
static void drawFood(UIRenderer& ui, float rightX, float y, int food, float saturation, double now) {
    constexpr float PX = 2.0f;
    constexpr float STEP = 9 * PX + 2.0f;
    const glm::vec4 MEAT(0.70f, 0.40f, 0.18f, 1.0f);
    const glm::vec4 SHINE(0.93f, 0.66f, 0.42f, 1.0f);
    const glm::vec4 BONE(0.94f, 0.91f, 0.84f, 1.0f);
    const glm::vec4 EMPTY(0.16f, 0.10f, 0.06f, 0.85f);
    const glm::vec4 OUTLINE(0.0f, 0.0f, 0.0f, 1.0f);
    for (int i = 0; i < 10; ++i) {
        float fx = rightX - (i + 1) * STEP + 2.0f; // i = 0 is the rightmost
        float fy = y;
        if (saturation <= 0.0f) fy += std::round(std::sin(now * 23.0 + i * 2.3) * 1.5);
        int value = food - i * 2; // >= 2 full, 1 half (right half), <= 0 empty
        for (int r = 0; r < 9; ++r) {
            for (int c = 0; c < 9; ++c) {
                char p = FOOD_PIXELS[r][c];
                if (p == '.') continue;
                glm::vec4 col = OUTLINE;
                if (p != 'X') {
                    bool filled = value >= 2 || (value == 1 && c >= 4);
                    col = filled ? (p == 'W' ? SHINE : (p == 'B' ? BONE : MEAT)) : EMPTY;
                }
                ui.drawRect(fx + c * PX, fy + r * PX, PX, PX, col);
            }
        }
    }
}

// A brand-new world, or a respawn while the spawn chunk was unloaded: once
// the spawn chunk has loaded, stand the player on the ground at the spawn
// column instead of dropping them from y = 90 (which costs hearts in
// Survival).
static bool g_placeAtSpawn = false;

// Loading-state tracking: the chunk the player will spawn in, plus a start
// time used to render progress (and enforce a safety timeout).
int g_loadingSpawnCx = 0;
int g_loadingSpawnCz = 0;
double g_loadingStartTime = 0.0;
std::string g_loadingWorldName;

bool xKeyPressed = false;
bool wireframeMode = false;
bool showCoordinates = false; // /gamerule showcoordinates

bool f12KeyPressed = false;
bool fullscreenMode = false;

bool doDaylightCycle = true;
bool previousDaylight = false;

GameState currentState = GameState::MainMenu;
GameSettings gameSettings;
bool escKeyPressed = false;
bool enterKeyPressed = false;
Inventory inventory;
bool eKeyPressed = false;

// Frame state (moved to file scope for Emscripten main loop compatibility)
static GLFWwindow* g_window = nullptr;
static Shader* g_shader = nullptr;
static UIRenderer* g_uiRenderer = nullptr;
static Menu* g_menu = nullptr;
static ChatOverlay* g_chat = nullptr;

// Sound files exist on disk from the start on desktop. On the web they
// arrive after startup: web/shell.html fetches sounds.data in the
// background once the game is running. Until then no sound is loaded and
// every play call is a silent no-op.
static bool g_soundsLoaded = false;

static void loadWorldSounds(World& world, ma_engine* engine) {
    world.waterSimulator->initAudio(engine);
    world.blockEffects->initAudio(engine);
    world.entityManager->initAudio(engine);
    world.mobManager->initAudio(engine);
}

// Fraction of sounds.data downloaded (from file_packager's
// Module.dataFileDownloads), or -1 once the sounds are loaded / on desktop.
static float soundsDownloadProgress() {
    if (g_soundsLoaded) return -1.0f;
#ifdef __EMSCRIPTEN__
    return (float)EM_ASM_DOUBLE({
        var d = Module['dataFileDownloads'] || {};
        for (var k in d)
            if (k.indexOf('sounds.data') >= 0 && d[k].total > 0) return d[k].loaded / d[k].total;
        return 0;
    });
#else
    return -1.0f;
#endif
}

// Polled every frame; loads the menu, player and current-world sounds the
// first time the files are present. Worlds created later load their own
// sounds in switchToWorld.
static void loadSoundsWhenReady() {
    if (g_soundsLoaded || !g_menu || !std::filesystem::exists("assets/Sounds/click.ogg")) return;
    g_soundsLoaded = true;
    std::cout << "Sounds loaded" << std::endl;
    ma_engine* engine = g_menu->getAudioEngine();
    g_menu->loadSounds();
    player.initAudio(engine);
    if (w) loadWorldSounds(*w, engine);
}
static GLuint sunVAO, sunVBO, sunEBO;
static GLuint cloudVAO, cloudVBO, cloudEBO;
static GLuint starVAO, starVBO;
static int starCount = 0;
static GLuint cloudWallVAO, cloudWallVBO, cloudWallEBO;
static GLuint highlightVAO, highlightVBO;
static GLuint armVAO, armVBO, armEBO;
static GLuint heldBlockVAO, heldBlockVBO, heldBlockEBO;
static block_type lastHeldBlock = AIR; // track when to rebuild held block mesh

// One extruded model per item sprite, shared by first person, other
// players' hands and dropped items. Each loads on its first draw.
static HeldItemModel& itemModel(const char* spritePath) {
    static std::unordered_map<std::string, std::unique_ptr<HeldItemModel>> models;
    auto& model = models[spritePath];
    if (!model) model = std::make_unique<HeldItemModel>();
    return *model;
}

// The sprite an item is held / dropped as: an item's own icon, or a
// cross-quad plant's texture (flowers, grass), which has no cube form.
// `upright` is set for the latter (drawn standing, not diagonal like the
// tools). nullptr = draw as a block cube, the torch model (TORCH), or nothing.
static const char* heldSpritePath(ItemId id, bool& upright) {
    upright = false;
    if (const char* icon = itemIconPath(id)) return icon;
    block_type bt = itemBlock(id);
    if (bt == AIR || bt == TORCH || !hasFlag(bt, BF_CROSS)) return nullptr;
    upright = true;
    return TextureArray::layerPath(TextureArray::layerForType(bt));
}
static double lastTime = 0, lastFrameTime = 0;
static int nbFrames = 0, chunksRendered = 0;

static void applySettings() {
    glfwSwapInterval(gameSettings.vsync ? 1 : 0);
    player.setMouseSensitivity(gameSettings.mouseSensitivity);
    if (g_menu) g_menu->setMusicVolume(gameSettings.musicVolume);
    // Mesher flags apply even before a world exists (startup calls this with
    // w == nullptr) — otherwise the saved greedy/fancy-leaves choice was
    // ignored until the Settings screen was opened, and benchmarks never
    // used it. Existing chunk meshes are rebuilt when a flag changes.
    bool meshFlagsChanged = g_greedyMeshing != gameSettings.greedyMeshing || g_fancyLeaves != gameSettings.fancyLeaves;
    g_greedyMeshing = gameSettings.greedyMeshing;
    g_fancyLeaves = gameSettings.fancyLeaves;
    if (w) {
        w->chunkManager->setRenderDistance(gameSettings.renderDistance);
        if (meshFlagsChanged)
            for (auto& [pos, chunk] : w->chunkManager->chunks) chunk.markDirty();
    }
    g_caveCulling = gameSettings.caveCulling;
    // Only apply resolution while windowed - fullscreen keeps its
    // monitor-native size and the preset takes effect on exit.
    if (g_window && glfwGetWindowMonitor(g_window) == nullptr) {
        const ResolutionPreset& p = RESOLUTION_PRESETS[gameSettings.resolutionIndex];
        int tw = p.width, th = p.height;
        if (tw == 0 || th == 0) {
            // "Auto": full browser viewport on web (NOT the current
            // canvas size, which would never shrink), or 80% of the
            // primary monitor's video mode on desktop.
#ifdef __EMSCRIPTEN__
            tw = EM_ASM_INT({ return window.innerWidth; });
            th = EM_ASM_INT({ return window.innerHeight; });
#else
            if (const GLFWvidmode* vm = glfwGetVideoMode(glfwGetPrimaryMonitor())) {
                tw = static_cast<int>(vm->width * 0.8f);
                th = static_cast<int>(vm->height * 0.8f);
            }
#endif
            if (tw <= 0 || th <= 0) {
                tw = FALLBACK_WINDOW_WIDTH;
                th = FALLBACK_WINDOW_HEIGHT;
            }
        }
        if (tw != windowWidth || th != windowHeight) glfwSetWindowSize(g_window, tw, th);
    }
}

void framebuffer_size_callback(GLFWwindow* /*window*/, int width, int height) {
    // make sure the viewport matches the new window dimensions; note that width axnd
    // height will be significantly larger than specified on retina displays.
    glViewport(0, 0, width, height);
    windowWidth = width;
    windowHeight = height;
}

void cursorPositionCallback(GLFWwindow* /*window*/, double xPos, double yPos) {
    if (currentState == GameState::Playing && !inventory.isOpen() && !player.isDead())
        player.updateMouseLook(xPos, yPos, windowWidth, windowHeight);
}

void scrollCallback(GLFWwindow* /*window*/, double /*xOffset*/, double yOffset) {
    if (currentState == GameState::Playing && !inventory.isOpen()) {
        int slot = player.getSelectedSlot();
        slot -= (int)yOffset; // scroll up = previous slot
        slot = ((slot % Player::HOTBAR_SIZE) + Player::HOTBAR_SIZE) % Player::HOTBAR_SIZE;
        player.setSelectedSlot(slot);
    }
}

void charCallback(GLFWwindow* /*window*/, unsigned int codepoint) {
    if (g_menu) g_menu->onCharInput(codepoint);
    // '/' opens chat with the slash typed (Minecraft's command shortcut).
    // Done on the char event rather than a key poll so it works on any
    // keyboard layout (on AZERTY '/' is Shift+':').
    if (g_chat && !g_chat->isOpen() && codepoint == '/' && currentState == GameState::Playing && !inventory.isOpen() &&
        !player.isDead()) {
        g_chat->open("/");
        return;
    }
    if (g_chat) g_chat->onCharInput(codepoint);
}

void keyCallback(GLFWwindow* window, int key, int /*scancode*/, int action, int mods) {
    // Forward to menu for active text inputs — menu gates by whether an input is active.
    if (g_menu) g_menu->onKeyInput(window, key, action, mods);
    if (g_chat) g_chat->onKeyInput(window, key, action, mods);
}

glm::vec3 getSkyColor(float angle) {
    glm::vec3 noonColor(0.2f, 0.6f, 1.0f);
    glm::vec3 duskColor(0.05f, 0.05f, 0.15f);
    glm::vec3 nightColor(0.01f, 0.01f, 0.05f);

    float sunHeight = std::sin(angle);

    if (sunHeight > 0.0f) {
        float t = std::min(sunHeight * 2.0f, 1.0f);
        return glm::mix(duskColor, noonColor, t);
    } else {
        float t = std::min(-sunHeight, 1.0f);
        return glm::mix(duskColor, nightColor, t);
    }
}

// Build a small cube mesh for the held block (6 faces, per-face texture from TextureArray)
// Per-face brightness for the first-person arm and held block (the hand
// pass's billboard shader has no lighting): Minecraft's block shading, top
// brightest, then the north/south sides, then east/west, bottom darkest, so
// the boxes read as solid instead of flat cut-outs.
static float heldFaceShade(float ny, float nz) {
    if (ny > 0.5f) return 1.0f;
    if (ny < -0.5f) return 0.5f;
    return std::abs(nz) > 0.5f ? 0.8f : 0.6f;
}
static constexpr float HELD_BLOCK_HALF = 0.15f; // half-size of the held block mesh
static void buildHeldBlockMesh(block_type bt) {
    float s = HELD_BLOCK_HALF;
    // Face definitions: normal direction, then 4 corner offsets (each 3 floats)
    struct Face {
        float nx, ny, nz;
        float v[4][3]; // 4 vertices
        float u[4][2]; // UVs
        int faceIdx;   // for layerForFace
    };
    Face faces[6] = {
        // Front (+Z)
        {0, 0, 1, {{-s, -s, s}, {-s, s, s}, {s, s, s}, {s, -s, s}}, {{0, 0}, {0, 1}, {1, 1}, {1, 0}}, 0},
        // Back (-Z)
        {0, 0, -1, {{s, -s, -s}, {s, s, -s}, {-s, s, -s}, {-s, -s, -s}}, {{0, 0}, {0, 1}, {1, 1}, {1, 0}}, 1},
        // Left (-X)
        {-1, 0, 0, {{-s, -s, -s}, {-s, s, -s}, {-s, s, s}, {-s, -s, s}}, {{0, 0}, {0, 1}, {1, 1}, {1, 0}}, 2},
        // Right (+X)
        {1, 0, 0, {{s, -s, s}, {s, s, s}, {s, s, -s}, {s, -s, -s}}, {{0, 0}, {0, 1}, {1, 1}, {1, 0}}, 3},
        // Top (+Y)
        {0, 1, 0, {{-s, s, s}, {-s, s, -s}, {s, s, -s}, {s, s, s}}, {{0, 0}, {0, 1}, {1, 1}, {1, 0}}, 4},
        // Bottom (-Y)
        {0, -1, 0, {{-s, -s, -s}, {-s, -s, s}, {s, -s, s}, {s, -s, -s}}, {{0, 0}, {0, 1}, {1, 1}, {1, 0}}, 5},
    };
    // 24 verts × 10 floats, 36 indices
    float verts[24 * 10];
    unsigned int indices[36];
    int vi = 0;
    for (int f = 0; f < 6; f++) {
        float layer = (float)TextureArray::layerForFace(bt, faces[f].faceIdx);
        for (int v = 0; v < 4; v++) {
            verts[vi++] = faces[f].v[v][0];
            verts[vi++] = faces[f].v[v][1];
            verts[vi++] = faces[f].v[v][2];
            verts[vi++] = faces[f].u[v][0];
            verts[vi++] = faces[f].u[v][1];
            verts[vi++] = faces[f].nx;
            verts[vi++] = faces[f].ny;
            verts[vi++] = faces[f].nz;
            verts[vi++] = layer;
            verts[vi++] = heldFaceShade(faces[f].ny, faces[f].nz);
        }
        int b = f * 4;
        indices[f * 6 + 0] = b;
        indices[f * 6 + 1] = b + 1;
        indices[f * 6 + 2] = b + 2;
        indices[f * 6 + 3] = b + 2;
        indices[f * 6 + 4] = b + 3;
        indices[f * 6 + 5] = b;
    }
    if (!heldBlockVAO) {
        glGenVertexArrays(1, &heldBlockVAO);
        glGenBuffers(1, &heldBlockVBO);
        glGenBuffers(1, &heldBlockEBO);
    }
    glBindVertexArray(heldBlockVAO);
    glBindBuffer(GL_ARRAY_BUFFER, heldBlockVBO);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, heldBlockEBO);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_DYNAMIC_DRAW);
    constexpr int STRIDE = 10 * sizeof(float);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, STRIDE, nullptr);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, STRIDE, (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, STRIDE, (void*)(5 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, STRIDE, (void*)(8 * sizeof(float)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, STRIDE, (void*)(9 * sizeof(float)));
    glEnableVertexAttribArray(4);
    glBindVertexArray(0);
    lastHeldBlock = bt;
}

#ifndef __EMSCRIPTEN__
// X key and /wireframe. Desktop only: WebGL has no glPolygonMode.
static void setWireframe(bool on) {
    wireframeMode = on;
    glPolygonMode(GL_FRONT_AND_BACK, on ? GL_LINE : GL_FILL);
}
#endif

void processInput(GLFWwindow* window) {
    // Pause: ESC on desktop, M on web (ESC exits pointer lock in browsers
    // and TAB is intercepted by tab-stop focus cycling).
#ifdef __EMSCRIPTEN__
    bool pauseDown = glfwGetKey(window, GLFW_KEY_M) == GLFW_PRESS;
#else
    bool pauseDown = glfwGetKey(window, GLFW_KEY_ESCAPE) == GLFW_PRESS;
#endif
    bool enterDown =
        glfwGetKey(window, GLFW_KEY_ENTER) == GLFW_PRESS || glfwGetKey(window, GLFW_KEY_KP_ENTER) == GLFW_PRESS;

    // Chat captures every game-world key while open (movement, pause, E, …).
    // Return early so a stray T / Esc / WASD press doesn't leak through,
    // but keep tracking the pause + Enter keys so the press that closes
    // chat doesn't also pause the game or reopen chat.
    if (g_chat && g_chat->isOpen()) {
        escKeyPressed = pauseDown;
        enterKeyPressed = enterDown;
        return;
    }

    if (pauseDown && !escKeyPressed) {
        if (inventory.isOpen()) {
            // Close inventory instead of pausing
            inventory.close(player, w);
            glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_DISABLED);
            player.resetMouseState();
        } else {
            currentState = GameState::Paused;
            glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_NORMAL);
            if (g_menu) {
                g_menu->stopMusic();
                g_menu->notifyEscHeldForPause();
            }
        }
        escKeyPressed = pauseDown;
        return;
    }
    escKeyPressed = pauseDown;

#ifndef __EMSCRIPTEN__
    // Enable/Disable wireframe mode
    bool xKeyDown = glfwGetKey(window, GLFW_KEY_X) == GLFW_PRESS;
    if (xKeyDown && !xKeyPressed) setWireframe(!wireframeMode);
    xKeyPressed = xKeyDown;
#endif

    // Inventory toggle: 'E' key (edge-triggered)
    bool eKeyDown = glfwGetKey(window, GLFW_KEY_E) == GLFW_PRESS;
    if (eKeyDown && !eKeyPressed) {
        inventory.toggle(player, w);
        if (inventory.isOpen()) {
            glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_NORMAL);
        } else {
            glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_DISABLED);
            player.resetMouseState();
        }
    }
    eKeyPressed = eKeyDown;

    // Chat open: 'T' or Enter (edge-triggered). Not allowed when the
    // inventory is up so we don't eat the player's keystrokes mid-menu.
    static bool tKeyPressed = false;
    bool tKeyDown = glfwGetKey(window, GLFW_KEY_T) == GLFW_PRESS;
    if (((tKeyDown && !tKeyPressed) || (enterDown && !enterKeyPressed)) && g_chat && !inventory.isOpen()) {
        g_chat->open();
    }
    tKeyPressed = tKeyDown;
    enterKeyPressed = enterDown;

    // Skip player input while inventory is open
    if (inventory.isOpen()) return;

    // Player input
    player.handleInput(window, w);
    if (player.takeCraftingTableRequest()) {
        inventory.openCraftingTable();
        glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_NORMAL);
    }

#ifndef __EMSCRIPTEN__
    // Debug mob spawner (desktop only): F7 cycles the mob type, F6 spawns
    // one ~3 blocks in front of the player, facing them. Debug spawns are
    // persistent (never natural-despawn).
    static bool f6Held = false, f7Held = false;
    bool f7Down = glfwGetKey(window, GLFW_KEY_F7) == GLFW_PRESS;
    if (f7Down && !f7Held) {
        g_debugMobType = (g_debugMobType + 1) % MOB_TYPE_COUNT;
        showToast(std::string("Debug spawn: ") + mobName(static_cast<MobType>(g_debugMobType)) + " (F6)");
    }
    f7Held = f7Down;
    bool f6Down = glfwGetKey(window, GLFW_KEY_F6) == GLFW_PRESS;
    if (f6Down && !f6Held && w && w->mobManager) {
        glm::vec3 f = player.getFront();
        glm::vec2 flat(f.x, f.z);
        flat = glm::dot(flat, flat) > 1e-6f ? glm::normalize(flat) : glm::vec2(1.0f, 0.0f);
        glm::vec3 feet = player.getFeetPosition();
        int bx = static_cast<int>(std::floor(feet.x + flat.x * 3.0f + 0.5f));
        int bz = static_cast<int>(std::floor(feet.z + flat.y * 3.0f + 0.5f));
        int by = static_cast<int>(std::floor(feet.y + 0.5f));
        // Climb out of terrain: first cell with two free blocks above.
        for (int i = 0; i < 16 && (isSolidAt(bx, by, bz) || isSolidAt(bx, by + 1, bz)); ++i) ++by;
        auto type = static_cast<MobType>(g_debugMobType);
        if (Mob* m = w->mobManager->spawnMob(type, glm::vec3(bx, by - 0.5f, bz), true)) {
            m->yaw = m->prevYaw = m->headYaw = m->prevHeadYaw = yawFromDirection(-flat.x, -flat.y);
            showToast(std::string("Spawned ") + mobName(type));
        }
    }
    f6Held = f6Down;
#endif

#ifndef __EMSCRIPTEN__
    // Enable/Disable fullscreen mode
    bool f12KeyDown = glfwGetKey(window, GLFW_KEY_F12) == GLFW_PRESS;
    if (f12KeyDown && !f12KeyPressed) {
        GLFWmonitor* monitor = glfwGetPrimaryMonitor();
        const GLFWvidmode* videoMode = glfwGetVideoMode(monitor);
        fullscreenMode = !fullscreenMode;
        if (fullscreenMode && glfwGetWindowMonitor(window) == nullptr) {
            glfwSetWindowMonitor(window, monitor, 0, 0, videoMode->width, videoMode->height, videoMode->refreshRate);
        } else {
            glfwSetWindowMonitor(window, nullptr, 100, 100, 800, 600, GLFW_DONT_CARE);
        }
    }
    f12KeyPressed = f12KeyDown;
#endif
}

// --- Web bench harness (web_bench.h): JS side ---
// On the web, the WebGL context is wrapped to count calls per frame and a
// TIME_ELAPSED query brackets each measured frame when the
// EXT_disjoint_timer_query_webgl2 extension is exposed. Desktop: stubs.
#ifdef __EMSCRIPTEN__
// JS bodies are EM_JS (the body goes through the C preprocessor: double
// quotes only, no apostrophes, even in comments).
EM_JS_DEPS(webbench, "$stringToNewUTF8,$UTF8ToString");

EM_JS(char*, wb_query_js, (), { return stringToNewUTF8(location.search || ""); });

// c: 0 draw calls, 1 all calls, 2 uniform uploads, 3 state changes,
//    4 buffer bytes sent, 5 texture uploads.
EM_JS(void, wb_install_js, (int countCalls), {
    var gl = (typeof GLctx !== "undefined" && GLctx) ? GLctx : Module["ctx"];
    var wb = {c : [ 0, 0, 0, 0, 0, 0 ], counting : !!countCalls, gpu : [], pending : [], free : [], cur : null,
              gl : gl, raw : {}};
    Module["__wb"] = wb;
    [ "beginQuery", "endQuery", "createQuery", "getQueryParameter", "getParameter" ].forEach(function(k) {
        wb.raw[k] = gl[k].bind(gl);
    });
    wb.ext = gl.getExtension("EXT_disjoint_timer_query_webgl2");
    console.log("[webbench] GPU timer " + (wb.ext ? "available" : "unavailable") + ", counting WebGL calls " +
                (wb.counting ? "on" : "off"));
    if (!wb.counting) return;
    var state = {
        enable : 1, disable : 1, bindVertexArray : 1, useProgram : 1, bindTexture : 1, activeTexture : 1,
        blendFunc : 1, depthMask : 1, bindBuffer : 1, cullFace : 1, frontFace : 1, vertexAttrib1f : 1,
        vertexAttrib4f : 1, bindFramebuffer : 1, viewport : 1, clearColor : 1, polygonOffset : 1, depthFunc : 1
    };
    var proto = WebGL2RenderingContext.prototype;
    Object.getOwnPropertyNames(proto).forEach(function(k) {
        var d = Object.getOwnPropertyDescriptor(proto, k);
        if (!d || typeof d.value !== "function" || k === "constructor") return;
        var f = d.value;
        var c = wb.c;
        var kind = k.lastIndexOf("draw", 0) === 0 ? 0 : k.lastIndexOf("uniform", 0) === 0 ? 2 : state[k] ? 3 : -1;
        var tex = /^(texImage|texSubImage|compressedTex)/.test(k);
        gl[k] = function() {
            var a = arguments;
            c[1]++;
            if (kind >= 0) c[kind]++;
            if (k === "bufferData") {
                // (target, size, usage) only allocates; the data forms carry bytes.
                if (a.length >= 5) c[4] += a[4];
                else if (typeof a[1] !== "number" && a[1]) c[4] += a[1].byteLength;
            } else if (k === "bufferSubData") {
                c[4] += a.length >= 5 ? a[4] : (a[2] ? a[2].byteLength : 0);
            }
            if (tex) c[5]++;
            return f.apply(gl, a);
        };
    });
});

// Frame start: zero the counters, collect finished GPU queries and open
// one for this frame when measuring.
EM_JS(void, wb_begin_frame_js, (int measured), {
    var wb = Module["__wb"];
    if (!wb) return;
    for (var i = 0; i < 6; i++) wb.c[i] = 0;
    if (!wb.ext) return;
    var gl = wb.gl;
    while (wb.pending.length) {
        var q = wb.pending[0];
        if (!wb.raw.getQueryParameter(q, gl.QUERY_RESULT_AVAILABLE)) break;
        var ns = wb.raw.getQueryParameter(q, gl.QUERY_RESULT);
        var disjoint = wb.raw.getParameter(wb.ext.GPU_DISJOINT_EXT);
        wb.pending.shift();
        wb.free.push(q);
        if (!disjoint) wb.gpu.push(ns / 1e6);
    }
    if (measured && !wb.cur) {
        wb.cur = wb.free.pop() || wb.raw.createQuery();
        wb.raw.beginQuery(wb.ext.TIME_ELAPSED_EXT, wb.cur);
    }
});

// Before the swap: close this frame GPU query.
EM_JS(void, wb_end_frame_js, (), {
    var wb = Module["__wb"];
    if (!wb || !wb.cur) return;
    wb.raw.endQuery(wb.ext.TIME_ELAPSED_EXT);
    wb.pending.push(wb.cur);
    wb.cur = null;
});

EM_JS(double, wb_counter_js, (int i), {
    var wb = Module["__wb"];
    return wb && wb.counting ? wb.c[i] : -1;
});

EM_JS(int, wb_gpu_count_js, (), { return Module["__wb"] ? Module["__wb"].gpu.length : 0; });
EM_JS(double, wb_gpu_sample_js, (int i), { return Module["__wb"].gpu[i]; });
EM_JS(void, wb_gpu_clear_js, (), {
    if (Module["__wb"]) Module["__wb"].gpu = [];
});

EM_JS(int, wb_canvas_w_js, (), { return Module["canvas"] ? Module["canvas"].width : 0; });
EM_JS(int, wb_canvas_h_js, (), { return Module["canvas"] ? Module["canvas"].height : 0; });
EM_JS(double, wb_dpr_js, (), { return window.devicePixelRatio || 1; });
EM_JS(int, wb_cores_js, (), { return navigator.hardwareConcurrency || 0; });
EM_JS(int, wb_heap_mb_js, (), { return typeof wasmMemory !== "undefined" ? (wasmMemory.buffer.byteLength >>> 20) : 0; });

EM_JS(void, wb_publish_js, (const char* line), {
    window["webbenchResult"] = UTF8ToString(line);
    document.title = "webbench done";
});

static std::string webbenchQueryString() {
    char* q = wb_query_js();
    std::string s = q ? q : "";
    std::free(q);
    return s;
}
static void webbenchInstallJs(bool countCalls) {
    wb_install_js(countCalls ? 1 : 0);
}
static void webbenchJsBeginFrame(bool measured) {
    wb_begin_frame_js(measured ? 1 : 0);
}
static void webbenchJsEndFrame() {
    wb_end_frame_js();
}
static double webbenchJsCounter(int i) {
    return wb_counter_js(i);
}
static std::vector<double> webbenchJsGpuSamples() {
    std::vector<double> out;
    int n = wb_gpu_count_js();
    for (int i = 0; i < n; ++i) out.push_back(wb_gpu_sample_js(i));
    wb_gpu_clear_js();
    return out;
}
static std::string webbenchPageInfo() {
    char buf[128];
    std::snprintf(buf, sizeof buf, "platform=web canvas=%dx%d dpr=%.2f cores=%d heapMB=%d", wb_canvas_w_js(),
                  wb_canvas_h_js(), wb_dpr_js(), wb_cores_js(), wb_heap_mb_js());
    return buf;
}
static void webbenchPublish(const std::string& line) {
    wb_publish_js(line.c_str());
}
static int webbenchHeapMB() {
    return wb_heap_mb_js();
}
#else
static void webbenchInstallJs(bool) {}
static void webbenchJsBeginFrame(bool) {}
static void webbenchJsEndFrame() {}
static double webbenchJsCounter(int) {
    return -1;
}
static std::vector<double> webbenchJsGpuSamples() {
    return {};
}
static std::string webbenchPageInfo() {
    return "platform=desktop canvas=" + std::to_string(windowWidth) + "x" + std::to_string(windowHeight);
}
static void webbenchPublish(const std::string&) {}
static int webbenchHeapMB() {
    return static_cast<int>(sampleProcessRss() >> 20);
}
#endif

// --- Web bench harness: run control (staging, settle, measure, report) ---
struct WebBenchRun {
    enum class Phase { Off, Loading, Settle, Measure, Done };
    static constexpr int SETTLE_IDLE_FRAMES = 30;

    webbench::Options opt;
    Phase phase = Phase::Off;
    webbench::Recorder rec;
    webbench::Frame cur;
    bool frameMeasured = false, prevMeasured = false;
    double frameStart = 0, lapT = 0;
    double stageStart = 0, settleStart = 0, measureStart = 0, settledAfter = 0, loadSeconds = 0;
    int idleFrames = 0;
    bool timedOut = false;

    bool active() const { return phase != Phase::Off && phase != Phase::Done; }

    void beginFrame() {
        if (phase == Phase::Off) return;
        double t = benchNowMs();
        frameMeasured = phase == Phase::Measure && currentState == GameState::Playing;
        if (frameMeasured) {
            if (prevMeasured) rec.addInterval(t - frameStart);
            cur = {};
            g_frame.reset();
        }
        if (phase != Phase::Done) webbenchJsBeginFrame(frameMeasured);
        prevMeasured = frameMeasured;
        frameStart = t;
        lapT = t;
    }

    void lap(webbench::Section s) {
        if (!frameMeasured) return;
        double t = benchNowMs();
        cur.sec[static_cast<size_t>(s)] += t - lapT;
        lapT = t;
    }

    // After the swap + event poll: the frame is complete.
    void endFrame() {
        if (!frameMeasured) return;
        lap(webbench::Section::Swap);
        cur.busyMs = benchNowMs() - frameStart;
        const FrameAccum& f = g_frame;
        cur.chunkUpdateMs = f.chunkUpdateMs;
        cur.drainMs = f.drainMs;
        cur.cullMs = f.cullMs;
        cur.opaqueMs = f.opaquePassMs;
        cur.torchMs = f.torchPassMs;
        cur.liquidMs = f.liquidPassMs;
        cur.uploadMs = f.meshUploadMs;
        cur.syncMeshMs = f.meshBuildMs;
        cur.meshUploads = f.meshUploads;
        cur.syncMeshBuilds = f.meshBuilds;
        cur.chunksIntegrated = f.chunksIntegrated;
        cur.meshQueued = f.meshBuildsQueued;
        cur.uploadsDeferred = f.uploadsDeferred;
        cur.backlogBytes = static_cast<double>(f.uploadBacklogBytes);
        cur.budgetBytes = static_cast<double>(std::min(f.uploadBudgetBytes, MeshUploadBudget::HARD_BACKLOG_BYTES));
        cur.uploadBytes = static_cast<double>(f.meshUploadBytes);
        cur.chunkDrawCalls = f.opaqueDrawCalls + f.waterDrawCalls;
        cur.tris = f.opaqueTriangles + f.waterTriangles;
        cur.chunksRendered = f.chunksRendered;
        cur.glDraws = webbenchJsCounter(0);
        cur.glCalls = webbenchJsCounter(1);
        cur.glUniforms = webbenchJsCounter(2);
        cur.glState = webbenchJsCounter(3);
        cur.glBufferBytes = webbenchJsCounter(4);
        cur.glTexUploads = webbenchJsCounter(5);
        rec.addFrame(cur);
    }

    void pinCamera(double now) {
        if (!opt.hasPose) return;
        glm::vec3 eye = opt.eye;
        if (phase == Phase::Measure && opt.fly > 0.0f) {
            float yr = glm::radians(opt.yaw);
            eye += glm::vec3(std::cos(yr), 0.0f, std::sin(yr)) * opt.fly * static_cast<float>(now - measureStart);
        }
        player.getCamera().setWalkMode(false);
        player.getCamera().setPosition(eye);
        player.getCamera().resetMotion();
        player.setYawPitch(opt.yaw, opt.pitch);
    }

    double lastMemLog = 0;
    std::string settleMemory;

    // Streaming queues and memory: what the heap is made of right now.
    static std::string memoryLine() {
        ChunkManager& cm = *w->chunkManager;
        ChunkManager::StreamStats q = cm.streamStats();
        Chunk::MemBreakdown mb = cm.totalChunkBreakdown();
        auto mbStr = [](size_t b) { return std::to_string(static_cast<int>(b >> 20)); };
        return "chunks=" + std::to_string(cm.chunks.size()) + " pendingGen=" + std::to_string(q.pendingGen) +
               " genResults=" + std::to_string(q.genResults) + " meshRequests=" + std::to_string(q.meshRequests) +
               " meshResults=" + std::to_string(q.meshResults) + " pendingMeshes=" + std::to_string(q.pendingMeshes) +
               " inFlight=" + std::to_string(q.inFlight) +
               " backlogMB=" + mbStr(static_cast<size_t>(std::max(0LL, g_uploadBudget.backlog))) +
               " throttle=" + (g_uploadBudget.throttle ? "1" : "0") + " loadDone=" + (cm.initialLoadDone() ? "1" : "0") +
               " sectionsMB=" + mbStr(mb.sections) + " skyLightMB=" + mbStr(mb.skyLight) +
               " waterMB=" + mbStr(mb.waterLevels) + " meshCacheMB=" + mbStr(mb.meshCache) +
               " pendingMeshMB=" + mbStr(mb.pendingMesh) + " heapMB=" + std::to_string(webbenchHeapMB()) +
               " legacyUploads=" + (g_legacyMeshUploads ? "1" : "0");
    }

    std::string config(int rd) const {
        char buf[512];
        std::snprintf(buf, sizeof buf,
                      "seed=%u at=%.1f,%.1f,%.1f yaw=%.1f pitch=%.1f rd=%d fancy=%d greedy=%d cave=%d fly=%.1f "
                      "uncapped=%d glcount=%d loadMs=%.0f settled=%.1fs%s",
                      opt.seed, opt.eye.x, opt.eye.y, opt.eye.z, opt.yaw, opt.pitch, rd, g_fancyLeaves ? 1 : 0,
                      g_greedyMeshing ? 1 : 0, g_caveCulling ? 1 : 0, opt.fly, opt.uncapped ? 1 : 0,
                      opt.glCount ? 1 : 0, loadSeconds * 1000.0, settledAfter, timedOut ? "(timeout)" : "");
        return std::string(buf) + " " + webbenchPageInfo();
    }

    // Once per Playing frame, before the swap. Returns true when the run
    // just finished (desktop then closes the window).
    bool control(NetSession& net) {
        if (!active() || currentState != GameState::Playing || !w) return false;
        double now = benchNowMs() / 1000.0;
        if (phase == Phase::Loading) {
            phase = Phase::Settle;
            settleStart = now;
            double t = net.syncedTime(glfwGetTime());
            net.advanceClock(daycycle::secondsUntil(t, daycycle::NOON));
#ifdef __EMSCRIPTEN__
            if (opt.uncapped) emscripten_set_main_loop_timing(EM_TIMING_SETIMMEDIATE, 0);
#endif
            if (opt.benchSeconds <= 0.0) {
                pinCamera(now);
                phase = Phase::Done; // staged only: the camera is free from here
                std::cout << "[webbench] staged (no bench= given)" << std::endl;
                return false;
            }
        }
        if (phase == Phase::Settle) {
            if (now - lastMemLog >= 2.0) {
                lastMemLog = now;
                std::cout << "[webbench] loading t=" << static_cast<int>((now - stageStart) * 1000.0) << "ms "
                          << memoryLine() << std::endl;
            }
            pinCamera(now);
            // Off-screen dirty chunks are only rebuilt when they come into
            // view; queue them so streamingIdle() can settle (as --benchmark).
            w->chunkManager->settleDirtyMeshes();
            idleFrames = w->chunkManager->streamingIdle() ? idleFrames + 1 : 0;
            timedOut = now - settleStart >= opt.settleTimeout;
            if (idleFrames >= SETTLE_IDLE_FRAMES || timedOut) {
                settledAfter = now - settleStart;
                loadSeconds = now - stageStart;
                std::cout << "[webbench] settled after " << settledAfter << " s (load " << loadSeconds << " s), "
                          << w->chunkManager->chunks.size() << " chunks" << (timedOut ? " (timed out)" : "")
                          << "; measuring " << opt.benchSeconds << " s" << std::endl;
                settleMemory = memoryLine();
                std::cout << "[webbench] at settle " << settleMemory << std::endl;
                phase = Phase::Measure;
                measureStart = now;
                rec.clear();
            }
            return false;
        }
        // Measure
        pinCamera(now);
        if (now - measureStart < opt.benchSeconds) return false;
        webbenchJsEndFrame();
        rec.gpuMs = webbenchJsGpuSamples();
        std::string line = rec.summary(opt.label, now - measureStart, (int)w->chunkManager->chunks.size(),
                                       config(w->chunkManager->getRenderDistance()) + " settle.{" + settleMemory +
                                           "} end.{" + memoryLine() + "}");
        std::cout << line << std::endl;
        webbenchPublish(line);
        phase = Phase::Done;
        frameMeasured = false;
        return true;
    }
};
static WebBenchRun g_webbench;

int main(int argc, char* argv[]) {
    std::string webbenchQuery; // web: the page's ?query; desktop: --webbench "<query>"
#ifdef __EMSCRIPTEN__
    (void)argc;
    (void)argv;
    webbenchQuery = webbenchQueryString();
#else
    bool benchmarkMode = false;
    bool headlessMode = false;
    bool stressWater = false;
    bool benchMobs = false; // --bench-mobs: spawn pigs along the measured path
    unsigned int worldSeed = 0;
    int benchMeasureFrames = 600; // --bench-frames N: longer samples at high fps
    // Benchmarks pin the mesher options instead of reading settings.txt, so
    // runs are reproducible; defaults match a fresh install.
    bool benchGreedy = GameSettings{}.greedyMeshing;
    bool benchFancyLeaves = GameSettings{}.fancyLeaves;
    std::string benchLabel = "benchmark"; // first non-flag argument
    bool benchLabelSet = false;
    std::string benchConfig; // recorded in the results so runs are self-describing
    ScreenshotOptions shot;  // --screenshot DIR: capture frames of a staged scene, then exit
    // Parse the integer value following option argv[i]; false (with a
    // message) when it's missing, malformed or outside [lo, hi].
    auto intArg = [&](int& i, long long lo, long long hi, long long& out) {
        std::string name = argv[i];
        if (i + 1 >= argc) {
            std::cerr << name << " needs a value\n";
            return false;
        }
        std::string val = argv[++i];
        try {
            size_t used = 0;
            out = std::stoll(val, &used);
            if (used == val.size() && out >= lo && out <= hi) return true;
        } catch (const std::exception&) {
        }
        std::cerr << name << ": expected an integer in [" << lo << ", " << hi << "], got '" << val << "'\n";
        return false;
    };
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        long long v = 0;
        if (arg == "--benchmark")
            benchmarkMode = true;
        else if (arg == "--headless")
            headlessMode = true;
        else if (arg == "--stress-water")
            stressWater = true;
        else if (arg == "--bench-mobs")
            benchMobs = true;
        else if (arg == "--seed") {
            if (!intArg(i, 0, UINT_MAX, v)) return 1;
            worldSeed = static_cast<unsigned int>(v);
        } else if (arg == "--bench-frames") {
            if (!intArg(i, 1, 10'000'000, v)) return 1;
            benchMeasureFrames = static_cast<int>(v);
        } else if (arg == "--greedy") {
            if (!intArg(i, 0, 1, v)) return 1;
            benchGreedy = v != 0;
        } else if (arg == "--screenshot" || arg == "--shot-at" || arg == "--shot-time" || arg == "--shot-frames" ||
                   arg == "--shot-item") {
            if (i + 1 >= argc || !shot.parse(arg, argv[i + 1])) {
                std::cerr << arg << ": bad or missing value (see screenshot_options.h)\n";
                return 1;
            }
            ++i;
        } else if (arg == "--webbench") {
            if (i + 1 >= argc) {
                std::cerr << "--webbench needs a query string, e.g. \"seed=42&at=0,100,0&bench=10\"\n";
                return 1;
            }
            webbenchQuery = argv[++i];
        } else if (arg == "--fancy-leaves") {
            if (!intArg(i, 0, 1, v)) return 1;
            benchFancyLeaves = v != 0;
        } else if (!arg.empty() && arg[0] != '-' && !benchLabelSet) {
            benchLabel = arg;
            benchLabelSet = true;
        }
    }
#endif
    if (!glfwInit()) {
        std::cout << "Failed to initialize GLFW" << std::endl;
        return -1;
    }
    std::cout << "GLFW successfully initialized" << std::endl;

#ifdef __EMSCRIPTEN__
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    glfwWindowHint(GLFW_CLIENT_API, GLFW_OPENGL_ES_API);
    std::cout << "Using WebGL 2.0 (OpenGL ES 3.0)" << std::endl;
#else
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#ifdef __APPLE__
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
#endif
    std::cout << "Using OpenGL 3.3 Core Profile" << std::endl;
#endif

    g_window = glfwCreateWindow(WINDOW_WIDTH, WINDOW_HEIGHT, "POGL", nullptr, nullptr);
    GLFWwindow* window = g_window;
    if (window == nullptr) {
        std::cout << "Failed to create window" << std::endl;
        glfwTerminate();
        return -1;
    }
    std::cout << "Window successfully created" << std::endl;
    glfwMakeContextCurrent(window);

#ifndef __EMSCRIPTEN__
#ifdef _WIN32
    // Register a stable AppUserModelID so the Windows shell treats this as
    // a distinct app (otherwise the taskbar button groups under a generic
    // "unassigned" owner that ignores the per-window icon). Resolved
    // dynamically because mingw-w64's shobjidl.h doesn't always
    // forward-declare it.
    {
        static constexpr PCWSTR APP_USER_MODEL_ID = L"TALLEC.Minecraft.POGL";
        using SetAppIDFn = HRESULT(WINAPI*)(PCWSTR);
        // shell32 is always loaded — use GetModuleHandle so we don't bump
        // the DLL refcount and need a matching FreeLibrary.
        if (HMODULE shell32 = GetModuleHandleW(L"shell32.dll")) {
            FARPROC raw = GetProcAddress(shell32, "SetCurrentProcessExplicitAppUserModelID");
            auto setAppID = reinterpret_cast<SetAppIDFn>(reinterpret_cast<void*>(raw));
            if (setAppID) setAppID(APP_USER_MODEL_ID);
        }
    }
#endif
    {
        static constexpr const char* ICON_PATHS[] = {
            "assets/minecraft_icon_16.png",
            "assets/minecraft_icon_32.png",
            "assets/minecraft_icon_48.png",
            "assets/minecraft_icon_64.png",
        };
        constexpr int ICON_COUNT = sizeof(ICON_PATHS) / sizeof(ICON_PATHS[0]);
        GLFWimage images[ICON_COUNT];
        unsigned char* pixels[ICON_COUNT] = {};
        int count = 0;
        for (int i = 0; i < ICON_COUNT; ++i) {
            int iw, ih, ichan;
            pixels[i] = stbi_load(ICON_PATHS[i], &iw, &ih, &ichan, 4);
            if (!pixels[i]) continue;
            images[count].width = iw;
            images[count].height = ih;
            images[count].pixels = pixels[i];
            ++count;
        }
        if (count > 0) glfwSetWindowIcon(window, count, images);
        for (auto* p : pixels)
            if (p) stbi_image_free(p);
        // GLFW issue #2753: Windows drops the taskbar icon update if
        // glfwPollEvents isn't called within ~500 ms of setWindowIcon,
        // and our init easily exceeds that. Pump once here.
        glfwPollEvents();
    }
#endif

#ifndef __EMSCRIPTEN__
    if (!gladLoadGLLoader((GLADloadproc)glfwGetProcAddress)) {
        std::cout << "Failed to initialize GLAD" << std::endl;
        glfwTerminate();
        return -1;
    }
    std::cout << "Glad successfully loaded" << std::endl;
#endif

    glfwSetFramebufferSizeCallback(window, framebuffer_size_callback);

    // Start with cursor visible for main menu
    glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_NORMAL);
    glfwSetCursorPos(window, static_cast<double>(WINDOW_WIDTH) / 2.0, static_cast<double>(WINDOW_HEIGHT) / 2.0);

    glfwSetCursorPosCallback(window, cursorPositionCallback);
    glfwSetScrollCallback(window, scrollCallback);
    glfwSetCharCallback(window, charCallback);
    glfwSetKeyCallback(window, keyCallback);

    // Load settings and apply them so the resolution preset + vsync are
    // honoured from the very first frame (otherwise "Auto" on web stays
    // at the default canvas size until the user opens the Settings menu).
    gameSettings.load(SETTINGS_PATH);
    applySettings();

#ifndef __EMSCRIPTEN__
    // Headless mode: create an FBO so rendering goes to an offscreen buffer
    // instead of through the WSL2/D3D12 presentation pipeline.
    GLuint headlessFBO = 0, headlessColor = 0, headlessDepth = 0;
    if (headlessMode) {
        glfwHideWindow(window);
        glGenFramebuffers(1, &headlessFBO);
        glBindFramebuffer(GL_FRAMEBUFFER, headlessFBO);

        glGenTextures(1, &headlessColor);
        glBindTexture(GL_TEXTURE_2D, headlessColor);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, WINDOW_WIDTH, WINDOW_HEIGHT, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, headlessColor, 0);

        glGenRenderbuffers(1, &headlessDepth);
        glBindRenderbuffer(GL_RENDERBUFFER, headlessDepth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, WINDOW_WIDTH, WINDOW_HEIGHT);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, headlessDepth);

        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            std::cout << "WARNING: Headless FBO incomplete!" << std::endl;
    }
#endif

    glEnable(GL_DEPTH_TEST);

    int nrAttributes;
    glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &nrAttributes);
    std::cout << "Maximum number of vertex attributes supported: " << nrAttributes << std::endl;

    TextureArray::initialize();
    TextureArray::initLayerTextures();
    BiomeTintMap::init();

    // Initialize UI
    // static storage on Emscripten (main never returns), auto on desktop
#ifdef __EMSCRIPTEN__
    static
#endif
        UIRenderer uiRendererObj;
    uiRendererObj.init();
    g_uiRenderer = &uiRendererObj;
#ifdef __EMSCRIPTEN__
    static
#endif
        Menu menuObj;
    menuObj.init();
#ifndef __EMSCRIPTEN__
    if (benchmarkMode) menuObj.muteAll();
#endif
    g_menu = &menuObj;

#ifdef __EMSCRIPTEN__
    static
#endif
        ChatOverlay chatObj;
    g_chat = &chatObj;
#ifdef __EMSCRIPTEN__
    static
#endif
        ChatHistory chatHistory(CHAT_HISTORY_PATH);
    chatHistory.load();
    chatObj.setHistory(&chatHistory);

    loadSoundsWhenReady();
    menuObj.startMenuMusic();

    {
#ifdef __EMSCRIPTEN__
        static
#endif
            Shader shaderProgram("assets/Shaders/vert.shd", "assets/Shaders/frag.shd");
        g_shader = &shaderProgram;
        shaderProgram.use();
        shaderProgram.setInt("grassTintMap", BiomeTintMap::GRASS_UNIT);
        shaderProgram.setInt("foliageTintMap", BiomeTintMap::FOLIAGE_UNIT);
#ifdef __EMSCRIPTEN__
        static
#endif
            Shader billboardShader("assets/Shaders/billboard_vert.shd", "assets/Shaders/billboard_frag.shd");
        // World / WorldSave are optional so we can tear down one world and
        // load another mid-run (when the user picks or creates a world in
        // the singleplayer menu). Static on Emscripten since main() never
        // returns; plain auto on desktop.
        WorldSave::mountPersistentStorage();
#ifdef __EMSCRIPTEN__
        static
#endif
            std::optional<WorldSave> worldSave;
#ifdef __EMSCRIPTEN__
        static
#endif
            std::optional<World> world;
#ifndef __EMSCRIPTEN__
        bool skipPlayerRestore = benchmarkMode;
#else
        bool skipPlayerRestore = false;
#endif


        auto captureCurrentPlayer = [&]() {
            PlayerSaveData pd;
            pd.position = player.getPosition();
            pd.yaw = player.getYaw();
            pd.pitch = player.getPitch();
            pd.walkMode = player.isWalkMode();
            pd.inventory = player.getInventory();
            pd.selectedSlot = player.getSelectedSlot();
            pd.gameMode = player.getGameMode();
            pd.health = player.getHealth().health;
            pd.food = player.getHunger().food;
            pd.saturation = player.getHunger().saturation;
            return pd;
        };

        auto saveCurrentWorld = [&]() -> bool {
            if (!world || !worldSave) return false;
            world->chunkManager->saveAllModifiedChunks();
            worldSave->saveLevelData(world->getSeed(), captureCurrentPlayer());
            WorldSave::syncToDisk();
            return true;
        };

        // Cloud pattern texture. Regenerated each world switch so the cloud
        // layout tracks the world's seed (pre-refactor behavior). VAO setup
        // happens later; the texture object is created lazily on first use.
        constexpr int CLOUD_GRID = 128;
        constexpr int CLOUD_BLOCK = 12;
        constexpr float CLOUD_DEPTH = 4.0f;
        constexpr float CLOUD_EXTENT = 2000.0f;
        GLuint cloudPatternTex = 0;
        // clouds.bin format: 4-byte magic 'CLDP' | 1-byte version | 2048 bytes
        // packed bitmask (128 × 128 bits, LSB = cloud-present). Unpacks back
        // to RGBA at upload time since the shader expects an alpha texture —
        // the packed form is just for on-disk compactness (2053 B vs 64 KB).
        constexpr uint32_t CLOUD_MAGIC = 0x50444C43;
        constexpr uint8_t CLOUD_VERSION = 1;
        constexpr size_t CLOUD_BITS = static_cast<size_t>(CLOUD_GRID) * CLOUD_GRID;
        constexpr size_t CLOUD_PACKED_BYTES = (CLOUD_BITS + 7) / 8;

        auto uploadCloudBits = [&](const std::vector<uint8_t>& packed) {
            std::vector<uint8_t> pixels(CLOUD_BITS * 4);
            for (size_t i = 0; i < CLOUD_BITS; ++i) {
                bool cloud = (packed[i >> 3] >> (i & 7)) & 1;
                pixels[i * 4 + 0] = 255;
                pixels[i * 4 + 1] = 255;
                pixels[i * 4 + 2] = 255;
                pixels[i * 4 + 3] = cloud ? 255 : 0;
            }
            if (!cloudPatternTex) glGenTextures(1, &cloudPatternTex);
            glBindTexture(GL_TEXTURE_2D, cloudPatternTex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, CLOUD_GRID, CLOUD_GRID, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                         pixels.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        };
        auto bakeCloudBits = [&](unsigned int seed) {
            TerrainGenerator cloudNoise(seed, 0.1f, 0, 10);
            std::vector<uint8_t> packed(CLOUD_PACKED_BYTES, 0);
            for (int gx = 0; gx < CLOUD_GRID; gx++) {
                for (int gz = 0; gz < CLOUD_GRID; gz++) {
                    if (cloudNoise.getNoise(gx, gz) >= 0.65f) {
                        size_t bit = static_cast<size_t>(gz) * CLOUD_GRID + gx;
                        packed[bit >> 3] |= static_cast<uint8_t>(1u << (bit & 7));
                    }
                }
            }
            return packed;
        };
        // Load packed cloud bits from saves/<folder>/clouds.bin if present,
        // else bake from the world's seed and persist so the next load is a
        // straight file read. Files from previous RGBA-blob format lack the
        // CLDP magic and get silently re-baked into the new format.
        auto loadOrBakeCloudPattern = [&](const std::string& folder, unsigned int seed) {
            std::string path = "saves/" + folder + "/clouds.bin";
            std::vector<uint8_t> packed;
            {
                std::ifstream in(path, std::ios::binary);
                if (in) {
                    uint32_t magic = 0;
                    uint8_t version = 0;
                    in.read(reinterpret_cast<char*>(&magic), sizeof(magic));
                    in.read(reinterpret_cast<char*>(&version), sizeof(version));
                    if (magic == CLOUD_MAGIC && version == CLOUD_VERSION) {
                        packed.resize(CLOUD_PACKED_BYTES);
                        in.read(reinterpret_cast<char*>(packed.data()), CLOUD_PACKED_BYTES);
                        if (in.gcount() != static_cast<std::streamsize>(CLOUD_PACKED_BYTES)) packed.clear();
                    }
                }
            }
            if (packed.empty()) {
                packed = bakeCloudBits(seed);
                std::ofstream out(path, std::ios::binary | std::ios::trunc);
                if (out) {
                    uint32_t magic = CLOUD_MAGIC;
                    uint8_t version = CLOUD_VERSION;
                    out.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
                    out.write(reinterpret_cast<const char*>(&version), sizeof(version));
                    out.write(reinterpret_cast<const char*>(packed.data()), CLOUD_PACKED_BYTES);
                }
            }
            uploadCloudBits(packed);
        };

        // Load (or create) the world at saves/<folder>. `seedOverride` forces
        // a specific seed (new-world creation or --seed) and `modeOverride`
        // the game mode (new-world creation); otherwise level.dat wins when
        // present.
        auto switchToWorld = [&](const std::string& folder, std::optional<unsigned int> seedOverride,
                                 const std::string& displayName, std::optional<GameMode> modeOverride = std::nullopt) {
            saveCurrentWorld();
            world.reset();
            worldSave.reset();
            w = nullptr;

            std::filesystem::create_directories("saves/" + folder + "/chunks");
            worldSave.emplace("saves/" + folder);

            unsigned int seed = seedOverride.value_or(0);
            PlayerSaveData loaded;
            bool hadSave = worldSave->loadLevelData(seed, loaded);
            if (seedOverride.has_value()) seed = *seedOverride;  // creation overrides stored seed
            if (modeOverride.has_value()) loaded.gameMode = *modeOverride;
            if (!displayName.empty()) worldSave->setDisplayName(displayName);

            std::cout << "World: " << folder << "  seed: " << seed << std::endl;
            loadOrBakeCloudPattern(folder, seed);
            world.emplace(seed);
            world->chunkManager->setWorldSave(&*worldSave);
            if (g_soundsLoaded) loadWorldSounds(*world, menuObj.getAudioEngine());
            // Dropped items the local player can reach go into their
            // inventory (Minecraft: the 0.6×1.8 hitbox grown by 1 block
            // sideways and 0.5 up and down).
            world->entityManager->setPickupHandler([](const ItemEntity& item) -> int {
                if (player.isDead()) return 0;
                glm::vec3 feet = player.getFeetPosition();
                float dx = item.pos.x - feet.x, dz = item.pos.z - feet.z;
                if (std::max(std::abs(dx), std::abs(dz)) > 0.3f + 1.0f + ItemEntity::HALF_WIDTH) return 0;
                if (item.pos.y + ItemEntity::HEIGHT < feet.y - 0.5f || item.pos.y > feet.y + 1.8f + 0.5f) return 0;
                int taken = item.count - player.getInventory().add(item.id, item.count);
                if (taken > 0) player.playPickupSound();
                return taken;
            });
            world->mobManager->setDamagePlayerCallback(
                [](float amount, glm::vec3 from) { player.hurt(amount, from); });
            world->chunkManager->setRenderDistance(gameSettings.renderDistance);
            w = &*world;

            g_placeAtSpawn = false;
            if (hadSave && !skipPlayerRestore) {
                player.getCamera().setPosition(loaded.position);
                player.setYawPitch(loaded.yaw, loaded.pitch);
                player.getCamera().setWalkMode(loaded.walkMode);
                player.setSelectedSlot(loaded.selectedSlot);
            } else {
                player.getCamera().setPosition(glm::vec3(15, 90, 15));
                player.setYawPitch(-90.0f, 0.0f);
                player.getCamera().setWalkMode(false);
                g_placeAtSpawn = !skipPlayerRestore;
            }
            // A new Survival world starts with nothing; otherwise the saved
            // inventory (or the creative default for a new Creative world).
            if (!hadSave && loaded.gameMode == GameMode::Survival) loaded.inventory.clear();
            player.getInventory() = loaded.inventory;
            // After the walk-mode restore: Survival forces walking.
            player.setGameMode(loaded.gameMode);
            // Fresh motion for every world entered, then the saved vitals.
            player.respawn(player.getPosition());
            if (hadSave && !skipPlayerRestore) player.setVitals(loaded.health, loaded.food, loaded.saturation);

            // Persist so the new world shows up in listWorlds() immediately.
            // The player position has been restored to the saved (x, y, z,
            // yaw, pitch) but chunks are still streaming — the Loading state
            // pumps chunks and renders a progress bar before Playing starts.
            worldSave->saveLevelData(seed, captureCurrentPlayer());
            WorldSave::syncToDisk();
        };

        // Benchmark runs without showing a menu — load the world up front.
        // Interactive runs defer world loading until the user picks / creates
        // one in the Singleplayer menu.
#ifndef __EMSCRIPTEN__
        if (benchmarkMode) {
            // Hermetic benchmark world: wiped and regenerated from a fixed
            // seed every run (override with --seed), so results compare
            // across runs and machines and user saves are never touched.
            constexpr unsigned int BENCHMARK_DEFAULT_SEED = 42;
            std::error_code ec;
            std::filesystem::remove_all("saves/_benchmark", ec);
            unsigned int benchSeed = (worldSeed != 0) ? worldSeed : BENCHMARK_DEFAULT_SEED;
            // Pin mesher options (--greedy / --fancy-leaves) before any
            // chunk meshes, overriding what applySettings read from the
            // user's settings.txt.
            g_greedyMeshing = benchGreedy;
            g_fancyLeaves = benchFancyLeaves;
            switchToWorld("_benchmark", benchSeed, "_benchmark");
            // Keep runs comparable: no natural spawning (--bench-mobs adds a
            // fixed set instead).
            w->mobManager->setSpawningEnabled(false);
            benchConfig = "seed=" + std::to_string(benchSeed) + " greedy=" + (benchGreedy ? "1" : "0") +
                          " fancyLeaves=" + (benchFancyLeaves ? "1" : "0") +
                          " caveCulling=" + (gameSettings.caveCulling ? "1" : "0") +
                          " renderDistance=" + std::to_string(gameSettings.renderDistance) +
                          " benchMobs=" + (benchMobs ? "1" : "0");
        }
        if (shot.enabled()) {
            // Throwaway Creative world from the seed (--seed), like the
            // benchmark's: user saves are never touched.
            std::error_code ec;
            std::filesystem::remove_all("saves/_screenshot", ec);
            std::filesystem::create_directories(shot.dir, ec);
            switchToWorld("_screenshot", worldSeed != 0 ? worldSeed : 42u, "_screenshot", GameMode::Creative);
            w->mobManager->setSpawningEnabled(false);
            menuObj.muteAll();
            if (shot.hasPose) {
                player.getCamera().setPosition(shot.eye);
                player.setYawPitch(shot.yaw, shot.pitch);
            }
            glm::vec3 p = player.getPosition();
            g_loadingSpawnCx = (int)std::floor(p.x / (float)CHUNK_SIZE);
            g_loadingSpawnCz = (int)std::floor(p.z / (float)CHUNK_SIZE);
            g_loadingStartTime = glfwGetTime();
            g_loadingWorldName = "_screenshot";
            currentState = GameState::Loading;
        }
#endif
        // Web bench harness (web_bench.h): skip the menus into a throwaway
        // Creative world staged from the URL query.
        if (!webbenchQuery.empty()) {
            std::string err;
            if (!webbench::parseQuery(webbenchQuery, g_webbench.opt, err))
                std::cout << "[webbench] ignoring query: " << err << std::endl;
            else if (g_webbench.opt.enabled) {
                webbench::Options& o = g_webbench.opt;
                // Nothing this session writes reaches IndexedDB: the bench
                // world never shows up in the world list.
                WorldSave::persistenceEnabled = false;
                std::error_code ec;
                std::filesystem::remove_all("saves/_webbench", ec);
                if (o.renderDistance > 0) gameSettings.renderDistance = o.renderDistance;
                if (o.fancyLeaves >= 0) gameSettings.fancyLeaves = o.fancyLeaves != 0;
                if (o.greedy >= 0) gameSettings.greedyMeshing = o.greedy != 0;
                if (o.caveCulling >= 0) gameSettings.caveCulling = o.caveCulling != 0;
                if (o.legacyUploads >= 0) g_legacyMeshUploads = o.legacyUploads != 0;
                applySettings();
                switchToWorld("_webbench", o.seed, "_webbench", GameMode::Creative);
                w->mobManager->setSpawningEnabled(false);
                if (o.mute) menuObj.muteAll();
                if (o.hasPose) {
                    g_placeAtSpawn = false;
                    player.getCamera().setPosition(o.eye);
                    player.setYawPitch(o.yaw, o.pitch);
                }
                glm::vec3 p = player.getPosition();
                g_loadingSpawnCx = (int)std::floor(p.x / (float)CHUNK_SIZE);
                g_loadingSpawnCz = (int)std::floor(p.z / (float)CHUNK_SIZE);
                g_loadingStartTime = glfwGetTime();
                g_loadingWorldName = "_webbench";
                currentState = GameState::Loading;
                g_webbench.phase = WebBenchRun::Phase::Loading;
                g_webbench.stageStart = benchNowMs() / 1000.0;
                webbenchInstallJs(o.glCount);
                std::cout << "[webbench] staging seed=" << o.seed << " bench=" << o.benchSeconds << " s" << std::endl;
            }
        }

        EntityCubeRenderer entityCubes;
        TorchModel torchModel;
        PlayerRenderer playerRenderer;
        // GL state for entityCubes, torchModel + particles is created lazily on first render.

#ifdef __EMSCRIPTEN__
        static
#endif
            NetSession netSession;
        player.setNetSession(&netSession);
        netSession.setOnChat([](uint32_t peerId, const std::string& text) {
            if (g_chat) g_chat->pushRemoteMessage(peerId, text);
        });
        // PvP: the attacker's client decided the hit; apply it like a mob hit
        // (hearts, i-frames, red flash, knockback away from the attacker).
        // The session is polled while paused too, so pausing doesn't
        // protect you, as in Minecraft multiplayer.
        netSession.setOnHit(
            [](uint32_t /*attackerId*/, float damage, glm::vec3 fromPos) { player.hurt(damage, fromPos); });

#ifdef __EMSCRIPTEN__
        static
#endif
            ChatCommands chatCommands;
        chatCommands.add("time", "<day|night>", "Jump to midday or midnight (also: noon, midnight)",
                         [session = &netSession](const ChatCommands::Args& args, ChatCommands::Reply& out) {
                             std::string arg = args.empty() ? "" : args.back(); // "/time set day" works too
                             double target = 0.0;
                             if (arg == "day" || arg == "noon" || arg == "midday") {
                                 target = daycycle::NOON;
                             } else if (arg == "night" || arg == "midnight") {
                                 target = daycycle::MIDNIGHT;
                             } else {
                                 out.emplace_back("Usage: /time <day|night>");
                                 return;
                             }
                             if (session->role() == NetRole::Client) {
                                 out.emplace_back("Only the host can change the time.");
                                 return;
                             }
                             if (!doDaylightCycle) {
                                 out.emplace_back("The daylight cycle is disabled.");
                                 return;
                             }
                             double now = session->syncedTime(glfwGetTime());
                             session->advanceClock(daycycle::secondsUntil(now, target));
                             out.emplace_back(target == daycycle::NOON ? "Time set to midday."
                                                                       : "Time set to midnight.");
                         });
        chatCommands.add("cowrain", "[on|off]", "Toggle raining creeper cows that explode on impact",
                         [](const ChatCommands::Args& args, ChatCommands::Reply& out) {
                             if (!w || !w->mobManager) {
                                 out.emplace_back("No world loaded.");
                                 return;
                             }
                             bool on = false;
                             if (!ChatCommands::parseToggle(args.empty() ? "" : args[0],
                                                            w->mobManager->cowRainEnabled(), on)) {
                                 out.emplace_back("Usage: /cowrain [on|off]");
                                 return;
                             }
                             w->mobManager->setCowRain(on);
                             out.emplace_back(on ? "Cow rain: ON. Look up." : "Cow rain: off.");
                         });
        chatCommands.add("wireframe", "[on|off]", "Toggle wireframe rendering (same as X)",
                         [](const ChatCommands::Args& args, ChatCommands::Reply& out) {
#ifdef __EMSCRIPTEN__
                             (void)args;
                             out.emplace_back("Wireframe isn't available in the browser.");
#else
                             bool on = false;
                             if (!ChatCommands::parseToggle(args.empty() ? "" : args[0], wireframeMode, on)) {
                                 out.emplace_back("Usage: /wireframe [on|off]");
                                 return;
                             }
                             setWireframe(on);
                             out.emplace_back(on ? "Wireframe: on." : "Wireframe: off.");
#endif
                         });
        // Bedrock's coordinate toggle. Only this one rule exists for now.
        chatCommands.add(
            "gamerule", "showcoordinates [true|false]", "Show your position in the top-left corner",
            [](const ChatCommands::Args& args, ChatCommands::Reply& out) {
                if (args.empty() || (args[0] != "showcoordinates" && args[0] != "showCoordinates")) {
                    out.emplace_back("Usage: /gamerule showcoordinates [true|false]");
                    return;
                }
                if (args.size() == 1) {
                    out.emplace_back(std::string("showcoordinates = ") + (showCoordinates ? "true" : "false"));
                    return;
                }
                bool on = false;
                if (!ChatCommands::parseToggle(args[1], showCoordinates, on)) {
                    out.emplace_back("Usage: /gamerule showcoordinates [true|false]");
                    return;
                }
                showCoordinates = on;
                out.emplace_back(std::string("Game rule showcoordinates set to ") + (on ? "true" : "false"));
            });

        chatCommands.add("gamemode", "<survival|creative>", "Switch between survival and creative",
                         [](const ChatCommands::Args& args, ChatCommands::Reply& out) {
                             std::optional<GameMode> mode = args.empty() ? std::nullopt : parseGameMode(args[0]);
                             if (!mode) {
                                 out.emplace_back("Usage: /gamemode <survival|creative>");
                                 return;
                             }
                             player.setGameMode(*mode);
                             out.emplace_back(std::string("Set own game mode to ") + gameModeName(*mode));
                         });

        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        glFrontFace(GL_CW);

        // Sun billboard quad
        glGenVertexArrays(1, &sunVAO);
        glGenBuffers(1, &sunVBO);
        glGenBuffers(1, &sunEBO);
        unsigned int sunIdx[] = {0, 1, 2, 2, 3, 0};
        glBindVertexArray(sunVAO);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, sunEBO);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(sunIdx), sunIdx, GL_STATIC_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, sunVBO);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(4 * 10) * sizeof(float), nullptr, GL_DYNAMIC_DRAW);
        constexpr int SUN_STRIDE = 10 * sizeof(float);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, SUN_STRIDE, nullptr);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, SUN_STRIDE, (void*)(3 * sizeof(float)));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, SUN_STRIDE, (void*)(5 * sizeof(float)));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, SUN_STRIDE, (void*)(8 * sizeof(float)));
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, SUN_STRIDE, (void*)(9 * sizeof(float)));
        glEnableVertexAttribArray(4);
        glBindVertexArray(0);

        // Cloud shader + VAOs. The pattern texture itself is generated per-world
        // by regenerateCloudPattern (above) so cloud layout tracks the world seed.
#ifdef __EMSCRIPTEN__
        static
#endif
            Shader cloudShader("assets/Shaders/cloud_vert.shd", "assets/Shaders/cloud_frag.shd");
        {
            // Cloud quad VAO: just 4 vertices, reused for all 6 faces
            float quadVerts[] = {
                -CLOUD_EXTENT, 0, -CLOUD_EXTENT, -CLOUD_EXTENT, 0, CLOUD_EXTENT,
                CLOUD_EXTENT,  0, CLOUD_EXTENT,  CLOUD_EXTENT,  0, -CLOUD_EXTENT,
            };
            unsigned int quadIdx[] = {0, 1, 2, 2, 3, 0};
            glGenVertexArrays(1, &cloudVAO);
            glGenBuffers(1, &cloudVBO);
            glGenBuffers(1, &cloudEBO);
            glBindVertexArray(cloudVAO);
            glBindBuffer(GL_ARRAY_BUFFER, cloudVBO);
            glBufferData(GL_ARRAY_BUFFER, sizeof(quadVerts), quadVerts, GL_STATIC_DRAW);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, cloudEBO);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(quadIdx), quadIdx, GL_STATIC_DRAW);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
            glEnableVertexAttribArray(0);
            glBindVertexArray(0);

            // Wall quad: vertical, in XY plane at Z=0
            float wallVerts[] = {
                -CLOUD_EXTENT, 0, 0, CLOUD_EXTENT, 0, 0, CLOUD_EXTENT, CLOUD_DEPTH, 0, -CLOUD_EXTENT, CLOUD_DEPTH, 0,
            };
            glGenVertexArrays(1, &cloudWallVAO);
            glGenBuffers(1, &cloudWallVBO);
            glGenBuffers(1, &cloudWallEBO);
            glBindVertexArray(cloudWallVAO);
            glBindBuffer(GL_ARRAY_BUFFER, cloudWallVBO);
            glBufferData(GL_ARRAY_BUFFER, sizeof(wallVerts), wallVerts, GL_STATIC_DRAW);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, cloudWallEBO);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(quadIdx), quadIdx, GL_STATIC_DRAW);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
            glEnableVertexAttribArray(0);
            glBindVertexArray(0);
        }

        // Wireframe highlight cube (12 edges = 24 line vertices); also holds
        // the crack overlay (6 faces = 36 triangle vertices).
        glGenVertexArrays(1, &highlightVAO);
        glGenBuffers(1, &highlightVBO);
        glBindVertexArray(highlightVAO);
        glBindBuffer(GL_ARRAY_BUFFER, highlightVBO);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(36 * 10) * sizeof(float), nullptr, GL_DYNAMIC_DRAW);
        constexpr int HL_STRIDE = 10 * sizeof(float);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, HL_STRIDE, nullptr);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, HL_STRIDE, (void*)(3 * sizeof(float)));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, HL_STRIDE, (void*)(5 * sizeof(float)));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, HL_STRIDE, (void*)(8 * sizeof(float)));
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, HL_STRIDE, (void*)(9 * sizeof(float)));
        glEnableVertexAttribArray(4);
        glBindVertexArray(0);

        // First-person arm mesh (a simple box)
        {
            glGenVertexArrays(1, &armVAO);
            glGenBuffers(1, &armVBO);
            glGenBuffers(1, &armEBO);

            float sl = (float)TextureArray::SKIN_LAYER;
            // Box: 0.3 wide, 0.8 tall, 0.3 deep — positioned in view space
            float w = 0.15f, h = 0.4f, d = 0.15f;
            // 8 corners, 6 faces × 4 verts = 24 verts
            // Each vert: pos(3) + uv(2) + normal(3) + layer(1) + ao(1) = 10
            float verts[] = {
                // Front face (+Z)
                -w,
                -h,
                d,
                0,
                0,
                0,
                0,
                1,
                sl,
                1,
                -w,
                h,
                d,
                0,
                1,
                0,
                0,
                1,
                sl,
                1,
                w,
                h,
                d,
                1,
                1,
                0,
                0,
                1,
                sl,
                1,
                w,
                -h,
                d,
                1,
                0,
                0,
                0,
                1,
                sl,
                1,
                // Back face (-Z)
                w,
                -h,
                -d,
                0,
                0,
                0,
                0,
                -1,
                sl,
                1,
                w,
                h,
                -d,
                0,
                1,
                0,
                0,
                -1,
                sl,
                1,
                -w,
                h,
                -d,
                1,
                1,
                0,
                0,
                -1,
                sl,
                1,
                -w,
                -h,
                -d,
                1,
                0,
                0,
                0,
                -1,
                sl,
                1,
                // Left (-X)
                -w,
                -h,
                -d,
                0,
                0,
                -1,
                0,
                0,
                sl,
                1,
                -w,
                h,
                -d,
                0,
                1,
                -1,
                0,
                0,
                sl,
                1,
                -w,
                h,
                d,
                1,
                1,
                -1,
                0,
                0,
                sl,
                1,
                -w,
                -h,
                d,
                1,
                0,
                -1,
                0,
                0,
                sl,
                1,
                // Right (+X)
                w,
                -h,
                d,
                0,
                0,
                1,
                0,
                0,
                sl,
                1,
                w,
                h,
                d,
                0,
                1,
                1,
                0,
                0,
                sl,
                1,
                w,
                h,
                -d,
                1,
                1,
                1,
                0,
                0,
                sl,
                1,
                w,
                -h,
                -d,
                1,
                0,
                1,
                0,
                0,
                sl,
                1,
                // Top (+Y)
                -w,
                h,
                d,
                0,
                0,
                0,
                1,
                0,
                sl,
                1,
                -w,
                h,
                -d,
                0,
                1,
                0,
                1,
                0,
                sl,
                1,
                w,
                h,
                -d,
                1,
                1,
                0,
                1,
                0,
                sl,
                1,
                w,
                h,
                d,
                1,
                0,
                0,
                1,
                0,
                sl,
                1,
                // Bottom (-Y)
                -w,
                -h,
                -d,
                0,
                0,
                0,
                -1,
                0,
                sl,
                1,
                -w,
                -h,
                d,
                0,
                1,
                0,
                -1,
                0,
                sl,
                1,
                w,
                -h,
                d,
                1,
                1,
                0,
                -1,
                0,
                sl,
                1,
                w,
                -h,
                -d,
                1,
                0,
                0,
                -1,
                0,
                sl,
                1,
            };
            for (int v = 0; v < 24; v++) {
                float* vert = &verts[v * 10];
                vert[9] = heldFaceShade(vert[6], vert[7]);
            }
            unsigned int indices[36];
            for (int i = 0; i < 6; i++) {
                int b = i * 4;
                indices[i * 6 + 0] = b;
                indices[i * 6 + 1] = b + 1;
                indices[i * 6 + 2] = b + 2;
                indices[i * 6 + 3] = b + 2;
                indices[i * 6 + 4] = b + 3;
                indices[i * 6 + 5] = b;
            }

            glBindVertexArray(armVAO);
            glBindBuffer(GL_ARRAY_BUFFER, armVBO);
            glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, armEBO);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
            constexpr int ARM_STRIDE = 10 * sizeof(float);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, ARM_STRIDE, nullptr);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, ARM_STRIDE, (void*)(3 * sizeof(float)));
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, ARM_STRIDE, (void*)(5 * sizeof(float)));
            glEnableVertexAttribArray(2);
            glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, ARM_STRIDE, (void*)(8 * sizeof(float)));
            glEnableVertexAttribArray(3);
            glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, ARM_STRIDE, (void*)(9 * sizeof(float)));
            glEnableVertexAttribArray(4);
            glDisableVertexAttribArray(5);
            glVertexAttrib1f(5, 1.0f);
            glBindVertexArray(0);
        }

        // Stars: random points on a sphere, rendered as GL_POINTS at night
        {
            constexpr int NUM_STARS = 1500;
            constexpr float STAR_DIST = 500.0f;
            starCount = NUM_STARS;
            std::mt19937 starRng(12345);
            std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
            std::uniform_real_distribution<float> bright(0.5f, 1.0f);

            // Each star: pos(3) + uv(2) + normal(3) + layer(1) + ao(1) = 10 floats
            std::vector<float> starVerts;
            starVerts.reserve(NUM_STARS * 10);
            for (int i = 0; i < NUM_STARS; i++) {
                // Uniform distribution on upper hemisphere using spherical coords
                // theta in [0, pi/2] (horizon to zenith), phi in [0, 2pi]
                std::uniform_real_distribution<float> u01(0.0f, 1.0f);
                float theta = u01(starRng) * glm::radians(120.0f); // [0, 2π/3]
                float phi = u01(starRng) * 6.2831853f;             // [0, 2pi]
                float x = std::sin(theta) * std::cos(phi) * STAR_DIST;
                float y = std::cos(theta) * STAR_DIST; // always >= 0
                float z = std::sin(theta) * std::sin(phi) * STAR_DIST;

                float b = bright(starRng);
                float cl = (float)TextureArray::CLOUD_LAYER; // white texture
                starVerts.insert(starVerts.end(), {x, y, z, 0, 0, 0, 0, 0, cl, b});
            }

            glGenVertexArrays(1, &starVAO);
            glGenBuffers(1, &starVBO);
            glBindVertexArray(starVAO);
            glBindBuffer(GL_ARRAY_BUFFER, starVBO);
            glBufferData(GL_ARRAY_BUFFER, starVerts.size() * sizeof(float), starVerts.data(), GL_STATIC_DRAW);
            constexpr int STAR_STRIDE = 10 * sizeof(float);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, STAR_STRIDE, nullptr);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, STAR_STRIDE, (void*)(3 * sizeof(float)));
            glEnableVertexAttribArray(1);
            glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, STAR_STRIDE, (void*)(5 * sizeof(float)));
            glEnableVertexAttribArray(2);
            glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, STAR_STRIDE, (void*)(8 * sizeof(float)));
            glEnableVertexAttribArray(3);
            glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, STAR_STRIDE, (void*)(9 * sizeof(float)));
            glEnableVertexAttribArray(4);
            glDisableVertexAttribArray(5);
            glVertexAttrib1f(5, 1.0f);
            glBindVertexArray(0);
        }

        lastTime = glfwGetTime();
        lastFrameTime = lastTime;
        nbFrames = 0;
        chunksRendered = 0;

#ifndef __EMSCRIPTEN__
        // Benchmark mode: fixed camera, warm-up + measured frames, write results to file
        if (benchmarkMode) {
            constexpr int WARMUP_FRAMES = 600;
            const int MEASURE_FRAMES = benchMeasureFrames;
            const std::string& label = benchLabel;

            Profiler profiler;
            profiler.init();
            profiler.config = benchConfig;

            glm::mat4 projection = glm::perspective(glm::radians(gameSettings.fov),
                                                    (float)windowWidth / (float)windowHeight, 0.1f, 5000.0f);
            glm::vec3 lightColor(1.0f, 1.0f, 1.0f);
            int frame = 0;
            constexpr int SETTLE_FRAMES = 30;
            constexpr double MAX_WARMUP_SECONDS = 60.0;
            int idleFrames = 0;
            int holdFrames = 0; // frames spent holding at the end of warmup
            const double warmupStart = glfwGetTime();

            while (!glfwWindowShouldClose(window) && frame < WARMUP_FRAMES + MEASURE_FRAMES) {
                bool measuring = (frame >= WARMUP_FRAMES);
                if (measuring) profiler.beginFrame();

                // Stress-water injection: right at the warmup→measure boundary,
                // place a grid of water sources around the player. The sim
                // will spend the measured phase processing flood → decay,
                // which exercises WaterSimulator::tick + chunk mesh rebuilds
                // (the actual hot paths the default benchmark scene misses).
                if (stressWater && frame == WARMUP_FRAMES) {
                    glm::vec3 pp = player.getPosition();
                    int ox = (int)std::floor(pp.x);
                    int oy = (int)std::floor(pp.y) + 6;
                    int oz = (int)std::floor(pp.z);
                    int placed = 0;
                    for (int dx = -8; dx <= 8; dx += 2) {
                        for (int dz = -8; dz <= 8; dz += 2) {
                            int wx = ox + dx, wz = oz + dz;
                            if (oy < 0 || oy >= CHUNK_HEIGHT) continue;
                            w->setBlock(wx, oy, wz, WATER, 0);
                            w->waterSimulator->activate(wx, oy, wz);
                            placed++;
                        }
                    }
                    std::cout << "[stress-water] placed " << placed << " sources at y=" << oy << std::endl;
                }

                // Mob path exercise: a line of pigs dropped onto the terrain
                // ahead of the sprint direction (+X).
                if (benchMobs && frame == WARMUP_FRAMES) {
                    glm::vec3 pp = player.getPosition();
                    int spawned = 0;
                    for (int i = 0; i < 24; ++i) {
                        int bx = (int)std::floor(pp.x) + 4 + i * 3;
                        int bz = (int)std::floor(pp.z) + (i % 5) - 2;
                        for (int y = CHUNK_HEIGHT - 2; y > 0; --y) {
                            if (!isSolidAt(bx, y, bz)) continue;
                            if (w->mobManager->spawnMob(static_cast<MobType>(i % MOB_TYPE_COUNT),
                                                        glm::vec3(bx, y + 0.5f, bz)))
                                spawned++;
                            break;
                        }
                    }
                    std::cout << "[bench-mobs] spawned " << spawned << " mobs" << std::endl;
                }

                if (frame < WARMUP_FRAMES) {
                    // Phase 1 (warmup): spin 360° in place so surrounding chunks load
                    float angle = glm::radians((float)(frame + holdFrames) / WARMUP_FRAMES * 360.0f);
                    player.getCamera().changeDirection(glm::vec3(std::cos(angle), 0.0f, std::sin(angle)));
                } else if (stressWater) {
                    // Stay put looking down at the flood
                    player.getCamera().changeDirection(glm::vec3(0.3f, -0.6f, 0.0f));
                } else {
                    // Phase 2 (measured): move forward at fixed sprint speed
                    player.getCamera().changeDirection(glm::vec3(1.0f, 0.0f, 0.0f));
                    player.getCamera().setSpeed(3 * SPEED); // fixed benchmark speed
                    player.getCamera().forward();
                }

                glm::vec3 benchSky = getSkyColor(0.0f);
                glClearColor(benchSky.r, benchSky.g, benchSky.b, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                shaderProgram.use();

                glm::vec3 lightPos((CHUNK_SIZE * RENDER_DISTANCE) / 2, 1000.0f, 0.0f);
                glm::vec3 sunDir = glm::normalize(lightPos);
                shaderProgram.setVec3("sunDir", sunDir);
                shaderProgram.setVec3("lightColor", lightColor);
                shaderProgram.setMat4("projection", projection);
                shaderProgram.setMat4("model", glm::mat4(1.0f));
                player.defineLookAt(shaderProgram);

                // Fog uniforms for benchmark
                float bFogEnd = (float)(gameSettings.renderDistance * CHUNK_SIZE);
                shaderProgram.setVec3("cameraPos", player.getPosition());
                shaderProgram.setFloat("fogStart", bFogEnd * 0.6f);
                shaderProgram.setFloat("fogEnd", bFogEnd);
                shaderProgram.setVec3("fogColor", benchSky);

                TextureArray::bind();

                if (measuring) profiler.beginUpdate();
                // Benchmark runs at a fixed step so frame-rate measurements
                // aren't perturbed by real dt; entities don't exist here.
                // The settle hold only streams chunks: running the
                // simulation there would advance the world by however long
                // streaming took, so the measured phase would start from a
                // different state on faster or slower machines.
                bool holding = frame == WARMUP_FRAMES - 1 && holdFrames > 0;
                if (holding)
                    w->chunkManager->update(player.getPosition());
                else
                    w->update(player.getPosition(), 1.0f / 60.0f, glfwGetTime());
                if (measuring) profiler.endUpdate();

                glm::mat4 vp = projection * player.getViewMatrix();

                double t0 = glfwGetTime();
                if (measuring) profiler.beginRender();
                w->render(shaderProgram, vp, player.getPosition(), &torchModel, glfwGetTime());
                w->mobManager->render(shaderProgram, vp, player.getPosition());
                if (measuring) profiler.endRender();

                if (measuring) profiler.beginSwap();
                if (headlessMode)
                    glFinish(); // Drain GPU pipeline without WSL2 presentation overhead
                else
                    glfwSwapBuffers(window);
                if (measuring) profiler.endSwap();
                double t1 = glfwGetTime();

                if (measuring) {
                    profiler.recordLegacyFrameTime((t1 - t0) * 1000.0);
                    profiler.endFrame((int)w->chunkManager->chunks.size());
                }

                glfwPollEvents();
                FrameMark;

                // Warmup = the 600-frame spin, then hold on its last frame
                // until chunk streaming has settled (SETTLE_FRAMES idle
                // frames in a row, capped at MAX_WARMUP_SECONDS). At ~1000
                // fps the spin alone finishes before the spawn area has even
                // meshed, and the measured phase ran on a half-loaded world.
                // While holding, the camera keeps spinning so dirty chunks
                // come into view for the render-path rebuild, and off-screen
                // ones are queued async (settleDirtyMeshes).
                if (frame == WARMUP_FRAMES - 1) {
                    w->chunkManager->settleDirtyMeshes();
                    idleFrames = w->chunkManager->streamingIdle() ? idleFrames + 1 : 0;
                    double waited = glfwGetTime() - warmupStart;
                    if (idleFrames < SETTLE_FRAMES && waited < MAX_WARMUP_SECONDS) {
                        ++holdFrames;
                        continue;
                    }
                    std::cout << "[benchmark] warmup " << waited << " s, " << w->chunkManager->chunks.size()
                              << " chunks loaded" << (idleFrames < SETTLE_FRAMES ? " (timed out)" : "")
                              << std::endl;
                }
                frame++;
            }

            profiler.writeLegacyResults(MEASURE_FRAMES);
            profiler.report(label);
            profiler.destroy();

            std::cout << "\nBenchmark complete. Results written to benchmark_results.txt + profile_results.txt"
                      << std::endl;
            shaderProgram.destroy();
            goto cleanup;
        }
#endif // !__EMSCRIPTEN__

        // Apply initial settings
        player.setMouseSensitivity(gameSettings.mouseSensitivity);
        if (w) w->chunkManager->setRenderDistance(gameSettings.renderDistance);

        // Extract loop body into a lambda for Emscripten compatibility
        auto mainLoopBody = [&]() {
            g_webbench.beginFrame();
            GLFWwindow* window = g_window;
            Shader& shaderProgram = *g_shader;
            UIRenderer& uiRenderer = *g_uiRenderer;
            Menu& menu = *g_menu;
            loadSoundsWhenReady();
            audio_output::pollDebug();

            // Menu / loading / pause states call glfwWaitEventsTimeout below
            // instead of glfwPollEvents, so the event loop idles up to a
            // 60 FPS budget rather than spinning the CPU at 1000+ fps. Input
            // events (mouse, keys) still wake the loop immediately.
            auto poll = [&]() {
                if (currentState != GameState::Playing) glfwWaitEventsTimeout(menuFrameBudgetSeconds());
                else glfwPollEvents();
            };

            // --- Menu states ---
            // No chunk pumping in menu states — we don't know which world
            // the user will pick, so any pre-loaded chunks would usually be
            // thrown away. switchToWorld() blocks until spawn chunks are
            // generated before returning Playing.
            if (currentState == GameState::MainMenu) {
                glClearColor(0.2f, 0.15f, 0.1f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                menu.setSoundsProgress(soundsDownloadProgress());
                GameState next = menu.drawMainMenu(uiRenderer, windowWidth, windowHeight, window);
                if (next == GameState::WorldList) menu.refreshWorldList();
                if (next == GameState::Settings) applySettings();
                currentState = next;
                glfwSwapBuffers(window);
                poll();
                return;
            }

            if (currentState == GameState::WorldList) {
                glClearColor(0.2f, 0.15f, 0.1f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                WorldListResult res;
                GameState next = menu.drawWorldList(uiRenderer, windowWidth, windowHeight, window, res);
                auto currentFolder = [&]() -> std::string {
                    if (!worldSave) return "";
                    auto base = worldSave->getBasePath();
                    auto slash = base.find_last_of('/');
                    return slash == std::string::npos ? base : base.substr(slash + 1);
                };
                switch (res.action) {
                    case WorldListResult::PlaySelected:
                        if (res.folder != currentFolder()) switchToWorld(res.folder, std::nullopt, "");
                        if (world) {
                            glm::vec3 p = player.getPosition();
                            g_loadingSpawnCx = (int)std::floor(p.x / (float)CHUNK_SIZE);
                            g_loadingSpawnCz = (int)std::floor(p.z / (float)CHUNK_SIZE);
                            g_loadingStartTime = glfwGetTime();
                            g_loadingWorldName = worldSave ? worldSave->getDisplayName() : res.folder;
                            next = GameState::Loading;
                        }
                        break;
                    case WorldListResult::DeleteConfirmed: {
                        bool isCurrent = (res.folder == currentFolder());
                        if (isCurrent) {
                            world.reset();
                            worldSave.reset();
                            w = nullptr;
                        }
                        deleteWorld(res.folder);
                        WorldSave::syncToDisk();
                        menu.refreshWorldList();
                        if (isCurrent) {
                            // Re-load whichever world is now most-recent (or create a fresh one).
                            auto all = listWorlds();
                            std::string next = all.empty() ? uniqueFolderName("World") : all[0].folder;
                            switchToWorld(next, std::nullopt, "");
                        }
                        break;
                    }
                    case WorldListResult::RenameConfirmed: {
                        std::string newFolder;
                        bool isCurrent = (res.renameOld == currentFolder());
                        if (isCurrent) {
                            saveCurrentWorld();
                            world.reset();
                            worldSave.reset();
                            w = nullptr;
                        }
                        renameWorld(res.renameOld, res.renameNew, newFolder);
                        WorldSave::syncToDisk();
                        menu.refreshWorldList();
                        if (isCurrent) switchToWorld(newFolder, std::nullopt, "");
                        break;
                    }
                    case WorldListResult::CreateRequested:
                    case WorldListResult::BackToTitle:
                    case WorldListResult::None:
                    default:
                        break;
                }
                if (next == GameState::Playing) {
                    glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_DISABLED);
                    player.resetMouseState();
                    player.consumeMouseButtons();
                    menu.startMusic();
                }
                currentState = next;
                glfwSwapBuffers(window);
                poll();
                return;
            }

            if (currentState == GameState::CreateWorld) {
                glClearColor(0.2f, 0.15f, 0.1f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                CreateWorldResult res;
                GameState next = menu.drawCreateWorld(uiRenderer, windowWidth, windowHeight, window, res);
                if (res.create) {
                    std::string displayName = sanitizeWorldName(res.name);
                    std::string folder = uniqueFolderName(displayName);
                    unsigned int seed = resolveSeed(res.seed);
                    switchToWorld(folder, std::optional<unsigned int>(seed), displayName, res.gameMode);
                    glm::vec3 p = player.getPosition();
                    g_loadingSpawnCx = (int)std::floor(p.x / (float)CHUNK_SIZE);
                    g_loadingSpawnCz = (int)std::floor(p.z / (float)CHUNK_SIZE);
                    g_loadingStartTime = glfwGetTime();
                    g_loadingWorldName = displayName;
                    next = GameState::Loading;
                }
                if (next == GameState::WorldList) {
                    menu.refreshWorldList();
                }
                currentState = next;
                glfwSwapBuffers(window);
                poll();
                return;
            }

            if (currentState == GameState::Loading) {
                glClearColor(0.2f, 0.15f, 0.1f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                // Pump chunk streaming and count how many of the 3x3 spawn
                // chunks are ready. Progress drives the bar on screen.
                int ready = 0;
                if (w) {
                    w->chunkManager->update(player.getPosition());
                    for (int dx = -1; dx <= 1; ++dx)
                        for (int dz = -1; dz <= 1; ++dz)
                            if (w->chunkManager->getChunk(g_loadingSpawnCx + dx, g_loadingSpawnCz + dz)) ready++;
                }
                float progress = ready / 9.0f;
                // 10-second safety timeout — if chunks still haven't loaded,
                // enter Playing anyway so the user isn't stuck on this screen.
                bool timedOut = (glfwGetTime() - g_loadingStartTime) > 10.0;
                menu.drawLoadingScreen(uiRenderer, windowWidth, windowHeight, progress, g_loadingWorldName);
                if (ready >= 9 || timedOut || !w) {
                    if (g_placeAtSpawn) {
                        bool spawnLoaded = false;
                        glm::vec3 eye = worldSpawnEye(spawnLoaded);
                        if (spawnLoaded) {
                            player.getCamera().setPosition(eye);
                            player.getCamera().resetMotion();
                        }
                        g_placeAtSpawn = false;
                    }
                    glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_DISABLED);
                    player.resetMouseState();
                    player.consumeMouseButtons();
                    menu.startMusic();
                    currentState = GameState::Playing;
                }
                glfwSwapBuffers(window);
                poll();
                return;
            }

            if (currentState == GameState::Multiplayer) {
                glClearColor(0.2f, 0.15f, 0.1f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                netSession.poll(glfwGetTime());
                GameState next = menu.drawMultiplayer(uiRenderer, windowWidth, windowHeight, window, netSession);
                if (next == GameState::Playing) {
                    // Both peers play in a shared-seed "multiplayer" world.
                    // MVP shortcut: chunks are generated locally on each side
                    // from the same seed, not synced over the data channel.
                    if (!w) switchToWorld("multiplayer", std::optional<unsigned int>(1234567u), "Multiplayer");
                    if (w) netSession.bindWorld(w);
                    glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_DISABLED);
                    player.resetMouseState();
                    player.consumeMouseButtons();
                    menu.startMusic();
                }
                currentState = next;
                glfwSwapBuffers(window);
                poll();
                return;
            }

            if (currentState == GameState::Settings) {
                glClearColor(0.2f, 0.15f, 0.1f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                GameState next = menu.drawSettings(uiRenderer, windowWidth, windowHeight, window, gameSettings);
                if (next != GameState::Settings) {
                    gameSettings.save(SETTINGS_PATH);
                    syncToPersistentStorage();
                    applySettings();
                    if (next == GameState::Playing) {
                        glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_DISABLED);
                        player.resetMouseState();
                        player.consumeMouseButtons();
                    }
                }
                currentState = next;
                glfwSwapBuffers(window);
                poll();
                return;
            }

            // --- Game rendering (used by both Playing and Paused) ---
            float speed = static_cast<float>(daycycle::RADIANS_PER_SECOND);
            float timeValue = 0.0f;
            if (doDaylightCycle) {
                // syncedTime() == glfwGetTime() when offline or hosting;
                // when a client is connected, it returns the host's clock
                // so the day/night cycle matches across peers.
                timeValue = (float)(netSession.syncedTime(glfwGetTime()) * speed);
            }
            float radius = 1000.0f;

            glm::vec3 skyColor = getSkyColor(timeValue);
            constexpr float WATER_SURFACE = CHUNK_HEIGHT / 2.0f;
            constexpr float WATER_DEPTH_RANGE = 15.0f;
            // Day-lit underwater colors. Scaled by the sun-height factor
            // at render time so the water darkens at night instead of
            // staying bright blue.
            const glm::vec3 SHALLOW_BLUE_DAY(0.15f, 0.4f, 0.7f);
            const glm::vec3 DEEP_BLUE_DAY(0.02f, 0.05f, 0.15f);
            // clamp(sin*2, 0.08, 1): 1.0 at noon → 0.08 floor at deep
            // night so the tint is still faintly blue, not pitch black.
            float daylight = std::clamp(std::sin(timeValue) * 2.0f, 0.08f, 1.0f);
            glm::vec3 SHALLOW_BLUE = SHALLOW_BLUE_DAY * daylight;
            glm::vec3 DEEP_BLUE = DEEP_BLUE_DAY * daylight;
            // The camera counts lava as liquid too; its fog is orange, not blue.
            bool inLavaView = player.eyesInLava();
            bool underwater = player.eyesInWater();
            const glm::vec3 LAVA_FOG(0.75f, 0.22f, 0.02f);
            float waterDepthFactor = 0.0f;
            if (underwater) {
                float depth = std::max(0.0f, WATER_SURFACE - player.getPosition().y);
                waterDepthFactor = std::min(depth / WATER_DEPTH_RANGE, 1.0f);
            }
            // Drip a trickle of motes into the volume around the camera so
            // the parallax reads as water rushing past when the player moves.
            // Rate is deliberately low — target ~30 motes in view at steady
            // state, not a sandstorm.
            static double lastDriftSpawn = 0.0;
            if (underwater && w && w->particles) {
                double now = glfwGetTime();
                if (now - lastDriftSpawn > 0.15) {
                    lastDriftSpawn = now;
                    // Brightness tracks time of day and dims with depth, so
                    // motes turn nearly invisible at night / deep under.
                    float driftLight = daylight * (1.0f - 0.6f * waterDepthFactor);
                    w->particles->spawnUnderwaterDrift(player.getPosition(), player.getFront(), 1, driftLight);
                }
            }
            glm::vec3 clearColor = underwater ? glm::mix(SHALLOW_BLUE, DEEP_BLUE, waterDepthFactor) : skyColor;
            if (inLavaView) clearColor = LAVA_FOG;
            glClearColor(clearColor.r, clearColor.g, clearColor.b, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

            g_webbench.lap(webbench::Section::Pre);
            // Delta time — computed before player update so movement is frame-rate independent
            double currentTime = glfwGetTime();
            float dt = (float)(currentTime - lastFrameTime);
            if (dt > 0.1f) dt = 0.1f;
            player.getCamera().setDeltaTime(dt);
            double frameTime = dt * 1000.0;
            lastFrameTime = currentTime;

            // Dead players are frozen behind the death screen while the
            // world keeps running.
            if (currentState == GameState::Playing && !player.isDead()) {
                // A respawn into an unloaded spawn chunk: place the player on
                // the ground as soon as it has streamed in.
                if (g_placeAtSpawn && w) {
                    bool spawnLoaded = false;
                    glm::vec3 eye = worldSpawnEye(spawnLoaded);
                    if (spawnLoaded) {
                        player.getCamera().setPosition(eye);
                        player.getCamera().resetMotion();
                        g_placeAtSpawn = false;
                    }
                }
                player.update(w);
            }
            nbFrames++;
            if (currentTime - lastTime >= 1.0) {
                int totalChunks = (int)w->chunkManager->chunks.size();
                std::stringstream ss;
                ss << "POGL  |  " << nbFrames << " FPS"
                   << "  |  " << std::fixed << std::setprecision(1) << frameTime << " ms"
                   << "  |  chunks: " << chunksRendered << "/" << totalChunks;
                glfwSetWindowTitle(window, ss.str().c_str());
                nbFrames = 0;
                lastTime += 1.0;
            }

            if (currentState == GameState::Playing && !player.isDead()) {
                processInput(window);
            }
            shaderProgram.use();

            glm::vec3 cameraPos = player.getPosition();

            // Sun orbits east-west (X axis) overhead, centered on camera
            glm::vec3 lightPos(cameraPos.x + std::cos(timeValue) * radius, std::sin(timeValue) * radius, cameraPos.z);
            glm::vec3 sunDir = glm::normalize(lightPos - cameraPos);
            shaderProgram.setVec3("sunDir", sunDir);

            // Light color: warm orange near horizon, white at noon, fades to dark at night
            float sunH = std::max(sunDir.y, 0.0f);
            glm::vec3 sunColor = glm::vec3(1.0f) * std::min(sunH * 1.5f, 1.0f);

            // Lights carried in hand (held_light.h): ours at chest height,
            // and other players' at the pose they're drawn at.
            std::vector<HeldLight> heldLights;
            if (int level = heldItemLight(player.getSelectedItem()); level > 0 && !player.isDead())
                heldLights.push_back({player.getPosition() - glm::vec3(0.0f, 0.5f, 0.0f), (float)level});
            if (netSession.connected()) {
                double renderTime = glfwGetTime() - RENDER_DELAY;
                for (const auto& r : netSession.remotes()) {
                    int level = heldItemLight(r.heldItem);
                    if (level <= 0 || r.dead || (int)heldLights.size() >= MAX_HELD_LIGHTS) continue;
                    heldLights.push_back({r.sample(renderTime).pos - glm::vec3(0.0f, 0.5f, 0.0f), (float)level});
                }
            }

            // Light at a world point for things drawn outside the chunk mesh
            // (first-person arm, other players and what they hold):
            // x = sky level, y = block level; open sky if the chunk isn't loaded.
            auto lightLevelsAt = [&](glm::vec3 p) {
                int held = (int)heldLightLevelAt(heldLights, p);
                int bx = (int)std::floor(p.x + 0.5f), by = (int)std::floor(p.y + 0.5f);
                int bz = (int)std::floor(p.z + 0.5f);
                int cx = worldToChunk(bx), cz = worldToChunk(bz);
                Chunk* chunk = w->chunkManager->getChunk(cx, cz);
                if (!chunk || by < 0 || by >= CHUNK_HEIGHT) return glm::ivec2(15, held);
                int lx = worldToLocal(bx, cx), lz = worldToLocal(bz, cz);
                return glm::ivec2(chunk->getSkyLight(lx, by, lz), std::max<int>(chunk->getBlockLight(lx, by, lz), held));
            };
            // RGB multiplier for those levels, matching frag.shd's sun/moon
            // terms, plus block light (glowstone) so lit caves aren't black.
            auto lightTintFor = [&](glm::ivec2 levels) {
                float skyFactor = 0.15f + 0.85f * (static_cast<float>(levels.x) / 15.0f);
                float sunContrib = std::min(0.35f * sunH + 0.65f * sunH, 1.0f);
                glm::vec3 sunLit = sunColor * sunContrib * skyFactor;
                float moonIntensity = std::max(-sunDir.y, 0.0f);
                glm::vec3 moonLit = glm::vec3(0.6f, 0.7f, 1.0f) * 0.25f * moonIntensity * skyFactor;
                glm::vec3 skyTint = sunLit + moonLit + glm::vec3(0.08f);
                return glm::max(skyTint, glm::vec3(0.9f * static_cast<float>(levels.y) / 15.0f));
            };
            shaderProgram.setVec3("lightColor", sunColor);

            player.defineLookAt(shaderProgram);

            glm::mat4 projection = glm::perspective(glm::radians(gameSettings.fov),
                                                    (float)windowWidth / (float)windowHeight, 0.1f, 5000.0f);
            shaderProgram.setMat4("projection", projection);

            glm::mat4 model = glm::mat4(1.0f);
            shaderProgram.setMat4("model", model);

            glm::vec2 windowSize = glm::vec2(windowWidth, windowHeight);
            shaderProgram.setVec2("windowSize", windowSize);

            // Fog: blend to sky color, or blue underwater fog
            float fogEnd = (float)(gameSettings.renderDistance * CHUNK_SIZE);
            float fogStart = fogEnd * 0.6f;
            glm::vec3 fogColor = skyColor;
            if (underwater) {
                fogEnd = 80.0f - 64.0f * waterDepthFactor;
                fogStart = fogEnd * 0.3f;
                fogColor = glm::mix(SHALLOW_BLUE, DEEP_BLUE, waterDepthFactor);
            }
            if (inLavaView) { // Minecraft: you can barely see in lava
                fogStart = 0.0f;
                fogEnd = 2.0f;
                fogColor = LAVA_FOG;
            }
            shaderProgram.setVec3("cameraPos", cameraPos);
            shaderProgram.setInt("heldLightCount", (int)heldLights.size());
            for (size_t i = 0; i < heldLights.size(); ++i)
                shaderProgram.setVec4("heldLights[" + std::to_string(i) + "]",
                                      glm::vec4(heldLights[i].pos, heldLights[i].level));
            shaderProgram.setFloat("fogStart", fogStart);
            shaderProgram.setFloat("fogEnd", fogEnd);
            shaderProgram.setVec3("fogColor", fogColor);
            float gameTime = (float)glfwGetTime();
            shaderProgram.setFloat("time", gameTime);
            shaderProgram.setInt("fancyLeaves", g_fancyLeaves ? 1 : 0);
            const glm::vec2 leafSway(std::sin(gameTime * 2.0f) * 0.06f, std::cos(gameTime * 1.5f) * 0.04f);
            shaderProgram.setVec2("leafSway", leafSway);

            // Targeting handled by player.update()

            TextureArray::bind();
            // Multiplayer keeps running while paused (hits, block edits, the
            // other player moving) — only the local simulation stops.
            if (currentState == GameState::Playing || currentState == GameState::Paused) {
                double netNow = glfwGetTime();
                netSession.poll(netNow);
                netSession.tickBroadcast(player, netNow);
            }
            g_webbench.lap(webbench::Section::Player);
            if (currentState == GameState::Playing) {
                // Mobs read the player + time of day during this update.
                MobManager::PlayerState mobView;
                mobView.feet = player.getFeetPosition();
                mobView.eye = player.getPosition();
                // Mobs ignore creative players, as in Minecraft.
                mobView.targetable = !player.isDead() && player.isSurvival();
                w->mobManager->setPlayer(mobView);
                w->mobManager->setSunHeight(std::sin(timeValue));
                w->update(player.getPosition(), dt, glfwGetTime());
                if (g_chat) {
                    std::string outgoing;
                    if (g_chat->takePendingSend(outgoing)) {
                        chatHistory.add(outgoing);
                        syncToPersistentStorage();
                        if (ChatCommands::isCommand(outgoing)) {
                            // Commands run locally and never go on the wire.
                            g_chat->pushSystemMessage(outgoing);
                            for (const std::string& line : chatCommands.run(outgoing)) g_chat->pushSystemMessage(line);
                        } else {
                            netSession.sendChat(outgoing);
                            g_chat->pushLocalMessage(outgoing);
                        }
                    }
                }
            }
            player.getCamera().setShake(w ? w->cameraShake : 0.0f, glfwGetTime());
            glm::mat4 viewProjection = projection * player.getViewMatrix();

            g_webbench.lap(webbench::Section::World);
            // --- Billboard rendering (separate shader, no terrain features) ---
            if (!underwater) {
                billboardShader.use();
                billboardShader.setMat4("projection", projection);
                billboardShader.setMat4("view", player.getViewMatrix());
                billboardShader.setVec3("tintColor", glm::vec3(1.0f));
                TextureArray::bind();

                // Stars
                if (sunH < 0.1f) {
                    float starRotation = timeValue * 0.3f;

                    glm::mat4 starModel = glm::translate(glm::mat4(1.0f), cameraPos);
                    starModel = glm::rotate(starModel, starRotation, glm::vec3(0.0f, 1.0f, 0.0f));

                    billboardShader.setMat4("model", starModel);
                    glDepthMask(GL_FALSE);
                    glDisable(GL_CULL_FACE);
#ifndef __EMSCRIPTEN__
                    glPointSize(2.0f);
#endif

                    glBindVertexArray(starVAO);
                    glDrawArrays(GL_POINTS, 0, starCount);
                    glBindVertexArray(0);

                    glDepthMask(GL_TRUE);
                    glEnable(GL_CULL_FACE);
                }

                // Render sun billboard (before terrain, no depth write)
                constexpr float SUN_DISTANCE = 800.0f;
                constexpr float SUN_SIZE = 60.0f;
                if (lightPos.y > 0) { // only when sun is above horizon
                    glm::vec3 sunDir = glm::normalize(lightPos - cameraPos);
                    glm::vec3 sunCenter = cameraPos + sunDir * SUN_DISTANCE;
                    glm::vec3 upRef = (glm::abs(sunDir.y) > 0.99f) ? glm::vec3(1, 0, 0) : glm::vec3(0, 1, 0);

                    // Bloom halo: two additive radial-gradient quads of increasing
                    // size give a soft glow around the sun. Outer = wider/dimmer.
                    auto drawQuad = [&](float size, const glm::vec3& tint) {
                        glm::vec3 r = glm::normalize(glm::cross(sunDir, upRef)) * size;
                        glm::vec3 u = glm::normalize(glm::cross(r, sunDir)) * size;
                        float layer = (float)TextureArray::SUN_LAYER;
                        float verts[40] = {
                            sunCenter.x - r.x - u.x,
                            sunCenter.y - r.y - u.y,
                            sunCenter.z - r.z - u.z,
                            0,
                            0,
                            0,
                            0,
                            1,
                            layer,
                            1,
                            sunCenter.x - r.x + u.x,
                            sunCenter.y - r.y + u.y,
                            sunCenter.z - r.z + u.z,
                            0,
                            1,
                            0,
                            0,
                            1,
                            layer,
                            1,
                            sunCenter.x + r.x + u.x,
                            sunCenter.y + r.y + u.y,
                            sunCenter.z + r.z + u.z,
                            1,
                            1,
                            0,
                            0,
                            1,
                            layer,
                            1,
                            sunCenter.x + r.x - u.x,
                            sunCenter.y + r.y - u.y,
                            sunCenter.z + r.z - u.z,
                            1,
                            0,
                            0,
                            0,
                            1,
                            layer,
                            1,
                        };
                        glBindBuffer(GL_ARRAY_BUFFER, sunVBO);
                        glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(verts), verts);
                        billboardShader.setVec3("tintColor", tint);
                        glBindVertexArray(sunVAO);
                        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, nullptr);
                    };

                    billboardShader.setMat4("model", glm::mat4(1.0f));
                    glDepthMask(GL_FALSE);
                    glDisable(GL_CULL_FACE);
                    glEnable(GL_BLEND);
                    glBlendFunc(GL_SRC_ALPHA, GL_ONE); // additive for glow
                    billboardShader.setFloat("glowMode", 1.0f);
                    float sunH = std::max(sunDir.y, 0.0f);
                    // Warm tint near horizon (orange), white at zenith
                    glm::vec3 haloTint = glm::mix(glm::vec3(1.2f, 0.6f, 0.3f), glm::vec3(1.0f, 0.95f, 0.85f), sunH);
                    drawQuad(SUN_SIZE * 4.5f, haloTint * 0.45f);
                    drawQuad(SUN_SIZE * 2.2f, haloTint * 0.8f);
                    billboardShader.setFloat("glowMode", 0.0f);

                    // Core sun disc (opaque texture, normal alpha blending)
                    drawQuad(SUN_SIZE, glm::vec3(1.0f));
                    glBindVertexArray(0);

                    glDepthMask(GL_TRUE);
                    glEnable(GL_CULL_FACE);
                    glDisable(GL_BLEND);
                }

                // Render moon billboard (opposite side of sun)
                if (lightPos.y < 200.0f) {                                    // moon rises before sun fully sets
                    glm::vec3 moonDir = glm::normalize(cameraPos - lightPos); // opposite of sun
                    glm::vec3 moonCenter = cameraPos + moonDir * SUN_DISTANCE;
                    constexpr float MOON_SIZE = 45.0f;
                    glm::vec3 upRef = (glm::abs(moonDir.y) > 0.99f) ? glm::vec3(1, 0, 0) : glm::vec3(0, 1, 0);

                    auto drawMoonQuad = [&](float size, const glm::vec3& tint, int layer) {
                        glm::vec3 r = glm::normalize(glm::cross(moonDir, upRef)) * size;
                        glm::vec3 u = glm::normalize(glm::cross(r, moonDir)) * size;
                        float l = (float)layer;
                        float verts[40] = {
                            moonCenter.x - r.x - u.x,
                            moonCenter.y - r.y - u.y,
                            moonCenter.z - r.z - u.z,
                            0,
                            0,
                            0,
                            0,
                            1,
                            l,
                            1,
                            moonCenter.x - r.x + u.x,
                            moonCenter.y - r.y + u.y,
                            moonCenter.z - r.z + u.z,
                            0,
                            1,
                            0,
                            0,
                            1,
                            l,
                            1,
                            moonCenter.x + r.x + u.x,
                            moonCenter.y + r.y + u.y,
                            moonCenter.z + r.z + u.z,
                            1,
                            1,
                            0,
                            0,
                            1,
                            l,
                            1,
                            moonCenter.x + r.x - u.x,
                            moonCenter.y + r.y - u.y,
                            moonCenter.z + r.z - u.z,
                            1,
                            0,
                            0,
                            0,
                            1,
                            l,
                            1,
                        };
                        glBindBuffer(GL_ARRAY_BUFFER, sunVBO);
                        glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(verts), verts);
                        billboardShader.setVec3("tintColor", tint);
                        glBindVertexArray(sunVAO);
                        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, nullptr);
                    };

                    billboardShader.setMat4("model", glm::mat4(1.0f));
                    glDepthMask(GL_FALSE);
                    glDisable(GL_CULL_FACE);
                    glEnable(GL_BLEND);

                    // Bloom halo: dimmer and cooler than the sun.
                    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
                    billboardShader.setFloat("glowMode", 1.0f);
                    // Cool blue-white moonlight
                    glm::vec3 moonHalo(0.6f, 0.7f, 0.9f);
                    drawMoonQuad(MOON_SIZE * 3.5f, moonHalo * 0.2f, TextureArray::MOON_LAYER);
                    drawMoonQuad(MOON_SIZE * 1.8f, moonHalo * 0.35f, TextureArray::MOON_LAYER);
                    billboardShader.setFloat("glowMode", 0.0f);

                    // Core moon disc
                    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                    drawMoonQuad(MOON_SIZE, glm::vec3(1.0f), TextureArray::MOON_LAYER);
                    glBindVertexArray(0);

                    glDepthMask(GL_TRUE);
                    glEnable(GL_CULL_FACE);
                    glDisable(GL_BLEND);
                }

            } // end !underwater sky rendering

            g_webbench.lap(webbench::Section::Sky);
            // Restore world shader after billboards
            shaderProgram.use();
            shaderProgram.setFloat("entityTint", 1.0f);
            shaderProgram.setVec3("entityColor", glm::vec3(1.0f));
            TextureArray::bind();
            chunksRendered = w->render(shaderProgram, viewProjection, player.getPosition(), &torchModel, glfwGetTime());
            g_webbench.lap(webbench::Section::Terrain);

            // Primed TNT entities — drawn after opaque chunks so they
            // correctly sort against the terrain. Chunk shader is already
            // bound with all its uniforms set.
            if (w->entityManager) {
                w->entityManager->render(shaderProgram, viewProjection, entityCubes, glfwGetTime());
                // Reset model matrix since entity draws mutated it.
                shaderProgram.setMat4("model", glm::mat4(1.0f));
                shaderProgram.setFloat("entityTint", 1.0f);
            }
            // Dropped items, bobbing and spinning just above the ground:
            // blocks as small cubes, everything else (and plants) as the
            // extruded sprite.
            if (w->entityManager && !w->entityManager->items().empty()) {
                float pt = w->entityManager->partialTick();
                float t = (float)glfwGetTime();
                for (const ItemEntity& item : w->entityManager->items()) {
                    glm::vec3 p = item.renderPos(pt);
                    if (glm::distance(p, cameraPos) > 64.0f) continue;
                    float spin = t * 1.5f + item.spinPhase;
                    float bob = 0.1f + 0.05f * std::sin(t * 2.5f + item.spinPhase);
                    glm::vec3 centre = p + glm::vec3(0.0f, ItemEntity::HEIGHT * 0.5f + bob, 0.0f);
                    glm::ivec2 light = lightLevelsAt(centre);
                    glm::mat4 m = glm::rotate(glm::translate(glm::mat4(1.0f), centre), spin, glm::vec3(0, 1, 0));
                    block_type bt = itemBlock(item.id);
                    if (bt == TORCH) {
                        // Standing and spinning, centered on the item's middle.
                        glm::mat4 tm = glm::translate(m, glm::vec3(0.0f, -0.5f * torch::STICK_HEIGHT, 0.0f));
                        torchModel.drawWorld(shaderProgram, tm, (float)(light.x * 16 + light.y),
                                             torch::tipColor(t));
                        continue;
                    }
                    if (bt != AIR && !hasFlag(bt, BF_CROSS) && !hasFlag(bt, BF_LIQUID)) {
                        shaderProgram.setVec2("leafSway", glm::vec2(0.0f));
                        entityCubes.drawBlock(shaderProgram, glm::scale(m, glm::vec3(0.25f)), bt,
                                              (float)(light.x * 16 + light.y));
                        continue;
                    }
                    const char* sprite = bt != AIR ? TextureArray::layerPath(TextureArray::layerForType(bt))
                                                   : itemIconPath(item.id);
                    if (!sprite) continue;
                    HeldItemModel& model = itemModel(sprite);
                    if (!model.load(sprite)) continue;
                    m = glm::scale(m, glm::vec3(0.03f)); // 16 px ≈ half a block
                    m = glm::translate(m, glm::vec3(-8.0f, -8.0f, -0.5f));
                    model.draw(viewProjection, m,
                               ItemShading{lightTintFor(light), sunDir, cameraPos, fogColor, fogStart, fogEnd});
                    shaderProgram.use();
                }
                shaderProgram.setMat4("model", glm::mat4(1.0f));
            }
            // Mobs + projectiles (MobRenderer restores model/tint/color).
            if (w->mobManager) w->mobManager->render(shaderProgram, viewProjection, player.getPosition());

            // Remote players (multiplayer MVP) — rendered as a Steve-shaped
            // humanoid built from 6 cube parts, tinted via entityColor.
            // Pose is interpolated between the last two received samples
            // so motion is smooth at the frame rate, not the 10 Hz wire rate.
            if (currentState == GameState::Playing && netSession.connected()) {
                double renderNow = glfwGetTime();
                double renderTime = renderNow - RENDER_DELAY;
                for (const auto& r : netSession.remotes()) {
                    RemotePlayer::Pose pose = r.sample(renderTime);
                    // The wire carries the peer's eye/camera position; Steve's
                    // feet are PLAYER_HEIGHT below that.
                    glm::vec3 feetPos = pose.pos - glm::vec3(0.0f, PLAYER_HEIGHT, 0.0f);
                    // Same red as a hurt mob while our hit flash lasts.
                    glm::vec3 tint = renderNow < r.hurtFlashUntil ? glm::vec3(1.0f, 0.45f, 0.45f) : glm::vec3(1.0f);
                    // Lit by the light at their chest, like mobs.
                    glm::ivec2 light = lightLevelsAt(feetPos + glm::vec3(0.0f, 1.0f, 0.0f));
                    auto packedLight = static_cast<float>(light.x * 16 + light.y);
                    playerRenderer.draw(shaderProgram, feetPos, pose.yaw, pose.pitch, tint, packedLight);

                    // What they hold, in the right fist (third person).
                    glm::mat4 hand = PlayerRenderer::rightHandFrame(feetPos, pose.yaw);
                    bool upright = false;
                    if (const char* spritePath = heldSpritePath(r.heldItem, upright)) {
                        // Tool: sprite slab standing in the arm's forward
                        // plane, blade angled forward and up (sprite +X -> +Z).
                        if (HeldItemModel& toolModel = itemModel(spritePath); toolModel.load(spritePath)) {
                            glm::mat4 m = glm::rotate(hand, glm::radians(-90.0f), glm::vec3(0, 1, 0));
                            m = glm::scale(m, glm::vec3(0.045f)); // 16 px ≈ 0.72 blocks
                            m = glm::translate(m, upright ? -heldpose::STEM_GRIP : -heldpose::TOOL_GRIP);
                            ItemShading shading{lightTintFor(light), sunDir, cameraPos, fogColor, fogStart, fogEnd};
                            toolModel.draw(viewProjection, m, shading);
                            shaderProgram.use();
                        }
                    } else if (itemBlock(r.heldItem) == TORCH) {
                        // Gripped near its foot, tilted forward a little, full size.
                        glm::mat4 m = glm::translate(hand, glm::vec3(0.0f, -0.1f, 0.05f));
                        m = glm::rotate(m, glm::radians(20.0f), glm::vec3(1, 0, 0));
                        torchModel.drawWorld(shaderProgram, m, packedLight, torch::tipColor(renderNow));
                    } else if (block_type held = itemBlock(r.heldItem);
                               held != AIR && !hasFlag(held, BF_LIQUID) && !hasFlag(held, BF_CROSS)) {
                        // Solid block: a small cube in front of the fist. Plants
                        // and water have no cube form, so nothing is drawn.
                        glm::mat4 m = glm::translate(hand, glm::vec3(0.0f, -0.05f, 0.12f));
                        m = glm::rotate(m, glm::radians(45.0f), glm::vec3(0, 1, 0));
                        m = glm::scale(m, glm::vec3(0.3f));
                        shaderProgram.setVec2("leafSway", glm::vec2(0.0f)); // held leaves don't sway
                        entityCubes.drawBlock(shaderProgram, m, held, packedLight);
                        shaderProgram.setVec2("leafSway", leafSway);
                    }
                }
                shaderProgram.setMat4("model", glm::mat4(1.0f));
                shaderProgram.setFloat("entityTint", 1.0f);
                shaderProgram.setVec3("entityColor", glm::vec3(1.0f));
            }

            g_webbench.lap(webbench::Section::Entities);
            // Clouds: texture-based infinite tiling with 3D volume
            if (!underwater) {
                constexpr float CLOUD_Y_TOP = (float)(CHUNK_HEIGHT + 30) + CLOUD_DEPTH;
                constexpr float CLOUD_Y_BOT = (float)(CHUNK_HEIGHT + 30);
                float drift = (float)glfwGetTime() * 1.5f;
                float cloudTileSize = (float)(CLOUD_GRID * CLOUD_BLOCK);

                cloudShader.use();
                cloudShader.setMat4("projection", projection);
                cloudShader.setMat4("view", player.getViewMatrix());
                cloudShader.setFloat("cloudScale", 1.0f / cloudTileSize);
                cloudShader.setFloat("drift", drift);
                cloudShader.setVec3("fogColor", skyColor);
                cloudShader.setVec3("cameraPos", cameraPos);
                cloudShader.setFloat("fogStart", fogStart);
                cloudShader.setFloat("fogEnd", fogEnd);

                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, cloudPatternTex);
                cloudShader.setInt("cloudPattern", 0);

                glEnable(GL_BLEND);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glDisable(GL_CULL_FACE);
                glDepthMask(GL_FALSE);

                // Pass cloud slab bounds for raymarching
                cloudShader.setFloat("cloudBottom", CLOUD_Y_BOT);
                cloudShader.setFloat("cloudTop", CLOUD_Y_TOP);

                glBindVertexArray(cloudVAO);

                // Single quad at cloud level — fragment shader raymarches through slab
                glm::mat4 cloudModel =
                    glm::translate(glm::mat4(1.0f), glm::vec3(cameraPos.x, CLOUD_Y_TOP, cameraPos.z));
                cloudShader.setMat4("model", cloudModel);
                glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, nullptr);

                glBindVertexArray(0);

                glBindVertexArray(0);
                glDepthMask(GL_TRUE);
                glEnable(GL_CULL_FACE);
                glDisable(GL_BLEND);

                // Restore world shader
                shaderProgram.use();
            }

            g_webbench.lap(webbench::Section::Clouds);
            // Smoke particles (explosion plumes). Drawn after chunks/clouds
            // with alpha blending enabled so they fade softly into whatever
            // is behind them.
            if (w && w->particles && w->particles->aliveCount() > 0) {
                billboardShader.use();
                billboardShader.setMat4("projection", projection);
                billboardShader.setMat4("view", player.getViewMatrix());
                billboardShader.setVec3("tintColor", glm::vec3(1.0f));
                TextureArray::bind();
                glDepthMask(GL_FALSE);
                glDisable(GL_CULL_FACE);
                glEnable(GL_BLEND);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                w->particles->render(billboardShader, cameraPos, player.getFront());
                glDepthMask(GL_TRUE);
                glEnable(GL_CULL_FACE);
                glDisable(GL_BLEND);
                shaderProgram.use();
            }

            // Wireframe block highlight
            if (player.hasTargetedBlock()) {
                glm::ivec3 highlightBlock = player.getTargetedBlock();
                float x = (float)highlightBlock.x;
                float y = (float)highlightBlock.y;
                float z = (float)highlightBlock.z;
                // Slightly expanded cube to avoid z-fighting (0.502 instead of 0.5)
                float e = 0.502f;
                // 12 edges × 2 vertices = 24 vertices, each 10 floats
                // Using texture layer 0 (none) and ao=1, normal doesn't matter for lines
                float hlVerts[24 * 10];
                int vi = 0;
                auto addVert = [&](float vx, float vy, float vz) {
                    hlVerts[vi++] = vx;
                    hlVerts[vi++] = vy;
                    hlVerts[vi++] = vz;
                    hlVerts[vi++] = 0;
                    hlVerts[vi++] = 0; // uv
                    hlVerts[vi++] = 0;
                    hlVerts[vi++] = 0;
                    hlVerts[vi++] = 0;                                // normal
                    hlVerts[vi++] = (float)TextureArray::CLOUD_LAYER; // white
                    hlVerts[vi++] = 1;                                // ao
                };
                // 8 corners
                float cx[8] = {x - e, x - e, x + e, x + e, x - e, x - e, x + e, x + e};
                float cy[8] = {y - e, y + e, y + e, y - e, y - e, y + e, y + e, y - e};
                float cz[8] = {z - e, z - e, z - e, z - e, z + e, z + e, z + e, z + e};
                // 12 edges: bottom(0-1,1-2,2-3,3-0), top(4-5,5-6,6-7,7-4), verticals(0-4,1-5,2-6,3-7)
                int edges[12][2] = {{0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6},
                                    {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
                for (auto& edge : edges) {
                    addVert(cx[edge[0]], cy[edge[0]], cz[edge[0]]);
                    addVert(cx[edge[1]], cy[edge[1]], cz[edge[1]]);
                }

                glBindBuffer(GL_ARRAY_BUFFER, highlightVBO);
                glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(hlVerts), hlVerts);

                billboardShader.use();
                billboardShader.setMat4("projection", projection);
                billboardShader.setMat4("view", player.getViewMatrix());
                billboardShader.setMat4("model", glm::mat4(1.0f));
                billboardShader.setVec3("tintColor", glm::vec3(0.02f));
                glDisable(GL_CULL_FACE);
                glLineWidth(2.0f);

                glBindVertexArray(highlightVAO);
                glDrawArrays(GL_LINES, 0, 24);
                glBindVertexArray(0);

                glEnable(GL_CULL_FACE);
            }

            // Survival mining: the destroy-stage crack on the block being
            // broken, ten stages over the break time (as in Minecraft).
            if (float progress = player.getMiningProgress(); progress >= 0.0f) {
                int stage = std::clamp((int)(progress * block_layers::DESTROY_STAGE_COUNT), 0,
                                       block_layers::DESTROY_STAGE_COUNT - 1);
                float layer = (float)(block_layers::DESTROY_STAGE_FIRST_LAYER + stage);
                glm::vec3 c(player.getMiningPos());
                constexpr float e = 0.501f; // just outside the block's faces
                // Per face: the 4 corners as (axis signs), then two triangles.
                static const int FACE_CORNERS[6][4][3] = {
                    {{1, -1, -1}, {1, 1, -1}, {1, 1, 1}, {1, -1, 1}},     {{-1, -1, 1}, {-1, 1, 1}, {-1, 1, -1}, {-1, -1, -1}},
                    {{-1, -1, 1}, {1, -1, 1}, {1, 1, 1}, {-1, 1, 1}},     {{1, -1, -1}, {-1, -1, -1}, {-1, 1, -1}, {1, 1, -1}},
                    {{-1, 1, -1}, {-1, 1, 1}, {1, 1, 1}, {1, 1, -1}},     {{-1, -1, 1}, {-1, -1, -1}, {1, -1, -1}, {1, -1, 1}},
                };
                static const float UV[4][2] = {{0, 0}, {0, 1}, {1, 1}, {1, 0}};
                static const int TRI[6] = {0, 1, 2, 0, 2, 3};
                float crackVerts[36 * 10];
                int vi = 0;
                for (const auto& face : FACE_CORNERS) {
                    for (int k : TRI) {
                        crackVerts[vi++] = c.x + face[k][0] * e;
                        crackVerts[vi++] = c.y + face[k][1] * e;
                        crackVerts[vi++] = c.z + face[k][2] * e;
                        crackVerts[vi++] = UV[k][0];
                        crackVerts[vi++] = UV[k][1];
                        crackVerts[vi++] = 0;
                        crackVerts[vi++] = 0;
                        crackVerts[vi++] = 0; // normal (unused)
                        crackVerts[vi++] = layer;
                        crackVerts[vi++] = 1; // brightness = alpha multiplier
                    }
                }
                glBindBuffer(GL_ARRAY_BUFFER, highlightVBO);
                glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(crackVerts), crackVerts);

                billboardShader.use();
                billboardShader.setMat4("projection", projection);
                billboardShader.setMat4("view", player.getViewMatrix());
                billboardShader.setMat4("model", glm::mat4(1.0f));
                billboardShader.setVec3("tintColor", glm::vec3(1.0f));
                TextureArray::bind();
                glDisable(GL_CULL_FACE);
                glEnable(GL_BLEND);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glDepthMask(GL_FALSE);
                glBindVertexArray(highlightVAO);
                glDrawArrays(GL_TRIANGLES, 0, 36);
                glBindVertexArray(0);
                glDepthMask(GL_TRUE);
                glDisable(GL_BLEND);
                glEnable(GL_CULL_FACE);
            }

            // Block-placement "pop" — expanding white wireframe that fades out.
            // Shares highlightVAO with the targeted-block outline (re-uploaded each frame).
            {
                float p = player.getPlaceAnimProgress();
                if (p >= 0.0f) {
                    glm::ivec3 pp = player.getLastPlacedPos();
                    float x = (float)pp.x;
                    float y = (float)pp.y;
                    float z = (float)pp.z;
                    // Ease-out: snap outward fast, brightness fades faster than expansion
                    float ease = 1.0f - (1.0f - p) * (1.0f - p);
                    float e = 0.502f + 0.22f * ease;
                    float bright = 1.0f - p;

                    float popVerts[24 * 10];
                    int vi = 0;
                    auto addVert = [&](float vx, float vy, float vz) {
                        popVerts[vi++] = vx;
                        popVerts[vi++] = vy;
                        popVerts[vi++] = vz;
                        popVerts[vi++] = 0;
                        popVerts[vi++] = 0;
                        popVerts[vi++] = 0;
                        popVerts[vi++] = 0;
                        popVerts[vi++] = 0;
                        popVerts[vi++] = (float)TextureArray::CLOUD_LAYER;
                        popVerts[vi++] = 1;
                    };
                    float cx[8] = {x - e, x - e, x + e, x + e, x - e, x - e, x + e, x + e};
                    float cy[8] = {y - e, y + e, y + e, y - e, y - e, y + e, y + e, y - e};
                    float cz[8] = {z - e, z - e, z - e, z - e, z + e, z + e, z + e, z + e};
                    int edges[12][2] = {{0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6},
                                        {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
                    for (auto& edge : edges) {
                        addVert(cx[edge[0]], cy[edge[0]], cz[edge[0]]);
                        addVert(cx[edge[1]], cy[edge[1]], cz[edge[1]]);
                    }

                    glBindBuffer(GL_ARRAY_BUFFER, highlightVBO);
                    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(popVerts), popVerts);

                    billboardShader.use();
                    billboardShader.setMat4("projection", projection);
                    billboardShader.setMat4("view", player.getViewMatrix());
                    billboardShader.setMat4("model", glm::mat4(1.0f));
                    billboardShader.setVec3("tintColor", glm::vec3(bright));
                    glDisable(GL_CULL_FACE);
                    glLineWidth(3.0f);

                    glBindVertexArray(highlightVAO);
                    glDrawArrays(GL_LINES, 0, 24);
                    glBindVertexArray(0);

                    glEnable(GL_CULL_FACE);
                    glLineWidth(2.0f);
                }
            }

            g_webbench.lap(webbench::Section::Effects);
            // First-person hand: the held item (or the bare arm) in view
            // space, posed as Minecraft's ItemInHandRenderer does
            // (held_item_pose.h), lit by the environment at the eye.
            {
                glm::vec3 armTint = lightTintFor(lightLevelsAt(cameraPos));
                // The hand keeps its spot on screen at any aspect ratio and FOV:
                // it has its own fixed-FOV projection, and its X offset follows
                // the aspect.
                float aspect = (float)windowWidth / (float)windowHeight;
                glm::mat4 handProjection = heldpose::handProjection(aspect);
                float swing = player.getSwingProgress();

                glClear(GL_DEPTH_BUFFER_BIT);
                billboardShader.use();
                billboardShader.setMat4("projection", handProjection);
                billboardShader.setMat4("view", glm::mat4(1.0f));
                billboardShader.setVec3("tintColor", armTint);

                block_type heldType = player.getSelectedBlockType();
                glDisable(GL_CULL_FACE);
                bool uprightSprite = false;
                const char* spritePath = heldSpritePath(player.getSelectedItem(), uprightSprite);
                if (spritePath || heldType == TORCH) {
                    // Tools, flowers and the torch: the sprite (extruded into a
                    // pixel slab) or the 3D torch, in the fist at the lower
                    // right — tools diagonally, blade / head toward the upper
                    // left, flowers and the torch upright. No arm is drawn (as
                    // in Minecraft); attacks play Minecraft's swing.
                    HeldItemModel* spriteModel = spritePath ? &itemModel(spritePath) : nullptr;
                    if (!spriteModel || spriteModel->load(spritePath)) {
                        bool upright = uprightSprite || heldType == TORCH;
                        glm::mat4 m = heldpose::itemHand(swing, aspect) * heldpose::spriteDisplay(upright);
                        if (spriteModel) {
                            spriteModel->draw(handProjection, m, ItemShading{armTint});
                            billboardShader.use(); // restore for the rest of this pass
                        } else {
                            // Torch: the stick stands where the torch sprite's
                            // does (centered, foot at the bottom; the model is in
                            // blocks, the sprite in pixels), full-bright since it
                            // gives light.
                            m = glm::translate(m, glm::vec3(8.0f, 0.0f, 0.0f));
                            m = glm::scale(m, glm::vec3(16.0f));
                            torchModel.drawView(billboardShader, m, glm::vec3(1.0f),
                                                torch::tipColor(glfwGetTime()));
                            billboardShader.setVec3("tintColor", armTint);
                        }

                        // Held torch: flame flicker + smoke just above its tip,
                        // drawn in this view-space pass so it stays on the torch.
                        if (heldType == TORCH && w && w->particles) {
                            static double lastHandFlame = 0.0;
                            static int handFlames = 0;
                            double now = glfwGetTime();
                            glm::vec3 tip = glm::vec3(m * glm::vec4(0.0f, torch::STICK_HEIGHT + 0.03f, 0.0f, 1.0f));
                            if (now - lastHandFlame > 0.05) {
                                lastHandFlame = now;
                                w->particles->spawnHeldTorchFlame(tip, ++handFlames % 6 == 0);
                            }
                            glDepthMask(GL_FALSE);
                            glEnable(GL_BLEND);
                            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                            w->particles->render(billboardShader, glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, -1.0f), true);
                            glDisable(GL_BLEND);
                            glDepthMask(GL_TRUE);
                            billboardShader.setMat4("model", glm::mat4(1.0f));
                            billboardShader.setFloat("glowMode", 0.0f);
                            billboardShader.setVec3("tintColor", armTint);
                        }
                    }
                } else if (heldType == AIR) {
                    // Empty hand: the right arm reaching in from the lower right
                    // (armVAO is a 0.3 x 0.8 x 0.3 box; emptyArm wants +-1).
                    glm::mat4 armM = heldpose::emptyArm(swing, aspect);
                    armM = glm::scale(armM, glm::vec3(1.0f / 0.15f, 1.0f / 0.4f, 1.0f / 0.15f));
                    billboardShader.setMat4("model", armM);
                    TextureArray::bind();
                    glBindVertexArray(armVAO);
                    glDrawElements(GL_TRIANGLES, 36, GL_UNSIGNED_INT, nullptr);
                } else {
                    // Held block: a small cube in the fist at the lower right,
                    // turned and tipped so three faces show (heldBlockVAO is a
                    // 2 * HELD_BLOCK_HALF cube, blockDisplay wants a unit one).
                    if (heldType != lastHeldBlock) buildHeldBlockMesh(heldType);
                    glm::mat4 blockModel = heldpose::itemHand(swing, aspect) * heldpose::blockDisplay();
                    blockModel = glm::scale(blockModel, glm::vec3(1.0f / (2.0f * HELD_BLOCK_HALF)));
                    billboardShader.setMat4("model", blockModel);
                    TextureArray::bind();
                    glBindVertexArray(heldBlockVAO);
                    glDrawElements(GL_TRIANGLES, 36, GL_UNSIGNED_INT, nullptr);
                }
                glBindVertexArray(0);
                glEnable(GL_CULL_FACE);
            }

            g_webbench.lap(webbench::Section::Hand);
            // On fire: flickering flame tongues rising from the bottom edge.
            if (currentState == GameState::Playing && player.isOnFire() && !player.isDead()) {
                uiRenderer.begin(windowWidth, windowHeight);
                constexpr int TONGUES = 24;
                float tw = (float)windowWidth / TONGUES;
                float t = (float)glfwGetTime();
                for (int i = 0; i < TONGUES; i++) {
                    float flick = 0.5f + 0.5f * std::sin(t * 9.0f + (float)i * 2.17f) * std::sin(t * 5.3f + (float)i);
                    float h = (float)windowHeight * (0.12f + 0.16f * flick);
                    float x = (float)i * tw;
                    uiRenderer.drawRect(x, (float)windowHeight - h, tw + 1.0f, h,
                                        glm::vec4(1.0f, 0.45f, 0.05f, 0.35f));
                    uiRenderer.drawRect(x + tw * 0.2f, (float)windowHeight - h * 0.6f, tw * 0.6f, h * 0.6f,
                                        glm::vec4(1.0f, 0.85f, 0.25f, 0.35f));
                }
                uiRenderer.end();
            }

            // Damage flash: brief red full-screen tint after the player is hurt.
            if (currentState == GameState::Playing) {
                float flash = player.getHurtFlash();
                if (flash > 0.0f) {
                    uiRenderer.begin(windowWidth, windowHeight);
                    uiRenderer.drawRect(0, 0, (float)windowWidth, (float)windowHeight,
                                        glm::vec4(0.75f, 0.0f, 0.0f, 0.35f * flash));
                    uiRenderer.end();
                }
            }

            // Crosshair (Minecraft-style: inverted colors, centered cross)
            if (currentState == GameState::Playing && !player.isDead()) {
                float cx = std::floor(windowWidth / 2.0f);
                float cy = std::floor(windowHeight / 2.0f);
                constexpr float arm = 8.0f; // arm length
                constexpr float t = 2.0f;   // thickness
                float ht = t / 2.0f;
                uiRenderer.begin(windowWidth, windowHeight);
                glBlendFunc(GL_ONE_MINUS_DST_COLOR, GL_ONE_MINUS_SRC_COLOR);
                // Vertical bar
                uiRenderer.drawRect(cx - ht, cy - arm, t, arm * 2, glm::vec4(1.0f));
                // Horizontal bar (exclude center overlap)
                uiRenderer.drawRect(cx - arm, cy - ht, arm - ht, t, glm::vec4(1.0f));
                uiRenderer.drawRect(cx + ht, cy - ht, arm - ht, t, glm::vec4(1.0f));
                uiRenderer.end();
            }

            // Hotbar
            if (currentState == GameState::Playing) {
                constexpr float SLOT_SIZE = 40.0f;
                constexpr float SLOT_PAD = 2.0f;
                constexpr float BAR_PAD = 4.0f;
                constexpr int HSIZE = Player::HOTBAR_SIZE;
                float totalW = HSIZE * SLOT_SIZE + (HSIZE - 1) * SLOT_PAD + BAR_PAD * 2;
                float barX = (windowWidth - totalW) / 2.0f;
                float barY = windowHeight - SLOT_SIZE - BAR_PAD * 2 - 10.0f;

                uiRenderer.begin(windowWidth, windowHeight);
                // Background
                uiRenderer.drawRect(barX, barY, totalW, SLOT_SIZE + BAR_PAD * 2, glm::vec4(0.0f, 0.0f, 0.0f, 0.5f));
                const PlayerInventory& inv = player.getInventory();
                int sel = player.getSelectedSlot();
                for (int i = 0; i < HSIZE; i++) {
                    float sx = barX + BAR_PAD + i * (SLOT_SIZE + SLOT_PAD);
                    float sy = barY + BAR_PAD;
                    // Slot background
                    glm::vec4 slotColor =
                        (i == sel) ? glm::vec4(1.0f, 1.0f, 1.0f, 0.4f) : glm::vec4(0.3f, 0.3f, 0.3f, 0.4f);
                    uiRenderer.drawRect(sx, sy, SLOT_SIZE, SLOT_SIZE, slotColor);
                    // Item icon (block top face) and stack count — skip empty slots
                    const ItemStack& stack = inv.slots[i];
                    if (!stack.empty()) {
                        GLuint tex = TextureArray::itemIcon(stack.id);
                        if (tex) {
                            uiRenderer.drawTexturedRect(sx + 4, sy + 4, SLOT_SIZE - 8, SLOT_SIZE - 8, tex, 0, 0, 1, 1);
                        }
                        if (stack.count > 1) {
                            std::string count = std::to_string(stack.count);
                            uiRenderer.drawTextShadow(count, sx + SLOT_SIZE - 2 - uiRenderer.textWidth(count, 1.5f),
                                                      sy + SLOT_SIZE - 14, 1.5f);
                        }
                    }
                    // Slot number
                    std::string num = std::to_string((i + 1) % 10);
                    uiRenderer.drawTextShadow(num, sx + 2, sy + 2, 1.0f);
                }
                if (showCoordinates) {
                    // Block containing the feet (block N spans [N-0.5, N+0.5)).
                    glm::ivec3 b = glm::ivec3(glm::floor(player.getFeetPosition() + glm::vec3(0.5f)));
                    std::string pos =
                        "Position: " + std::to_string(b.x) + ", " + std::to_string(b.y) + ", " + std::to_string(b.z);
                    uiRenderer.drawTextShadow(pos, 8.0f, 8.0f, 2.0f);
                }
                // Health: 10 hearts just above the hotbar's left edge
                // (Survival only; Creative players can't be hurt).
                if (player.isSurvival()) {
                    drawHearts(uiRenderer, barX, barY - 22.0f, player.getHealth().health, player.getHurtFlash(),
                               glfwGetTime());
                    // Food: 10 drumsticks above the hotbar's right edge.
                    drawFood(uiRenderer, barX + totalW, barY - 22.0f, player.getHunger().food,
                             player.getHunger().saturation, glfwGetTime());
                }
                // Debug-spawner toast, fading out over 2 s.
                double toastAge = glfwGetTime() - g_toastTime;
                if (toastAge < 2.0) {
                    float a = (float)std::min(1.0, (2.0 - toastAge) * 2.0);
                    float tw = uiRenderer.textWidth(g_toastText, 2.0f);
                    uiRenderer.drawTextShadow(g_toastText, (windowWidth - tw) / 2.0f, barY - 60.0f, 2.0f,
                                              glm::vec4(1.0f, 1.0f, 1.0f, a));
                }
                if (g_chat) g_chat->draw(uiRenderer, windowWidth, windowHeight, glfwGetTime());
                uiRenderer.end();
            }

            // Inventory overlay (rendered over hotbar)
            if (currentState == GameState::Playing && inventory.isOpen() && !player.isDead()) {
                inventory.draw(uiRenderer, windowWidth, windowHeight, window, player);
            }

            // Death screen: free the cursor on the frame the player dies;
            // Respawn puts them back at the world spawn with full health.
            static bool wasDead = false;
            static double deathTime = 0.0;
            bool deadNow = currentState == GameState::Playing && player.isDead();
            if (deadNow && !wasDead) {
                if (inventory.isOpen()) inventory.close(player, w);
                // Survival deaths spill everything, as in Minecraft.
                if (player.isSurvival()) player.spillInventory(w);
                glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_NORMAL);
                deathTime = glfwGetTime();
            }
            wasDead = deadNow;
            // The 1 s grace stops a held attack click (the cursor is recentred
            // over the button) from respawning instantly.
            if (deadNow && menu.drawDeathScreen(uiRenderer, windowWidth, windowHeight, window) &&
                glfwGetTime() - deathTime > 1.0) {
                bool spawnLoaded = false;
                glm::vec3 spawnEye = worldSpawnEye(spawnLoaded);
                // Spawn chunk not loaded (died far away): hover there until
                // it streams in, then stand on the ground (g_placeAtSpawn).
                if (!spawnLoaded) {
                    player.getCamera().setWalkMode(false);
                    g_placeAtSpawn = true;
                }
                player.respawn(spawnEye);
                glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_DISABLED);
                player.resetMouseState();
                player.consumeMouseButtons();
                wasDead = false;
            }

            // Pause menu overlay (rendered after the world)
            if (currentState == GameState::Paused) {
                GameState next = menu.drawPauseMenu(uiRenderer, windowWidth, windowHeight, window);
                if (next == GameState::Playing) {
                    glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_DISABLED);
                    player.resetMouseState();
                    player.consumeMouseButtons();
                    menu.startMusic();
                }
                if (next == GameState::Settings) {
                    gameSettings.save(SETTINGS_PATH);
                    syncToPersistentStorage();
                    applySettings();
                }
                if (next == GameState::MainMenu) {
                    if (saveCurrentWorld()) std::cout << "World saved" << std::endl;

                    glfwSetInputMode(window, CURSOR_MODE, GLFW_CURSOR_NORMAL);
                    menu.stopMusic();
                    menu.startMenuMusic();
                }
                currentState = next;
            }

#ifndef __EMSCRIPTEN__
            if (shot.enabled() && currentState == GameState::Playing && w) {
                // Staged capture: pin the camera, set the time and the held
                // item, let chunks stream in, then save `frames` frames 50 ms
                // apart as binary PPM and quit.
                static int shotFrame = 0, shotsTaken = 0;
                static double lastShot = 0.0;
                ++shotFrame;
                if (shotFrame == 1) {
                    double now = netSession.syncedTime(glfwGetTime());
                    netSession.advanceClock(daycycle::secondsUntil(now, shot.night ? daycycle::MIDNIGHT : daycycle::NOON));
                    if (shot.item != 0) {
                        auto& inv = player.getInventory();
                        inv.slots[(size_t)player.getSelectedSlot()] = {static_cast<ItemId>(shot.item), 1};
                    }
                }
                if (shot.hasPose) {
                    // Fly in place: no gravity, no drift.
                    player.getCamera().setWalkMode(false);
                    player.getCamera().setPosition(shot.eye);
                    player.getCamera().resetMotion();
                    player.setYawPitch(shot.yaw, shot.pitch);
                }
                double now = glfwGetTime();
                if (shotFrame > ScreenshotOptions::SETTLE_FRAMES && now - lastShot >= 0.05) {
                    lastShot = now;
                    int fbw = 0, fbh = 0;
                    glfwGetFramebufferSize(window, &fbw, &fbh);
                    std::vector<unsigned char> px((size_t)fbw * fbh * 3);
                    glPixelStorei(GL_PACK_ALIGNMENT, 1);
                    glReadPixels(0, 0, fbw, fbh, GL_RGB, GL_UNSIGNED_BYTE, px.data());
                    char name[32];
                    std::snprintf(name, sizeof name, "/shot_%03d.ppm", shotsTaken);
                    std::ofstream out(shot.dir + name, std::ios::binary);
                    out << "P6\n" << fbw << " " << fbh << "\n255\n";
                    for (int y = fbh - 1; y >= 0; --y)
                        out.write(reinterpret_cast<const char*>(px.data() + (size_t)y * fbw * 3),
                                  (std::streamsize)fbw * 3);
                    if (++shotsTaken >= shot.frames) glfwSetWindowShouldClose(window, GLFW_TRUE);
                }
            }
#endif
            g_webbench.lap(webbench::Section::Ui);
            if (g_webbench.active()) {
                webbenchJsEndFrame();
                if (g_webbench.control(netSession)) {
#ifndef __EMSCRIPTEN__
                    glfwSetWindowShouldClose(window, GLFW_TRUE);
#endif
                }
            }
            {
                ZoneScopedN("glfwSwapBuffers");
                glfwSwapBuffers(window);
            }
            {
                ZoneScopedN("glfwPollEvents");
                glfwPollEvents();
            }
            g_webbench.endFrame();
            FrameMark;
        }; // end mainLoopBody lambda

#ifdef __EMSCRIPTEN__
        // Wrap the lambda for emscripten_set_main_loop_arg
        static auto loopRef = mainLoopBody;
        emscripten_set_main_loop_arg([](void*) { loopRef(); }, nullptr, 0, true);
    } // close scope block (emscripten_set_main_loop_arg never returns)
    return 0;
}
#else
        while (!glfwWindowShouldClose(window)) {
            mainLoopBody();
        }

        // Save world on exit
        if (saveCurrentWorld()) std::cout << "World saved" << std::endl;

        shaderProgram.destroy();
    }                      // world and shaderProgram destroyed here, while GL context is still valid
    player.destroyAudio(); // before menu destroys the audio engine
    g_menu->destroy();
    g_uiRenderer->destroy();
cleanup:
    if (headlessFBO) {
        glDeleteFramebuffers(1, &headlessFBO);
        glDeleteTextures(1, &headlessColor);
        glDeleteRenderbuffers(1, &headlessDepth);
    }
    TextureArray::destroyLayerTextures();
    TextureArray::destroy();

    glfwDestroyWindow(window);
    std::cout << "Window destroyed" << std::endl;
    glfwTerminate();
    std::cout << "GLFW terminated" << std::endl;
    return 0;
}
#endif