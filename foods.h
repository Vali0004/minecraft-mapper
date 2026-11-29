// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

// Spice of Life food planner: which foods each player hasn't eaten yet but could make right now from what
// their team holds, with the machines their team owns, and in how many steps. needs texture-dump's foods.json,
// recipes.json and gt_machine_maps.json. item keys are "mod:name:damage", fluids "fluid:name"

// a holder of items: a team, or "player:<name>" for a player in no team
struct FoodGroup {
  std::map<std::string, int64_t> held;  // what's in its claimed chunks' containers and its members' inventories
  std::vector<int> machines;            // GregTech mIDs of its machines, in its claimed chunks
  // fluids it makes without a recipe, free like water: steam when it has a boiler
  std::set<std::string> free_fluids;
  // other mods' stations it has, whose recipes it can then use: "tconstruct" (a smeltery)
  std::set<std::string> stations;
  // what its Logistics Pipes crafting modules make by themselves: result -> the ingredients they're set up with
  std::map<std::string, std::vector<std::string>> automated;
};

struct FoodPlayer {
  std::string name, team, group;
  std::set<std::string> eaten;  // Spice of Life's FullHistory, what /foodlist counts
};

struct FoodSnapshot {
  std::map<std::string, FoodGroup> groups;
  std::vector<FoodPlayer> players;
};

// display name of an item key that isn't a food, from the exporter's items.json
using FoodNamer = std::function<std::string(const std::string &key)>;

bool foods_load(const std::filesystem::path &dump_dir, FoodNamer namer);
bool foods_loaded();
// where things come from besides recipes: per item key, its loot bags and quest rewards ("loot bag: Tier 1 LV",
// "quest: Something From Nothing")
void foods_set_sources(std::map<std::string, std::vector<std::string>> sources);
size_t foods_total();
// called by every container scrape, the solve runs only when the page asks
void foods_update(FoodSnapshot s);
// the page's data, solved for the latest snapshot (cached until the next one)
std::string foods_state_json();
// prometheus lines from the last solve (foods_craftable, foods_craftable_not_eaten, foods_next_steps), refreshing it
// in the background when the snapshot changed
std::string foods_metrics();
extern const char foods_html[];

// the recipe search page: items matching a name, every recipe making one, and a group's thriftiest route to it
std::string recipes_search_json(const std::string &query);
std::string recipes_groups_json();
// force: a recipe id to route through instead of the thriftiest, -1 for none
// qty: how much to plan for (items, or mB of a fluid), 0 for one item or 1000 mB
// banned: fingerprints of recipes turned off on the page, never used
std::string recipes_item_json(const std::string &key, const std::string &group, int force = -1, double qty = 0,
                              const std::set<std::string> &banned = {});
// the most of `to` one `from` can become, per first recipe, with any machine and with the group's
std::string recipes_convert_json(const std::string &from, const std::string &to, const std::string &group,
                                 const std::set<std::string> &banned = {});
extern const char recipes_html[];
// texture-dump's item_icons.png, empty without one
const std::string &recipes_icons_png();
