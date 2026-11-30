#pragma once

#include "cube.h"
#include "inventory_model.h"
#include "recipes.h"
#include "item.h"
#include "ui_renderer.h"
#include "player.h"
#include <GLFW/glfw3.h>
#include <string>

class World;

// The E screen. Creative: a palette of every item; clicking one puts it in
// the selected hotbar slot. Survival: the player's 40 slots, moved around
// with a stack carried on the cursor (Minecraft's click rules, see
// clickSlot in inventory_model.h), and a 2×2 crafting grid. A crafting
// table opens the same screen with a 3×3 grid, in either mode.
class Inventory {
  public:
    bool isOpen() const { return open; }
    void toggle(Player& player, World* world) {
        if (open) {
            close(player, world);
        } else {
            open = true;
            tableMode = false;
            craft.size = 2;
            ignoreHeldButtons();
        }
    }
    void openCraftingTable() {
        open = true;
        tableMode = true;
        craft.size = 3;
        ignoreHeldButtons(); // the right-click that opened it isn't a slot click
    }
    // Puts a carried stack and the crafting grid back into the inventory;
    // what doesn't fit is thrown on the ground.
    void close(Player& player, World* world);

    // Draw the inventory overlay and handle mouse interaction.
    void draw(UIRenderer& ui, int windowW, int windowH, GLFWwindow* window, Player& player);

    static const char* itemName(ItemId id);

  private:
    void ignoreHeldButtons() {
        leftWasPressed = true;
        rightWasPressed = true;
    }
    bool open = false;
    bool leftWasPressed = false;
    bool rightWasPressed = false;
    int hoveredBlock = -1;
    ItemStack cursor; // stack being carried (Survival)
    CraftingGrid craft;
    bool tableMode = false; // opened from a crafting table (3×3)

    void drawCreative(UIRenderer& ui, int windowW, int windowH, double mx, double my, bool clicked, Player& player);
    void drawSurvival(UIRenderer& ui, int windowW, int windowH, double mx, double my, bool leftClick,
                      bool rightClick, bool shift, Player& player);

    // Creative palette.
    static constexpr ItemId ITEMS[] = {
        GRASS,
        DIRT,
        STONE,
        COBBLESTONE,
        COAL_ORE,
        IRON_ORE,
        DIAMOND_ORE,
        BEDROCK,
        WATER,
        LAVA,
        SAND,
        GRAVEL,
        CLAY,
        GLOWSTONE,
        WOOD,
        SPRUCE_LOG,
        BIRCH_LOG,
        ACACIA_LOG,
        JUNGLE_LOG,
        PLANKS,
        LEAVES,
        SPRUCE_LEAVES,
        BIRCH_LEAVES,
        ACACIA_LEAVES,
        RED_AUTUMN_LEAVES,
        ORANGE_AUTUMN_LEAVES,
        JUNGLE_LEAVES,
        SNOW,
        SNOW_LAYER,
        ICE,
        CACTUS,
        FERN,
        OXEYE_DAISY,
        CORNFLOWER,
        BLUE_ORCHID,
        VINE,
        DOUBLE_TALL_GRASS,
        LARGE_FERN,
        TNT,
        CRAFTING_TABLE,
        OBSIDIAN,
        TORCH,
        PODZOL,
        MOSSY_COBBLESTONE,
        SANDSTONE,
        DEAD_BUSH,
        COARSE_DIRT,
        ITEM_STICK,
        ITEM_COAL,
        ITEM_WOODEN_PICKAXE,
        ITEM_WOODEN_AXE,
        ITEM_WOODEN_SHOVEL,
        ITEM_WOODEN_SWORD,
        ITEM_STONE_PICKAXE,
        ITEM_STONE_AXE,
        ITEM_STONE_SHOVEL,
        ITEM_STONE_SWORD,
        ITEM_IRON_INGOT,
        ITEM_IRON_PICKAXE,
        ITEM_IRON_AXE,
        ITEM_IRON_SHOVEL,
        ITEM_IRON_SWORD,
        ITEM_DIAMOND,
        ITEM_DIAMOND_PICKAXE,
        ITEM_DIAMOND_AXE,
        ITEM_DIAMOND_SHOVEL,
        ITEM_DIAMOND_SWORD,
        ITEM_FLINT,
        ITEM_FLINT_AND_STEEL,
        ITEM_APPLE,
        ITEM_RAW_PORKCHOP,
        ITEM_RAW_BEEF,
        ITEM_RAW_CHICKEN,
        ITEM_RAW_MUTTON,
    };
    static constexpr int NUM_ITEMS = sizeof(ITEMS) / sizeof(ITEMS[0]);
    static constexpr int GRID_COLS = 9;
};
