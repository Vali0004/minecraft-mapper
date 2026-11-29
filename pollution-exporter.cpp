// SPDX-License-Identifier: MPL-2.0
#include <arpa/inet.h>
#include <assert.h>
#include <ctype.h>
#include <iostream>
#include <stdio.h>
#include <string.h>
#include <string>
#include <thread>
#include <unistd.h>

#include "utils.h"
#include "foods.h"
#include "metrics_http.h"
#include "nbt.h"
#include "nbt_tree.h"

#include <chrono>
#include <cmath>
#include <cstdarg>
#include <map>
#include <functional>
#include <mutex>
#include <set>
#include <regex>
#include <tuple>
#include <nlohmann/json.hpp>
#include <sys/stat.h>

using namespace std;
using namespace filesystem;
using json = nlohmann::json;

template <typename F> void for_each_file_matching_pattern(const path dir, const regex pattern, F func) {
  filesystem::directory_iterator i{dir};
  smatch matches;
  for (auto &ent : i) {
    if (ent.is_regular_file()) {
      const auto &name = ent.path().stem().string();
      if (regex_search(name, matches, pattern)) {
        func(ent.path(), matches);
      }
    }
  }
}

// GTNH stores pollution in the `dim/gregtech/Pollution.X.Z.dat` files
// the first 3 bytes are a header, containing the magic# (always 0), the version (0), and if the first element is default or not
// it then stores alternating sets of "default value" and "non default value"
// a "default value" is just a 16bit number, saying the next N entries are the default (0 pollution)
// a "non default value" is a 16bit count, and then N 32bit numbers, for the pollution ammounts
// the file contains a total of 4096 entries, which map to a 64x64 chunk grid
template <typename F> void parse_pollution_file(int x, int z, const path p, F func) {
  const string data = readFile(p);
  if (data.size() < 3) throw runtime_error("file too short");
  const uint8_t *raw = (const uint8_t*)data.data();
  uint8_t nullRange = raw[2];
  size_t ptr = 3;
  uint32_t map[4096] = {};
  int ptr2 = 0;
  while (ptr + 2 <= data.size()) {
    uint16_t length = ntohs(*(uint16_t*)(raw + ptr));
    ptr += 2;
    if (ptr2 + length > 4096) throw runtime_error("too many entries");
    if (nullRange) {
      ptr2 += length;
    } else {
      if (ptr + length * 4 > data.size()) throw runtime_error("truncated");
      for (int i=0; i<length; i++) {
        map[ptr2++] = ntohl(*(uint32_t*)(raw + ptr));
        ptr += 4;
      }
    }
    nullRange = !nullRange;
  }
  if (ptr2 != 4096) throw runtime_error("expected 4096 entries, got " + to_string(ptr2));
  for (int i=0; i<4096; i++) {
    if (map[i] != 0) {
      func((i / 64) + (x * 64), (i % 64) + (z * 64), map[i]);
    }
  }
}

// GT5u default thresholds (gregtech.cfg, Pollution section)
static const struct { const char *name; uint32_t limit; } pollution_thresholds[] = {
  {"smog", 500000},
  {"poison", 750000},
  {"vegetation", 1000000},
  {"sour_rain", 2000000},
};

struct DimPollution {
  uint64_t total = 0;
  uint32_t max = 0;
  uint64_t chunks = 0;
  uint64_t over[4] = {};
};

static void fmt(string &out, const char *f, ...) __attribute__((format(printf, 2, 3)));
static void fmt(string &out, const char *f, ...) {
  char line[512];
  va_list ap;
  va_start(ap, f);
  vsnprintf(line, sizeof(line), f, ap);
  va_end(ap);
  out += line;
}

// prometheus label values must escape \ " and newlines
static string esc(const string &in) {
  string o;
  for (char c : in) {
    if (c == '\\' || c == '"') { o += '\\'; o += c; }
    else if (c == '\n') o += "\\n";
    else o += c;
  }
  return o;
}

void collect_pollution(const path savepath, string &out) {
  string chunks;
  map<int, DimPollution> dims;
  uint64_t errors = 0;
  for_each_dimension(savepath, [&](path directory, int dimension) -> void {
    directory /= "gregtech";
    if (!exists(directory)) return;
    DimPollution &d = dims[dimension];
    for_each_file_matching_pattern(directory, regex("^Pollution\\.([-0-9]+)\\.([-0-9]+)$"), [&](path p, smatch matches) -> void {
      int x = atoi(matches[1].str().c_str());
      int z = atoi(matches[2].str().c_str());
      try {
        parse_pollution_file(x, z, p, [&](int cx, int cz, uint32_t v) {
          fmt(chunks, "chunk_pollution{dim=\"%d\",x=\"%d\",z=\"%d\"} %u\n", dimension, cx, cz, v);
          d.total += v;
          d.max = max(d.max, v);
          d.chunks++;
          for (int t = 0; t < 4; t++)
            if (v >= pollution_thresholds[t].limit) d.over[t]++;
        });
      } catch (const exception &e) {
        errors++;
        fprintf(stderr, "failed to parse %s: %s\n", p.c_str(), e.what());
      }
    });
  });

  out += "# HELP chunk_pollution GregTech pollution per chunk\n# TYPE chunk_pollution gauge\n";
  out += chunks;
  out += "# HELP pollution_total Sum of pollution over all chunks in a dimension\n# TYPE pollution_total gauge\n";
  for (auto &[dim, d] : dims) fmt(out, "pollution_total{dim=\"%d\"} %lu\n", dim, d.total);
  out += "# HELP pollution_max Highest chunk pollution in a dimension\n# TYPE pollution_max gauge\n";
  for (auto &[dim, d] : dims) fmt(out, "pollution_max{dim=\"%d\"} %u\n", dim, d.max);
  out += "# HELP pollution_polluted_chunks Chunks with non-zero pollution\n# TYPE pollution_polluted_chunks gauge\n";
  for (auto &[dim, d] : dims) fmt(out, "pollution_polluted_chunks{dim=\"%d\"} %lu\n", dim, d.chunks);
  out += "# HELP pollution_chunks_over_threshold Chunks at or above a GT pollution effect threshold (default config values)\n# TYPE pollution_chunks_over_threshold gauge\n";
  for (auto &[dim, d] : dims)
    for (int t = 0; t < 4; t++)
      fmt(out, "pollution_chunks_over_threshold{dim=\"%d\",effect=\"%s\",threshold=\"%u\"} %lu\n",
          dim, pollution_thresholds[t].name, pollution_thresholds[t].limit, d.over[t]);
  out += "# HELP pollution_parse_errors Pollution files that failed to parse on this scrape\n# TYPE pollution_parse_errors gauge\n";
  fmt(out, "pollution_parse_errors %lu\n", errors);
}

// world wide state from level.dat
void collect_world(const path savepath, string &out) {
  NbtTag level;
  try {
    level = loadGzipNbt(savepath / "level.dat");
  } catch (const exception &e) {
    fprintf(stderr, "failed to read level.dat: %s\n", e.what());
    return;
  }
  const NbtTag *data = level.get("Data");
  if (!data) return;
  const NbtTag *name = data->get("LevelName");
  string lname = esc(name ? name->s : "");

  struct { const char *metric, *key, *help; double scale; } fields[] = {
    {"world_time_ticks", "Time", "Total world ticks", 1},
    {"world_daytime_ticks", "DayTime", "Day time ticks, including skipped nights", 1},
    {"world_raining", "raining", "1 if raining", 1},
    {"world_thundering", "thundering", "1 if thundering", 1},
    {"world_rain_time_ticks", "rainTime", "Ticks until rain toggles", 1},
    {"world_thunder_time_ticks", "thunderTime", "Ticks until thunder toggles", 1},
    {"world_last_played_seconds", "LastPlayed", "Unix time of the last level.dat save", 0.001},
    {"world_spawn_x", "SpawnX", "World spawn X", 1},
    {"world_spawn_y", "SpawnY", "World spawn Y", 1},
    {"world_spawn_z", "SpawnZ", "World spawn Z", 1},
  };
  for (auto &f : fields) {
    if (!data->get(f.key)) continue;
    fmt(out, "# HELP %s %s\n# TYPE %s gauge\n%s{world=\"%s\"} %.17g\n",
        f.metric, f.help, f.metric, f.metric, lname.c_str(), data->num(f.key) * f.scale);
  }
  fmt(out, "# HELP world_day Current in-game day\n# TYPE world_day gauge\nworld_day{world=\"%s\"} %ld\n",
      lname.c_str(), (int64_t)data->num("DayTime") / 24000);

  // Random Things' blood moon, in data/Bloodmoon.dat: {data: {bloodMoon, forceBloodMoon}}, as of the last save
  path bloodmoon = savepath / "data" / "Bloodmoon.dat";
  if (exists(bloodmoon)) {
    try {
      NbtTag bm = loadGzipNbt(bloodmoon);
      const NbtTag *d = bm.get("data");
      if (d && d->get("bloodMoon")) {
        fmt(out, "# HELP world_blood_moon 1 while a Random Things blood moon is on, as of the last save\n# TYPE world_blood_moon gauge\nworld_blood_moon{world=\"%s\"} %g\n",
            lname.c_str(), d->num("bloodMoon"));
        fmt(out, "# HELP world_blood_moon_forced 1 when the next night is forced to be a blood moon (/bloodmoon)\n# TYPE world_blood_moon_forced gauge\nworld_blood_moon_forced{world=\"%s\"} %g\n",
            lname.c_str(), d->num("forceBloodMoon"));
      }
    } catch (const exception &e) {
      fprintf(stderr, "failed to read %s: %s\n", bloodmoon.c_str(), e.what());
    }
  }
}

// uuid -> name, from the server's usercache.json (next to the world dir)
static map<string, string> load_usercache(const path savepath) {
  map<string, string> names;
  for (path p : {savepath / "usercache.json", savepath.parent_path() / "usercache.json"}) {
    if (!exists(p)) continue;
    try {
      for (auto &e : json::parse(readFile(p)))
        names[e.value("uuid", "")] = e.value("name", "");
    } catch (const exception &e) {
      fprintf(stderr, "failed to parse %s: %s\n", p.c_str(), e.what());
    }
    break;
  }
  return names;
}

void collect_players(const path savepath, string &out) {
  const auto names = load_usercache(savepath);
  auto labels = [&](const string &uuid) {
    auto it = names.find(uuid);
    return "uuid=\"" + esc(uuid) + "\",name=\"" + esc(it == names.end() ? "" : it->second) + "\"";
  };

  // playerdata: live state as of the last save
  map<string, string> series;  // metric -> lines
  auto add = [&](const char *metric, const string &l, double v) {
    fmt(series[metric], "%s{%s} %.17g\n", metric, l.c_str(), v);
  };
  path pd = savepath / "playerdata";
  if (exists(pd)) {
    for (auto &ent : directory_iterator(pd)) {
      if (ent.path().extension() != ".dat") continue;
      const string uuid = ent.path().stem().string();
      NbtTag p;
      try {
        p = loadGzipNbt(ent.path());
      } catch (const exception &e) {
        fprintf(stderr, "failed to read %s: %s\n", ent.path().c_str(), e.what());
        continue;
      }
      string l = labels(uuid);
      const NbtTag *pos = p.get("Pos");
      if (pos && pos->list.size() == 3) {
        string pl = l + ",dim=\"" + to_string((int)p.num("Dimension")) + "\"";
        add("player_x", pl, pos->list[0].d);
        add("player_y", pl, pos->list[1].d);
        add("player_z", pl, pos->list[2].d);
      }
      add("player_dimension", l, p.num("Dimension"));
      // 1.7.10 stores health as both a short and a more precise float
      add("player_health", l, p.get("HealF") ? p.num("HealF") : p.num("Health"));
      add("player_food_level", l, p.num("foodLevel"));
      add("player_xp_level", l, p.num("XpLevel"));
      add("player_xp_total", l, p.num("XpTotal"));
      add("player_score", l, p.num("Score"));
      auto mtime = chrono::file_clock::to_sys(last_write_time(ent.path()));
      add("player_last_save_seconds", l, chrono::duration<double>(mtime.time_since_epoch()).count());
    }
  }
  const map<string, string> help = {
    {"player_x", "Player X position"}, {"player_y", "Player Y position"}, {"player_z", "Player Z position"},
    {"player_dimension", "Dimension the player is in"}, {"player_health", "Player health (20 = full)"},
    {"player_food_level", "Player hunger (20 = full)"}, {"player_xp_level", "Player XP level"},
    {"player_xp_total", "Player total XP"}, {"player_score", "Player score"},
    {"player_last_save_seconds", "Unix time the playerdata file was last written"},
  };
  for (auto &[metric, lines] : series) {
    fmt(out, "# HELP %s %s\n# TYPE %s gauge\n", metric.c_str(), help.at(metric).c_str(), metric.c_str());
    out += lines;
  }

  // stats/<uuid>.json: vanilla statistics. per-item stats are summed to keep cardinality sane
  path sd = savepath / "stats";
  if (!exists(sd)) return;
  string stat_lines, sum_lines;
  for (auto &ent : directory_iterator(sd)) {
    if (ent.path().extension() != ".json") continue;
    const string l = labels(ent.path().stem().string());
    json j;
    try {
      j = json::parse(readFile(ent.path()));
    } catch (const exception &e) {
      fprintf(stderr, "failed to parse %s: %s\n", ent.path().c_str(), e.what());
      continue;
    }
    map<string, double> sums;
    for (auto &[key, val] : j.items()) {
      if (!val.is_number() || key.rfind("stat.", 0) != 0) continue;
      string rest = key.substr(5);
      size_t dot = rest.find('.');
      if (dot != string::npos) {
        // stat.mineBlock.<id>, stat.craftItem.<id>, stat.useItem.<id>, ...
        sums[rest.substr(0, dot)] += val.get<double>();
      } else {
        fmt(stat_lines, "player_stat{%s,stat=\"%s\"} %.17g\n", l.c_str(), esc(rest).c_str(), val.get<double>());
      }
    }
    for (auto &[cat, v] : sums)
      fmt(sum_lines, "player_stat_items_total{%s,stat=\"%s\"} %.17g\n", l.c_str(), esc(cat).c_str(), v);
  }
  out += "# HELP player_stat Vanilla player statistic (stats/<uuid>.json), e.g. deaths, mobKills, playOneMinute (ticks), walkOneCm\n# TYPE player_stat gauge\n";
  out += stat_lines;
  out += "# HELP player_stat_items_total Per-item statistics summed over all items, e.g. mineBlock, craftItem, useItem\n# TYPE player_stat_items_total gauge\n";
  out += sum_lines;
}

// containers
//
// item stacks in tile entity inventories: any list right under the tile entity whose entries carry an item
// (chests' "Items", GregTech's "Inventory", Railcraft's "inv" and "invStructure"...: id, Damage, Count),
// Storage Drawers ("Slots": Item, Meta, Count) and Draconic Evolution's placed items (one compound per
// stack, "Item0", "Item1"...: id, Damage, Count). only chunks claimed with ServerUtilities count,
// so dungeon and village loot stays out, summed per team, dimension and item. a region file is only parsed
// again when it changed on disk

// texture-dump's items.json: registry name -> damage -> display name. without it items are named "mod:item:damage"
static map<string, map<int, string>> item_names;
// texture-dump's gt_machines.json: a GregTech machine's mID -> its display name
static map<int, string> gt_machine_names;
// texture-dump's coke_oven.json: Railcraft coke oven recipes, a coke oven only saves how far along it is
struct CokeRecipe {
  string output;  // registry name
  int output_damage = 0, output_count = 0, fluid_mb = 0, cook_ticks = 0;
  string fluid;
};
static map<pair<string, int>, CokeRecipe> coke_recipes;  // (input registry name, damage, 32767 = any) -> recipe

struct ItemKey {
  int id, damage;
  bool operator<(const ItemKey &o) const { return id != o.id ? id < o.id : damage < o.damage; }
};

struct Boiler {
  int x, y, z, tanks;
  string pressure;
  double heat, max_heat, steam_per_tick;
  bool burning;
  int64_t water, steam;
  map<ItemKey, int64_t> fuel_items;  // the firebox inventory: solid fuel waiting, a liquid firebox's containers
  map<string, int64_t> fuel_fluids;  // a liquid firebox's fuel tank (creosote, oil...)
};

// GregTech single block boilers, from GT 5.09.51's MTEBoiler and GT++'s MTEAdvancedBoilerBase:
// every 10 ticks, while mTemperature > 100 and there is water, a boiler makes half its
// getProductionPerSecond(), so above 100 it runs at its full rate. Solar boilers' output
// depends on config, calcification and sunlight, none of which is in the save.
struct GtBoilerSpec { int id; const char *name; int steam_per_second; int max_temperature; };
static const GtBoilerSpec gt_boilers[] = {
  { 100, "Small Coal Boiler", 120, 500 },
  { 101, "High Pressure Coal Boiler", 300, 1000 },
  { 102, "High Pressure Lava Boiler", 600, 1000 },
  { 105, "Simple Solar Boiler", -1, 500 },
  { 114, "High Pressure Solar Boiler", -1, 1000 },
  { 753, "Advanced Boiler [LV]", 750, 1250 },
  { 754, "Advanced Boiler [MV]", 1500, 1500 },
  { 755, "Advanced Boiler [HV]", 2250, 1750 },
};

struct GtBoiler {
  int x, y, z;
  string name;
  double temperature, max_temperature, steam_per_second;  // NaN steam_per_second: can't be worked out (solar)
  bool active;
  int64_t water, steam;
  map<ItemKey, int64_t> fuel_items;  // its inventory: fuel waiting, and ash
};

// block ids a miner's column walk needs, from the world's registry
struct MinerBlocks {
  int pipe = -1, tip = -1, bedrock = -1;
};

struct GtMiner {
  int x, y, z, radius;
  string machine;
  bool active, at_bedrock;
  double tip_y;  // NaN with no pipe down
  // with no pipe down: the bottom of an open shaft under it (NaN without one), what's in the shaft now
  // (sand that fell in after the pipe came out) can make this read higher than the miner went
  double shaft_bottom_y;
  const char *state;  // drilling, at_bedrock, retracted (no pipe, open shaft under it), idle
  int64_t pipes;  // mining pipe in its inventory, what it has left to go deeper with
};

// TConstruct casting tables and basins: the molten metal on them, the cast, and how far the casting is.
// castingDelay counts down from maxCastingDelay once the metal is poured
struct Casting {
  int x, y, z;
  string type, fluid;
  int64_t fluid_mb;
  double progress;  // 0..1, NaN when nothing is casting
  ItemKey cast{-1, 0}, result{-1, 0};
};

struct GtMachine {
  int x, y, z, id;
  bool active;
  double progress, max_progress, eu_stored, steam_stored, eu_per_tick;
  string fuel_fluid;
  int64_t fuel_mb = 0;
  map<ItemKey, int64_t> outputs;
};

struct CokeOven {
  int x, y, z;
  bool cooking;
  double cook_ticks, total_ticks, coke_per_second, creosote_mb_per_second;  // NaN when the recipe is unknown
  ItemKey input{-1, 0};
  string output;  // registry name of what it makes
};

// a Logistics Pipes crafting module: what it makes and from what
struct LpCraft {
  ItemKey out;
  vector<ItemKey> in;
};

struct ChunkContainers {
  vector<LpCraft> lp_crafts;
  map<ItemKey, int64_t> items;
  map<string, int64_t> tiles;  // tile entity id -> how many held items
  map<pair<string, string>, int64_t> fluids;  // (fluid, tile entity id) -> mB
  map<string, int64_t> item_fluids;  // fluid in stored items' GT.FluidContent tags
  vector<Boiler> boilers;
  vector<GtBoiler> gt_boilers;
  vector<GtMachine> gt_machines;
  vector<GtMiner> miners;
  vector<Casting> castings;
  vector<CokeOven> coke_ovens;
  vector<string> backpacks;  // Backpack mod UIDs in this chunk's containers, read at scrape time
  struct Size { int x, y, z; string type; int64_t bytes; };
  vector<Size> sizes;  // item NBT size of each container in it
};

struct RegionContainers {
  int64_t mtime = 0, size = -1;
  map<int, ChunkContainers> chunks;  // by index in the region, x + z * 32
  map<int, pair<int64_t, int64_t>> chunk_bytes;  // every chunk: (compressed, uncompressed) bytes
};

static mutex container_lock;
static map<string, RegionContainers> container_cache;

struct StackParse {
  int id = -1, damage = 0, slot = -1;
  int64_t count = 0;
  string id_name;  // an id saved as a registry name (OpenBlocks' /dev/null), resolved after the parse
};

struct FluidParse {
  string name;
  int64_t amount = 0;
};

struct TileParse {
  string id;
  map<string, StackParse> stacks;  // by "<list>/<i>" or "Item<i>"
  map<string, StackParse> outputs;  // GregTech's mOutputItem<i>: what the running recipe will make, not stored
  // stacks inside an item's own NBT ("<list>/<i>/tag/..."): what a backpack, /dev/null or toolbox in here holds,
  // keyed by the path of the compound holding id and Count
  map<string, StackParse> nested;
  vector<string> backpacks;  // Backpack mod UIDs, its contents live in backpacks/backpacks/<UID>.dat
  int64_t item_bytes = 0;  // serialized size of its item stacks, from the parser's spans
  // any compound holding FluidName and Amount, at any depth: Railcraft "tanks/<i>", GT "mFluid", a certus
  // quartz tank's root, TConstruct "Liquids/<i>"... keyed by the compound's path inside the tile entity
  map<string, FluidParse> fluids;
  map<string, double> numbers;  // the tile entity's own top level numbers (heat, pattern, master, x...)
  // Logistics Pipes modules ("slot<n>" in a chassis, the pipe's own module at the top): their item settings,
  // module -> list position -> (index, id, damage). a crafting module's is 0-8 ingredients and 9 the result
  map<string, map<int, array<int, 3>>> lp_items;
};

struct ChunkParse {
  map<int, TileParse> tiles;
  // the chunk's sections, for walking a miner's pipe: section index -> its Y and its NotEnoughIDs Blocks16
  // array (big endian ids, y z x order). the arrays point into the decompressed chunk, valid until the next one
  map<int, int> section_y;
  map<int, const uint8_t *> section_blocks;

  // block id at chunk local x z and world y, 0 (air) for a section that isn't there
  int block_at(int x, int y, int z) const {
    if (y < 0 || y > 255) return 0;
    for (auto &[i, sy] : section_y) {
      if (sy != (y >> 4)) continue;
      auto b = section_blocks.find(i);
      if (b == section_blocks.end()) return 0;
      const uint8_t *p = b->second + (((y & 15) * 256 + z * 16 + x) * 2);
      return (p[0] << 8) | p[1];
    }
    return 0;
  }
};

// "/Level/Sections/<i>/<field>" -> i and field
static bool section_field(const string &key, int &index, const char *&field) {
  static const char prefix[] = "/Level/Sections/";
  if (key.compare(0, sizeof(prefix) - 1, prefix) != 0) return false;
  char *end;
  index = strtol(key.c_str() + sizeof(prefix) - 1, &end, 10);
  if (*end != '/') return false;
  field = end + 1;
  return true;
}

static void tag7_section(const nbt_callbacks *cb, const string key, int size, const uint8_t *data) {
  int i;
  const char *field;
  if (section_field(key, i, field) && !strcmp(field, "Blocks16") && size == 8192) ((ChunkParse *)cb->state)->section_blocks[i] = data;
}

// "/Level/TileEntities/<n>/<list>/<i>/<field>" or ".../Item<i>/<field>", the stack and its field. only fields
// directly in the entry count, an item's own NBT ("<list>/<i>/tag/...", a backpack's contents) doesn't
static StackParse *stack_field(ChunkParse *c, const string &key, const char *&field) {
  static const char prefix[] = "/Level/TileEntities/";
  if (key.compare(0, sizeof(prefix) - 1, prefix) != 0) return nullptr;
  char *end;
  int te = strtol(key.c_str() + sizeof(prefix) - 1, &end, 10);
  if (*end != '/') return nullptr;
  const char *name = end + 1;
  const char *slash = strchr(name, '/');
  if (!slash) return nullptr;
  string stack;
  // GregTech's mOutputItem<i>/<field>, the running recipe's outputs, kept apart from stored items
  if (!strncmp(name, "mOutputItem", 11) && isdigit((unsigned char)name[11])) {
    for (const char *d = name + 11; d < slash; d++) if (!isdigit((unsigned char)*d)) return nullptr;
    field = slash + 1;
    if (strchr(field, '/')) return nullptr;
    return &c->tiles[te].outputs[string(name, slash - name)];
  }
  if (!strncmp(name, "Item", 4) && isdigit((unsigned char)name[4])) {
    // Item<i>/<field>
    for (const char *d = name + 4; d < slash; d++) if (!isdigit((unsigned char)*d)) return nullptr;
    stack.assign(name, slash - name);
    field = slash + 1;
  } else {
    // <list>/<i>/<field>
    const char *idx = slash + 1;
    char *after;
    strtol(idx, &after, 10);
    if (after == idx || *after != '/') return nullptr;
    stack.assign(name, after - name);
    field = after + 1;
  }
  if (strchr(field, '/')) return nullptr;
  return &c->tiles[te].stacks[stack];
}

// "/Level/TileEntities/<n>/<rest>" -> the tile entity and <rest>
static TileParse *tile_field(ChunkParse *c, const string &key, const char *&rest) {
  static const char prefix[] = "/Level/TileEntities/";
  if (key.compare(0, sizeof(prefix) - 1, prefix) != 0) return nullptr;
  char *end;
  int te = strtol(key.c_str() + sizeof(prefix) - 1, &end, 10);
  if (*end != '/') return nullptr;
  rest = end + 1;
  return &c->tiles[te];
}

// a FluidName or Amount: the compound around it is a fluid stack
static FluidParse *fluid_field(TileParse *te, const char *rest, const char *field) {
  const char *slash = strrchr(rest, '/');
  const char *last = slash ? slash + 1 : rest;
  if (strcmp(last, field) != 0) return nullptr;
  return &te->fluids[string(rest, slash ? slash - rest : 0)];
}

static void tile_number(const nbt_callbacks *cb, const string &key, double v) {
  const char *rest;
  TileParse *te = tile_field((ChunkParse *)cb->state, key, rest);
  if (!te) return;
  if (!strchr(rest, '/')) te->numbers[rest] = v;
  if (FluidParse *f = fluid_field(te, rest, "Amount")) f->amount = (int64_t)v;
}

static void tagf_tile(const nbt_callbacks *cb, const string key, double v) { tile_number(cb, key, v); }

// the bytes of each stored stack ("<list>/<i>" or "Item<i>" right under the tile entity), summed per tile entity
static void span_tile(const nbt_callbacks *cb, const string key, int bytes) {
  const char *rest;
  TileParse *te = tile_field((ChunkParse *)cb->state, key, rest);
  if (!te) return;
  const char *slash = strchr(rest, '/');
  bool stack;
  if (!slash) stack = !strncmp(rest, "Item", 4) && isdigit((unsigned char)rest[4]);
  else {
    // <list>/<i> with nothing after the index
    char *end;
    strtol(slash + 1, &end, 10);
    stack = end != slash + 1 && *end == 0;
  }
  if (!stack) return;
  // only stacks that really are items, the stack's fields were seen before its span
  auto st = te->stacks.find(rest);
  if (st != te->stacks.end() && st->second.id > 0) te->item_bytes += bytes;
}

// a field of a stack inside an item's NBT: "<...>/tag/<...>/<field>", the stack is everything before the field
static StackParse *nested_field(ChunkParse *c, const string &key, const char *&field) {
  const char *rest;
  TileParse *te = tile_field(c, key, rest);
  if (!te || !strstr(rest, "/tag/")) return nullptr;
  const char *slash = strrchr(rest, '/');
  field = slash + 1;
  return &te->nested[string(rest, slash - rest)];
}

// a Logistics Pipes module's settings: "<module>/items/<j>/<index|id|Damage>", <module> "slot<n>" or empty
static void lp_number(ChunkParse *c, const string &key, int64_t v) {
  const char *rest;
  TileParse *te = tile_field(c, key, rest);
  if (!te) return;
  const char *items = strstr(rest, "items/");
  if (!items || (items != rest && items[-1] != '/')) return;
  string module(rest, items == rest ? 0 : items - rest - 1);
  if (module.find('/') != string::npos) return;
  char *end;
  int j = strtol(items + 6, &end, 10);
  if (*end != '/') return;
  const char *field = end + 1;
  auto &e = te->lp_items[module].try_emplace(j, array<int, 3>{-1, -1, 0}).first->second;
  if (!strcmp(field, "index")) e[0] = v;
  else if (!strcmp(field, "id")) e[1] = v;
  else if (!strcmp(field, "Damage")) e[2] = v;
}

static void stack_number(const nbt_callbacks *cb, const string &key, int64_t v) {
  tile_number(cb, key, (double)v);
  lp_number((ChunkParse *)cb->state, key, v);
  {
    const char *field;
    if (StackParse *st = nested_field((ChunkParse *)cb->state, key, field)) {
      if (!strcmp(field, "id")) st->id = v;
      else if (!strcmp(field, "Damage")) st->damage = v;
      else if (!strcmp(field, "Count")) st->count = v;
      return;
    }
  }
  const char *field;
  StackParse *st = stack_field((ChunkParse *)cb->state, key, field);
  if (!st) return;
  if (!strcmp(field, "id") || !strcmp(field, "Item")) st->id = v;
  else if (!strcmp(field, "Damage") || !strcmp(field, "Meta")) st->damage = v;
  else if (!strcmp(field, "Count")) st->count = v;
  else if (!strcmp(field, "Slot") || !strcmp(field, "IntSlot")) st->slot = v;
}

static void tag1_stack(const nbt_callbacks *cb, const string key, uint8_t v) {
  int i;
  const char *field;
  if (section_field(key, i, field)) {
    if (!strcmp(field, "Y")) ((ChunkParse *)cb->state)->section_y[i] = (int8_t)v;
    return;
  }
  stack_number(cb, key, (int8_t)v);
}
static void tag2_stack(const nbt_callbacks *cb, const string key, uint16_t v) { stack_number(cb, key, (int16_t)v); }
static void tag3_stack(const nbt_callbacks *cb, const string key, int32_t v) { stack_number(cb, key, v); }
static void tag8_tile(const nbt_callbacks *cb, const string key, const string v) {
  const char *rest;
  TileParse *te = tile_field((ChunkParse *)cb->state, key, rest);
  if (!te) return;
  if (!strcmp(rest, "id")) te->id = v;
  if (FluidParse *f = fluid_field(te, rest, "FluidName")) f->name = v;
  if (strstr(rest, "/tag/")) {
    const char *slash = strrchr(rest, '/');
    if (!strcmp(slash + 1, "id")) te->nested[string(rest, slash - rest)].id_name = v;
    else if (!strcmp(slash + 1, "backpack-UID")) te->backpacks.push_back(v);
  }
}

// Railcraft boilers, from Railcraft 9.16's TileBoiler.patterns (the "pattern" a boiler saves indexes it) and
// SteamBoiler.convertSteam: every ticksPerCycle ticks, while heat >= 100, numTanks * heat / 500 water turns
// into 160 times as much steam, as far as the water lasts
static const struct { int width, height, ticks_per_cycle; const char *pressure; } railcraft_boilers[] = {
  { 3, 4, 8, "high" }, { 3, 3, 8, "high" }, { 3, 2, 8, "high" }, { 2, 3, 8, "high" }, { 2, 2, 8, "high" }, { 1, 1, 8, "high" },
  { 3, 4, 16, "low" }, { 3, 3, 16, "low" }, { 3, 2, 16, "low" }, { 2, 3, 16, "low" }, { 2, 2, 16, "low" }, { 1, 1, 16, "low" },
};

static void scan_region(const path &p, RegionContainers &r, const map<int, string> &ids, const map<string, int> &id_of,
                        const MinerBlocks &mb) {
  string data = readFile(p);
  if (data.size() < 8192) return;
  const uint8_t *d = (const uint8_t *)data.data();
  vector<uint8_t> buf(4 << 20);
  for (int i = 0; i < 1024; i++) {
    uint32_t loc = ntohl(*(const uint32_t *)(d + i * 4));
    size_t off = (size_t)(loc >> 8) * 4096;
    if (!off || off + 5 > data.size()) continue;
    uint32_t len = ntohl(*(const uint32_t *)(d + off));
    if (len < 2 || off + 4 + len > data.size() || d[off + 4] != 2) continue;  // 2 = zlib
    int got;
    while ((got = decompress(d + off + 5, len - 1, buf.data(), buf.size())) < 0 && buf.size() < (64u << 20)) buf.resize(buf.size() * 2);
    if (got <= 0) continue;
    r.chunk_bytes[i] = {len - 1, got};

    ChunkParse chunk;
    nbt_callbacks cb = {};
    cb.state = &chunk;
    cb.tag1 = tag1_stack;
    cb.tag7 = tag7_section;
    cb.tag2 = tag2_stack;
    cb.tag3 = tag3_stack;
    cb.tag8 = tag8_tile;
    cb.tagf = tagf_tile;
    cb.span = span_tile;
    parseNBT(buf.data(), got, &cb, false);
    for (auto &[n, te] : chunk.tiles) {
      bool any = false;
      for (auto &[slot, st] : te.stacks) {
        if (st.id <= 0 || st.count <= 0) continue;
        r.chunks[i].items[{st.id, st.damage}] += st.count;
        any = true;
      }
      // what the items in here hold themselves (backpacks, /dev/null, toolboxes), it's stored here as much
      for (auto &[where, st] : te.nested) {
        int id = st.id;
        if (id <= 0 && !st.id_name.empty()) {
          auto f = id_of.find(st.id_name);
          if (f != id_of.end()) id = f->second;
        }
        if (id <= 0 || st.count <= 0) continue;
        r.chunks[i].items[{id, st.damage}] += st.count;
        any = true;
      }
      for (auto &uid : te.backpacks) r.chunks[i].backpacks.push_back(uid);
      // a Logistics Pipes crafting module: its settings have a result (index 9) besides ingredients (0-8)
      if (te.id.compare(0, 14, "logisticspipes") == 0)
        for (auto &[module, items] : te.lp_items) {
          LpCraft lc{{-1, 0}, {}};
          for (auto &[j, e] : items) {
            if (e[1] <= 0) continue;
            if (e[0] == 9) lc.out = {e[1], e[2]};
            else if (e[0] >= 0 && e[0] < 9) lc.in.push_back({e[1], e[2]});
          }
          if (lc.out.id > 0 && !lc.in.empty()) r.chunks[i].lp_crafts.push_back(lc);
        }
      if (te.item_bytes > 0)
        r.chunks[i].sizes.push_back({(int)te.numbers["x"], (int)te.numbers["y"], (int)te.numbers["z"], te.id, te.item_bytes});
      const string type = te.id.empty() ? "unknown" : te.id;
      for (auto &[where, f] : te.fluids) {
        if (f.name.empty() || f.amount <= 0) continue;
        static const string cell_tag = "/tag/GT.FluidContent";
        if (where.ends_with(cell_tag)) {
          string stack = where.substr(0, where.size() - cell_tag.size());
          auto st = te.stacks.find(stack);
          int64_t count = st != te.stacks.end() ? st->second.count : 0;
          if (auto nested = te.nested.find(stack); nested != te.nested.end()) count = nested->second.count;
          if (count > 0) r.chunks[i].item_fluids[f.name] += f.amount * count;
          continue;  // this is inside an item, not a tile entity's own tank
        }
        r.chunks[i].fluids[{f.name, type}] += f.amount;
        any = true;
      }
      if (any) r.chunks[i].tiles[type]++;

      if (te.id == "BaseMetaTileEntity") {
        GtMachine m;
        m.x = (int)te.numbers["x"]; m.y = (int)te.numbers["y"]; m.z = (int)te.numbers["z"];
        m.id = (int)te.numbers["mID"];
        m.active = te.numbers["mActive"] != 0;
        m.progress = te.numbers["mProgresstime"];
        m.max_progress = te.numbers["mMaxProgresstime"];
        m.eu_stored = te.numbers["mStoredEnergy"];
        m.steam_stored = te.numbers["mStoredSteam"];
        m.eu_per_tick = te.numbers["mEUt"];
        if (m.id >= 1110 && m.id <= 1114) {
          auto fuel = te.fluids.find("mFluid");
          if (fuel != te.fluids.end() && !fuel->second.name.empty()) {
            m.fuel_fluid = fuel->second.name;
            m.fuel_mb = fuel->second.amount;
          }
        }
        for (auto &[slot, st] : te.outputs)
          if (st.id > 0 && st.count > 0) m.outputs[{st.id, st.damage}] += st.count;
        r.chunks[i].gt_machines.push_back(m);

        // GregTech's miners keep their depth (DrillingLogicDelegate.tipDepth) out of the save and find it again
        // on load by walking down their mining pipe, so do the same: from the block under the miner down
        // through IC2 mining pipe to the tip. it's hit bedrock when the block under the tip is bedrock
        auto mn = gt_machine_names.find(m.id);
        if (mn != gt_machine_names.end() && mn->second.size() > 6 && mn->second.compare(mn->second.size() - 6, 6, " Miner") == 0) {
          GtMiner g;
          g.x = m.x; g.y = m.y; g.z = m.z;
          g.machine = mn->second;
          g.radius = (int)te.numbers["radiusConfig"];
          g.active = m.active;
          g.pipes = 0;
          for (auto &[slot, st] : te.stacks) {
            auto idn = ids.find(st.id);
            if (st.id > 0 && idn != ids.end() && (idn->second == "IC2:blockMiningPipe")) g.pipes += st.count;
          }
          int lx = m.x & 15, lz = m.z & 15, yy = m.y - 1, tip = -1;
          while (yy >= 0) {
            int b = chunk.block_at(lx, yy, lz);
            if (b != mb.pipe && b != mb.tip) break;
            tip = yy;
            if (b == mb.tip) break;
            yy--;
          }
          g.tip_y = tip >= 0 ? tip : NAN;
          g.at_bedrock = tip >= 0 && (tip == 0 || chunk.block_at(lx, tip - 1, lz) == mb.bedrock);
          g.shaft_bottom_y = NAN;
          if (tip >= 0) {
            g.state = g.at_bedrock ? "at_bedrock" : "drilling";
          } else {
            // no pipe: an open shaft starting within 3 blocks under it means it dug and pulled its pipe back in
            g.state = "idle";
            int top = -1;
            for (int d = 1; d <= 3 && m.y - d >= 0; d++)
              if (chunk.block_at(lx, m.y - d, lz) == 0) { top = m.y - d; break; }
            if (top >= 0) {
              int bottom = top;
              while (bottom - 1 >= 0 && chunk.block_at(lx, bottom - 1, lz) == 0) bottom--;
              // a couple of air blocks are no shaft
              if (top - bottom >= 3) {
                g.state = "retracted";
                g.shaft_bottom_y = bottom;
              }
            }
          }
          r.chunks[i].miners.push_back(g);
        }
      }

      if (te.id == "CastingTable" || te.id == "CastingBasin") {
        Casting c;
        c.x = (int)te.numbers["x"]; c.y = (int)te.numbers["y"]; c.z = (int)te.numbers["z"];
        c.type = te.id == "CastingTable" ? "table" : "basin";
        c.fluid_mb = 0;
        if (te.fluids.count("Fluid") && te.fluids["Fluid"].amount > 0) {
          c.fluid = te.fluids["Fluid"].name;
          c.fluid_mb = te.fluids["Fluid"].amount;
        }
        double delay = te.numbers["castingDelay"], max_delay = te.numbers["maxCastingDelay"];
        c.progress = c.fluid_mb > 0 && max_delay > 0 && delay > 0 ? 1.0 - delay / max_delay : NAN;
        // slot 0 is the cast (tables only), slot 1 the finished piece
        for (auto &[slot, st] : te.stacks) {
          if (st.id <= 0 || st.count <= 0) continue;
          if (st.slot == 0) c.cast = {st.id, st.damage};
          else if (st.slot == 1) c.result = {st.id, st.damage};
        }
        r.chunks[i].castings.push_back(c);
      }

      // a coke oven's master block holds the oven's state. how long a batch takes, and what it gives, comes
      // from the recipe for what's in its input slot (0)
      if (te.id == "RCCokeOvenTile" && te.numbers["master"] == 1) {
        CokeOven o;
        o.x = (int)te.numbers["x"]; o.y = (int)te.numbers["y"]; o.z = (int)te.numbers["z"];
        o.cooking = te.numbers["cooking"] != 0;
        o.cook_ticks = te.numbers["cookTime"];
        o.total_ticks = o.coke_per_second = o.creosote_mb_per_second = NAN;
        for (auto &[slot, st] : te.stacks)
          if (slot.rfind("invStructure/", 0) == 0 && st.slot == 0 && st.id > 0 && st.count > 0) o.input = {st.id, st.damage};
        auto idn = ids.find(o.input.id);
        if (idn != ids.end()) {
          auto rec = coke_recipes.find({idn->second, o.input.damage});
          if (rec == coke_recipes.end()) rec = coke_recipes.find({idn->second, 32767});
          if (rec != coke_recipes.end() && rec->second.cook_ticks > 0) {
            const CokeRecipe &cr = rec->second;
            double seconds = cr.cook_ticks / 20.0;
            o.total_ticks = cr.cook_ticks;
            o.output = cr.output;
            o.coke_per_second = o.cooking ? cr.output_count / seconds : 0;
            o.creosote_mb_per_second = o.cooking ? cr.fluid_mb / seconds : 0;
          }
        }
        r.chunks[i].coke_ovens.push_back(o);
      }

      if (te.id == "BaseMetaTileEntity") {
        int id = (int)te.numbers["mID"];
        for (auto &spec : gt_boilers) {
          if (spec.id != id) continue;
          GtBoiler b;
          b.x = (int)te.numbers["x"]; b.y = (int)te.numbers["y"]; b.z = (int)te.numbers["z"];
          auto dumped = gt_machine_names.find(spec.id);
          b.name = dumped != gt_machine_names.end() ? dumped->second : spec.name;
          b.temperature = te.numbers["mTemperature"];
          b.max_temperature = spec.max_temperature;
          b.active = te.numbers["mActive"] != 0;
          b.water = te.fluids.count("mFluid") && te.fluids["mFluid"].name == "water" ? te.fluids["mFluid"].amount : 0;
          b.steam = te.fluids.count("mSteam") ? te.fluids["mSteam"].amount : 0;
          for (auto &[slot, st] : te.stacks)
            if (st.id > 0 && st.count > 0) b.fuel_items[{st.id, st.damage}] += st.count;
          if (spec.steam_per_second < 0) b.steam_per_second = NAN;
          else b.steam_per_second = b.temperature > 100 && b.water > 0 ? spec.steam_per_second : 0;
          r.chunks[i].gt_boilers.push_back(b);
        }
      }

      // the firebox of a formed boiler's master block holds the whole boiler's state
      if ((te.id == "RCBoilerFireboxSoildTile" || te.id == "RCBoilerFireboxLiquidTile") && te.numbers["master"] == 1) {
        int pattern = (int)te.numbers["pattern"];
        if (pattern < 0 || pattern >= (int)size(railcraft_boilers)) continue;
        auto &spec = railcraft_boilers[pattern];
        Boiler b;
        b.x = (int)te.numbers["x"]; b.y = (int)te.numbers["y"]; b.z = (int)te.numbers["z"];
        b.tanks = spec.width * spec.width * spec.height;
        b.pressure = spec.pressure;
        b.heat = te.numbers["heat"];
        b.max_heat = te.numbers["maxHeat"];
        b.burning = te.numbers["burnTime"] > 0;
        b.water = b.steam = 0;
        for (auto &[where, f] : te.fluids) {
          if (f.name == "water") b.water += f.amount;
          else if (f.name == "steam") b.steam += f.amount;
          else if (!f.name.empty() && f.amount > 0) b.fuel_fluids[f.name] += f.amount;
        }
        for (auto &[slot, st] : te.stacks)
          if (st.id > 0 && st.count > 0) b.fuel_items[{st.id, st.damage}] += st.count;
        double water_per_cycle = b.heat >= 100 ? b.tanks * b.heat / 500.0 : 0;
        b.steam_per_tick = 160.0 * min(water_per_cycle, (double)b.water) / spec.ticks_per_cycle;
        r.chunks[i].boilers.push_back(b);
      }
    }
  }
}

// ServerUtilities claims: teams/<id>.dat names the team, teams/claimedchunks/<id>.dat lists its chunks per dimension
struct Claims {
  map<tuple<int, int, int>, string> owner;  // (dim, chunk x, chunk z) -> team
  map<pair<string, int>, int64_t> claimed, loaded;  // (team, dim) -> chunks
  map<string, string> member_team;  // lowercase player name -> team, from the team's Owner and Players
};

static Claims load_claims(const path savepath) {
  Claims c;
  path teams = savepath / "serverutilities" / "teams";
  if (!exists(teams / "claimedchunks")) return c;
  for (auto &ent : directory_iterator(teams / "claimedchunks")) {
    if (ent.path().extension() != ".dat") continue;
    string id = ent.path().stem().string(), team = id;
    try {
      // the team's title if it has one, else whoever owns it
      if (exists(teams / ent.path().filename())) {
        NbtTag t = loadGzipNbt(teams / ent.path().filename());
        const NbtTag *title = t.get("Title"), *owner = t.get("Owner"), *players = t.get("Players");
        if (title && !title->s.empty()) team = title->s;
        else if (owner && !owner->s.empty()) team = owner->s;
        auto lower = [](string n) { for (char &ch : n) ch = tolower(ch); return n; };
        if (owner && !owner->s.empty()) c.member_team[lower(owner->s)] = team;
        if (players)
          for (auto &[name, rank] : players->compound) c.member_team[lower(name)] = team;
      }
      NbtTag cc = loadGzipNbt(ent.path());
      const NbtTag *dims = cc.get("ClaimedChunks");
      if (!dims) continue;
      for (auto &[dimname, list] : dims->compound) {
        int dim = atoi(dimname.c_str());
        for (auto &ch : list.list) {
          c.owner[{dim, (int)ch.num("x"), (int)ch.num("z")}] = team;
          c.claimed[{team, dim}]++;
          if (ch.num("loaded")) c.loaded[{team, dim}]++;
        }
      }
    } catch (const exception &e) {
      fprintf(stderr, "claims: failed to read %s: %s\n", ent.path().c_str(), e.what());
    }
  }
  return c;
}

// walks item NBT for the items in it: every compound with an id and a Count is a stack (Forestry bags' Slots,
// /dev/null's inventory, toolboxes, lunch boxes...), and its own "tag" is walked in turn, so a toolbox in a
// backpack in a backpack is found. the Backpack mod keeps only a UID in the item, its contents are in
// backpacks/backpacks/<UID>.dat, which is read and walked too. `seen` makes every backpack file count once,
// a duplicated UID or a backpack ending up inside itself can't loop. inside one NBT tree the depth is bounded
// by Minecraft's own NBT limit (512), through backpack files it's capped at max_item_depth
static const int max_item_depth = 32;

// 1.7.10's frame decoder reads a packet length as a 3 byte varint, so no packet can be bigger than this. a
// container's items all go in one window packet when it's opened, so item NBT piling up towards it (deeply
// nested backpacks, book banning) gets players kicked, or worse
static const int64_t packet_limit_bytes = (1 << 21) - 1;

// serialized size of a tag's payload, as Minecraft writes it (CompressedStreamTools, before gzip)
static int64_t nbt_payload_size(const NbtTag &t) {
  switch (t.type) {
  case 1: return 1;
  case 2: return 2;
  case 3: case 5: return 4;
  case 4: case 6: return 8;
  case 7: return 4 + (int64_t)t.list.size();
  case 8: return 2 + (int64_t)t.s.size();
  case 9: {
    int64_t n = 1 + 4;
    for (auto &e : t.list) n += nbt_payload_size(e);
    return n;
  }
  case 10: {
    int64_t n = 1;  // end tag
    for (auto &[k, v] : t.compound) n += 1 + 2 + (int64_t)k.size() + nbt_payload_size(v);
    return n;
  }
  case 11: return 4 + 4 * (int64_t)t.list.size();
  case 12: return 4 + 8 * (int64_t)t.list.size();
  }
  return 0;
}

struct ItemWalk {
  const path &savepath;
  const map<string, int> &id_of;
  set<string> seen;
  // called for each stack with the holder it's in, returns the holder name for what that stack holds itself
  function<string(int id, int damage, int64_t count, const string &holder)> on_stack;
  function<void(const string &fluid, int64_t mb)> on_fluid;
  map<string, int64_t> backpack_bytes = {};  // UID -> its file's NBT size, what opening it sends

  int stack_id(const NbtTag &st) const {
    const NbtTag *id = st.get("id");
    if (!id) return -1;
    if (id->type == 8) {  // saved as a registry name (OpenBlocks' /dev/null)
      auto f = id_of.find(id->s);
      return f != id_of.end() ? f->second : -1;
    }
    return (int)id->asNum();
  }

  void walk(const NbtTag &t, const string &holder, int depth) {
    if (depth > max_item_depth) return;
    if (t.type == 9) {
      for (auto &e : t.list) walk(e, holder, depth);
      return;
    }
    if (t.type != 10) return;
    if (t.get("id") && t.get("Count")) {
      int id = stack_id(t);
      int64_t count = (int64_t)t.num("Count");
      if (id <= 0 || count <= 0) return;
      string inner = on_stack(id, (int)t.num("Damage"), count, holder);
      if (const NbtTag *tag = t.get("tag")) {
        if (const NbtTag *fluid = tag->get("GT.FluidContent")) {
          const NbtTag *name = fluid->get("FluidName");
          int64_t amount = (int64_t)fluid->num("Amount");
          if (on_fluid && name && name->type == 8 && !name->s.empty() && amount > 0)
            on_fluid(name->s, amount * count);
        }
        walk(*tag, inner, depth + 1);
      }
      return;
    }
    if (const NbtTag *uid = t.get("backpack-UID"); uid && uid->type == 8 && uid->s.find('/') == string::npos && seen.insert(uid->s).second) {
      path f = savepath / "backpacks" / "backpacks" / (uid->s + ".dat");
      if (exists(f)) {
        try {
          NbtTag bp = loadGzipNbt(f);
          backpack_bytes[uid->s] = nbt_payload_size(bp);
          walk(bp, holder, depth + 1);
        } catch (const exception &e) {
          fprintf(stderr, "failed to read %s: %s\n", f.c_str(), e.what());
        }
      }
    }
    for (auto &[k, v] : t.compound) walk(v, holder, depth);
  }
};

void collect_containers(const path savepath, string &out) {
  // numeric ids are per world, level.dat has the registry ("\x02" items, "\x01" blocks)
  map<int, string> ids;
  MinerBlocks mb;
  map<string, int> id_of;  // registry name -> id, for ids saved as names
  try {
    NbtTag level = loadGzipNbt(savepath / "level.dat");
    if (const NbtTag *fml = level.get("FML"))
      if (const NbtTag *data = fml->get("ItemData"))
        for (auto &e : data->list) {
          const NbtTag *k = e.get("K");
          if (!k || k->s.size() < 2) continue;
          int v = (int)e.num("V");
          // an item registration wins over the block of the same id
          if (k->s[0] == '\x02' || !ids.count(v)) ids[v] = k->s.substr(1);
          if (k->s[0] == '\x01') {
            string name = k->s.substr(1);
            if (name == "IC2:blockMiningPipe") mb.pipe = v;
            else if (name == "IC2:blockMiningTip") mb.tip = v;
            else if (name == "minecraft:bedrock") mb.bedrock = v;
          }
        }
  } catch (const exception &e) {
    fprintf(stderr, "containers: failed to read level.dat: %s\n", e.what());
  }

  Claims claims = load_claims(savepath);
  // (team, dim) -> totals
  map<pair<string, int>, map<ItemKey, int64_t>> items;
  map<pair<string, int>, map<string, int64_t>> tiles;
  map<pair<string, int>, map<pair<string, string>, int64_t>> fluids;
  map<pair<string, int>, map<string, int64_t>> item_fluids;
  vector<tuple<string, int, Boiler>> boilers;
  vector<tuple<string, int, GtBoiler>> gt;
  vector<tuple<string, int, GtMachine>> machines;
  vector<tuple<string, int, GtMiner>> miners;
  vector<tuple<string, int, Casting>> castings;
  set<string> chest_backpacks_seen;  // a backpack file counts once even if its UID turns up twice
  vector<tuple<string, int, ChunkContainers::Size>> sizes;
  vector<pair<string, LpCraft>> lp_crafts;  // (team, crafting module) in claimed chunks
  // chunk sizes: every claimed chunk on its own, and per dimension totals and maximum over all chunks
  vector<tuple<string, int, int, int, int64_t, int64_t>> claimed_chunk_bytes;  // team, dim, x, z, compressed, uncompressed
  map<int, int64_t> dim_compressed, dim_uncompressed, dim_chunks, dim_max_compressed, dim_max_uncompressed;
  map<string, int64_t> backpack_bytes;
  vector<tuple<string, int, CokeOven>> ovens;
  lock_guard<mutex> l(container_lock);
  for_each_dimension(savepath, [&](path directory, int dimension) -> void {
    path regions = directory / "region";
    if (!exists(regions)) return;
    for (auto &ent : directory_iterator(regions)) {
      if (ent.path().extension() != ".mca") continue;
      struct stat st;
      if (stat(ent.path().c_str(), &st) != 0) continue;
      int rx, rz;
      if (sscanf(ent.path().filename().c_str(), "r.%d.%d.mca", &rx, &rz) != 2) continue;
      RegionContainers &r = container_cache[ent.path().string()];
      if (r.mtime != st.st_mtime || r.size != st.st_size) {
        r = RegionContainers{};
        r.mtime = st.st_mtime;
        r.size = st.st_size;
        if (id_of.empty())
          for (auto &[id, name] : ids) id_of.emplace(name, id);
        scan_region(ent.path(), r, ids, id_of, mb);
      }
      for (auto &[i, b] : r.chunk_bytes) {
        dim_compressed[dimension] += b.first;
        dim_uncompressed[dimension] += b.second;
        dim_chunks[dimension]++;
        dim_max_compressed[dimension] = max(dim_max_compressed[dimension], b.first);
        dim_max_uncompressed[dimension] = max(dim_max_uncompressed[dimension], b.second);
        int cx = rx * 32 + (i & 31), cz = rz * 32 + (i >> 5);
        auto claim = claims.owner.find({dimension, cx, cz});
        if (claim != claims.owner.end()) claimed_chunk_bytes.emplace_back(claim->second, dimension, cx, cz, b.first, b.second);
      }
      for (auto &[i, chunk] : r.chunks) {
        auto claim = claims.owner.find({dimension, rx * 32 + (i & 31), rz * 32 + (i >> 5)});
        if (claim == claims.owner.end()) continue;
        pair<string, int> key{claim->second, dimension};
        for (auto &[k, v] : chunk.items) items[key][k] += v;
        for (auto &[k, v] : chunk.tiles) tiles[key][k] += v;
        for (auto &[k, v] : chunk.fluids) fluids[key][k] += v;
        for (auto &[fluid, mb] : chunk.item_fluids) item_fluids[key][fluid] += mb;
        for (auto &b : chunk.boilers) boilers.emplace_back(key.first, dimension, b);
        for (auto &b : chunk.gt_boilers) gt.emplace_back(key.first, dimension, b);
        for (auto &m : chunk.gt_machines) machines.emplace_back(key.first, dimension, m);
        for (auto &m : chunk.miners) miners.emplace_back(key.first, dimension, m);
        for (auto &c : chunk.castings) castings.emplace_back(key.first, dimension, c);
        for (auto &c : chunk.lp_crafts) lp_crafts.emplace_back(key.first, c);
        for (auto &z : chunk.sizes) sizes.emplace_back(key.first, dimension, z);
        // a Backpack mod backpack in a chest: its contents are in its own file, read every scrape since they
        // change without the chest's chunk being saved. walked all the way down, backpacks in it included
        if (!chunk.backpacks.empty()) {
          auto &into = items[key];
          ItemWalk w{savepath, id_of, {}, [&](int id, int damage, int64_t count, const string &) {
            into[{id, damage}] += count;
            return string();
          }, [&](const string &fluid, int64_t mb) { item_fluids[key][fluid] += mb; }};
          w.seen = chest_backpacks_seen;
          for (auto &uid : chunk.backpacks) {
            NbtTag holder;
            holder.type = 10;
            holder.compound["backpack-UID"].type = 8;
            holder.compound["backpack-UID"].s = uid;
            w.walk(holder, "", 0);
          }
          chest_backpacks_seen = w.seen;
          for (auto &[uid, b] : w.backpack_bytes) backpack_bytes[uid] = b;
        }
        for (auto &o : chunk.coke_ovens) ovens.emplace_back(key.first, dimension, o);
      }
    }
  });

  // display name and registry name of an item
  auto item_label = [&](const ItemKey &k) {
    auto idn = ids.find(k.id);
    string reg = idn != ids.end() ? idn->second : to_string(k.id);
    string name = reg + ":" + to_string(k.damage);
    auto names = item_names.find(reg);
    if (names != item_names.end()) {
      auto n = names->second.find(k.damage);
      if (n != names->second.end()) name = n->second;
      // tools and armor keep their wear in the damage value, an item with a single named variant is that item
      // whatever its damage. items with several (GregTech's materials) really are something else per damage
      else if (names->second.size() == 1) name = names->second.begin()->second;
    }
    return pair<string, string>{name, reg};
  };

  out += "# HELP container_items Items stored in tile entity inventories (chests, drawers, machines) in claimed chunks, per team and dimension\n# TYPE container_items gauge\n";
  for (auto &[key, m] : items) {
    auto &[team, dim] = key;
    for (auto &[k, count] : m) {
      auto [name, reg] = item_label(k);
      fmt(out, "container_items{team=\"%s\",dim=\"%d\",item=\"%s\",id=\"%s\",damage=\"%d\"} %ld\n",
          esc(team).c_str(), dim, esc(name).c_str(), esc(reg).c_str(), k.damage, count);
    }
  }
  out += "# HELP container_tiles Tile entities holding items in claimed chunks, per team, dimension and type\n# TYPE container_tiles gauge\n";
  for (auto &[key, m] : tiles)
    for (auto &[type, n] : m)
      fmt(out, "container_tiles{team=\"%s\",dim=\"%d\",type=\"%s\"} %ld\n", esc(key.first).c_str(), key.second, esc(type).c_str(), n);
  out += "# HELP container_fluids Fluid stored in tile entities (tanks, machines, pipes) in claimed chunks, in mB, per team, dimension, fluid and tile entity type\n# TYPE container_fluids gauge\n";
  for (auto &[key, m] : fluids)
    for (auto &[k, mb] : m)
      fmt(out, "container_fluids{team=\"%s\",dim=\"%d\",fluid=\"%s\",type=\"%s\"} %ld\n",
          esc(key.first).c_str(), key.second, esc(k.first).c_str(), esc(k.second).c_str(), mb);
  out += "# HELP container_item_fluids Fluid in items stored in claimed containers, in mB\n# TYPE container_item_fluids gauge\n";
  for (auto &[key, m] : item_fluids)
    for (auto &[fluid, mb] : m)
      fmt(out, "container_item_fluids{team=\"%s\",dim=\"%d\",fluid=\"%s\"} %ld\n",
          esc(key.first).c_str(), key.second, esc(fluid).c_str(), mb);

  // one series per boiler, there are only ever a handful
  static const struct { const char *name, *help; } boiler_metrics[] = {
    { "railcraft_boiler_steam_mb_per_tick", "Steam a Railcraft boiler makes per tick, from its heat, size and water as of the last save (Railcraft's own formula)" },
    { "railcraft_boiler_heat", "Railcraft boiler heat, it boils from 100" },
    { "railcraft_boiler_max_heat", "Railcraft boiler heat it can reach (500 low pressure, 1000 high pressure)" },
    { "railcraft_boiler_burning", "1 while a Railcraft boiler has fuel burning" },
    { "railcraft_boiler_water_mb", "Water in a Railcraft boiler" },
    { "railcraft_boiler_steam_mb", "Steam waiting in a Railcraft boiler" },
  };
  for (int m = 0; m < (int)size(boiler_metrics); m++) {
    fmt(out, "# HELP %s %s\n# TYPE %s gauge\n", boiler_metrics[m].name, boiler_metrics[m].help, boiler_metrics[m].name);
    for (auto &[team, dim, b] : boilers) {
      double v = m == 0 ? b.steam_per_tick : m == 1 ? b.heat : m == 2 ? b.max_heat : m == 3 ? (b.burning ? 1 : 0) : m == 4 ? b.water : b.steam;
      fmt(out, "%s{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",pressure=\"%s\",tanks=\"%d\"} %g\n", boiler_metrics[m].name,
          esc(team).c_str(), dim, b.x, b.y, b.z, b.pressure.c_str(), b.tanks, v);
    }
  }

  static const struct { const char *name, *help; } gt_metrics[] = {
    { "gt_boiler_steam_l_per_second", "Steam a GregTech boiler makes per second as of the last save, its full rate above 100 degrees with water (NaN for solar, which depends on sunlight)" },
    { "gt_boiler_temperature", "GregTech boiler temperature, it makes steam above 100" },
    { "gt_boiler_max_temperature", "GregTech boiler temperature it can reach" },
    { "gt_boiler_active", "1 while a GregTech boiler is burning fuel" },
    { "gt_boiler_water_l", "Water in a GregTech boiler" },
    { "gt_boiler_steam_l", "Steam waiting in a GregTech boiler" },
  };
  for (int m = 0; m < (int)size(gt_metrics); m++) {
    fmt(out, "# HELP %s %s\n# TYPE %s gauge\n", gt_metrics[m].name, gt_metrics[m].help, gt_metrics[m].name);
    for (auto &[team, dim, b] : gt) {
      double v = m == 0 ? b.steam_per_second : m == 1 ? b.temperature : m == 2 ? b.max_temperature : m == 3 ? (b.active ? 1 : 0) : m == 4 ? b.water : b.steam;
      fmt(out, "%s{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",boiler=\"%s\"} %g\n", gt_metrics[m].name,
          esc(team).c_str(), dim, b.x, b.y, b.z, b.name.c_str(), v);
    }
  }

  out += "# HELP railcraft_boiler_fuel_items Items in a Railcraft boiler's firebox inventory: solid fuel waiting, and a liquid firebox's fluid containers\n# TYPE railcraft_boiler_fuel_items gauge\n";
  for (auto &[team, dim, b] : boilers)
    for (auto &[k, n] : b.fuel_items) {
      auto [name, reg] = item_label(k);
      fmt(out, "railcraft_boiler_fuel_items{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",item=\"%s\",id=\"%s\",damage=\"%d\"} %ld\n",
          esc(team).c_str(), dim, b.x, b.y, b.z, esc(name).c_str(), esc(reg).c_str(), k.damage, n);
    }
  out += "# HELP railcraft_boiler_fuel_mb Liquid fuel in a Railcraft liquid firebox's fuel tank\n# TYPE railcraft_boiler_fuel_mb gauge\n";
  for (auto &[team, dim, b] : boilers)
    for (auto &[fluid, mb] : b.fuel_fluids)
      fmt(out, "railcraft_boiler_fuel_mb{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",fluid=\"%s\"} %ld\n",
          esc(team).c_str(), dim, b.x, b.y, b.z, esc(fluid).c_str(), mb);
  out += "# HELP gt_boiler_fuel_items Items in a GregTech boiler's inventory: fuel waiting, and its ash\n# TYPE gt_boiler_fuel_items gauge\n";
  for (auto &[team, dim, b] : gt)
    for (auto &[k, n] : b.fuel_items) {
      auto [name, reg] = item_label(k);
      fmt(out, "gt_boiler_fuel_items{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",boiler=\"%s\",item=\"%s\",id=\"%s\",damage=\"%d\"} %ld\n",
          esc(team).c_str(), dim, b.x, b.y, b.z, b.name.c_str(), esc(name).c_str(), esc(reg).c_str(), k.damage, n);
    }

  auto machine_name = [](int id) {
    auto n = gt_machine_names.find(id);
    return n != gt_machine_names.end() ? n->second : "GregTech machine " + to_string(id);
  };
  static const struct { const char *name, *help; } machine_metrics[] = {
    { "gt_machine_active", "1 while a GregTech machine is running a recipe" },
    { "gt_machine_progress_ticks", "How far a GregTech machine is into its current recipe" },
    { "gt_machine_max_progress_ticks", "How long a GregTech machine's current recipe takes, 0 when idle" },
    { "gt_machine_eu_per_tick", "EU/t of a GregTech machine's current recipe (negative is consumption for some machines)" },
    { "gt_machine_eu_stored", "EU stored in a GregTech machine" },
    { "gt_machine_steam_stored", "Steam stored in a GregTech steam machine" },
  };
  for (int k = 0; k < (int)size(machine_metrics); k++) {
    fmt(out, "# HELP %s %s\n# TYPE %s gauge\n", machine_metrics[k].name, machine_metrics[k].help, machine_metrics[k].name);
    for (auto &[team, dim, m] : machines) {
      double v = k == 0 ? m.active : k == 1 ? m.progress : k == 2 ? m.max_progress : k == 3 ? m.eu_per_tick : k == 4 ? m.eu_stored : m.steam_stored;
      fmt(out, "%s{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",machine=\"%s\",mid=\"%d\"} %g\n", machine_metrics[k].name,
          esc(team).c_str(), dim, m.x, m.y, m.z, esc(machine_name(m.id)).c_str(), m.id, v);
    }
  }
  out += "# HELP gt_generator_rated_output_eu_per_tick Rated EU/t output of an active GregTech combustion or diesel generator, not measured cable delivery\n# TYPE gt_generator_rated_output_eu_per_tick gauge\n";
  for (auto &[team, dim, m] : machines) {
    if (m.id < 1110 || m.id > 1114) continue;
    // GT's LV through IV diesel generators output the tier voltage when active.
    static const int output[] = {32, 128, 512, 2048, 8192};
    fmt(out, "gt_generator_rated_output_eu_per_tick{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",machine=\"%s\",mid=\"%d\"} %d\n",
        esc(team).c_str(), dim, m.x, m.y, m.z, esc(machine_name(m.id)).c_str(), m.id, m.active ? output[m.id - 1110] : 0);
  }
  out += "# HELP gt_generator_fuel_mb Fuel in a GregTech combustion or diesel generator's internal fluid tank\n# TYPE gt_generator_fuel_mb gauge\n";
  for (auto &[team, dim, m] : machines) {
    if (m.id < 1110 || m.id > 1114 || m.fuel_fluid.empty()) continue;
    fmt(out, "gt_generator_fuel_mb{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",machine=\"%s\",mid=\"%d\",fluid=\"%s\"} %ld\n",
        esc(team).c_str(), dim, m.x, m.y, m.z, esc(machine_name(m.id)).c_str(), m.id, esc(m.fuel_fluid).c_str(), m.fuel_mb);
  }
  out += "# HELP gt_machine_output_items What a GregTech machine's running recipe will produce\n# TYPE gt_machine_output_items gauge\n";
  for (auto &[team, dim, m] : machines)
    for (auto &[k, n] : m.outputs) {
      auto [name, reg] = item_label(k);
      fmt(out, "gt_machine_output_items{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",machine=\"%s\",item=\"%s\",id=\"%s\",damage=\"%d\"} %ld\n",
          esc(team).c_str(), dim, m.x, m.y, m.z, esc(machine_name(m.id)).c_str(), esc(name).c_str(), esc(reg).c_str(), k.damage, n);
    }

  static const struct { const char *name, *help; } miner_metrics[] = {
    { "gt_miner_tip_y", "Y of a GregTech miner's mining pipe tip, NaN with no pipe down" },
    { "gt_miner_depth", "How far a GregTech miner's pipe reaches below it" },
    { "gt_miner_at_bedrock", "1 once the block under a GregTech miner's pipe tip is bedrock: it's done" },
    { "gt_miner_radius", "A GregTech miner's work area radius (radiusConfig)" },
    { "gt_miner_active", "1 while a GregTech miner is working" },
    { "gt_miner_pipes", "Mining pipe left in a GregTech miner's inventory" },
    { "gt_miner_shaft_bottom_y", "With its pipe pulled back in: where the open shaft under a GregTech miner ends, sand that fell in can make it read high (NaN without one)" },
  };
  for (int k = 0; k < (int)size(miner_metrics); k++) {
    fmt(out, "# HELP %s %s\n# TYPE %s gauge\n", miner_metrics[k].name, miner_metrics[k].help, miner_metrics[k].name);
    for (auto &[team, dim, g] : miners) {
      double v = k == 0 ? g.tip_y : k == 1 ? (std::isnan(g.tip_y) ? 0 : g.y - g.tip_y) : k == 2 ? g.at_bedrock : k == 3 ? g.radius : k == 4 ? g.active : k == 5 ? g.pipes : g.shaft_bottom_y;
      fmt(out, "%s{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",machine=\"%s\"} %g\n", miner_metrics[k].name,
          esc(team).c_str(), dim, g.x, g.y, g.z, esc(g.machine).c_str(), v);
    }
  }

  out += "# HELP gt_miner_state A GregTech miner's state as the state label: drilling, at_bedrock, retracted (no pipe, open shaft under it), idle\n# TYPE gt_miner_state gauge\n";
  for (auto &[team, dim, g] : miners)
    fmt(out, "gt_miner_state{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",machine=\"%s\",state=\"%s\"} 1\n",
        esc(team).c_str(), dim, g.x, g.y, g.z, esc(g.machine).c_str(), g.state);

  // unprocessed ore in storage, by GregTech processing stage, from item names (GregTech, Bartworks, GT++ and IC2
  // all name them alike). steps is the fewest machine steps to a plain dust with LV and steam age machines:
  // ore -macerate-> crushed -macerate-> impure dust -wash-> dust, purified -macerate-> purified dust -wash->
  // dust, centrifuged -macerate-> dust. the longer routes give more byproducts, this is just the shortest
  static const struct { const char *stage; regex pattern; int steps; } ore_stages[] = {
    { "crushed", regex("^Crushed (.+) Ore$"), 2 },
    { "purified", regex("^Purified (?:Crushed )?(.+) Ore$"), 2 },
    { "centrifuged", regex("^Centrifuged (?:Crushed )?(.+) Ore$"), 1 },
    { "impure_dust", regex("^Impure Pile of (.+) Dust$"), 1 },
    { "purified_dust", regex("^Purified Pile of (.+) Dust$"), 1 },
    { "ore", regex("^(?:Raw )?(.+) Ore$"), 3 },
  };
  map<tuple<string, int, string, string, int>, int64_t> ores;  // (team, dim, material, stage, steps) -> count
  for (auto &[key, m] : items)
    for (auto &[k, count] : m) {
      string name = item_label(k).first;
      smatch match;
      for (auto &st : ore_stages)
        if (regex_match(name, match, st.pattern)) {
          ores[{key.first, key.second, match[1].str(), st.stage, st.steps}] += count;
          break;
        }
    }
  out += "# HELP gt_ore_items Unprocessed ore in claimed chunks, per material and processing stage, steps_to_dust is the fewest LV machine steps to a dust\n# TYPE gt_ore_items gauge\n";
  for (auto &[k, n] : ores) {
    auto &[team, dim, material, stage, steps] = k;
    fmt(out, "gt_ore_items{team=\"%s\",dim=\"%d\",material=\"%s\",stage=\"%s\",steps_to_dust=\"%d\"} %ld\n",
        esc(team).c_str(), dim, esc(material).c_str(), stage.c_str(), steps, n);
  }

  out += "# HELP tconstruct_casting_progress How far a TConstruct casting table or basin is with its casting, 0 to 1 (NaN with nothing casting)\n# TYPE tconstruct_casting_progress gauge\n";
  for (auto &[team, dim, c] : castings) {
    string cast = c.cast.id > 0 ? item_label(c.cast).first : "";
    fmt(out, "tconstruct_casting_progress{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",type=\"%s\",fluid=\"%s\",cast=\"%s\"} %g\n",
        esc(team).c_str(), dim, c.x, c.y, c.z, c.type.c_str(), esc(c.fluid).c_str(), esc(cast).c_str(), c.progress);
  }
  out += "# HELP tconstruct_casting_fluid_mb Molten metal poured onto a TConstruct casting table or basin\n# TYPE tconstruct_casting_fluid_mb gauge\n";
  for (auto &[team, dim, c] : castings)
    fmt(out, "tconstruct_casting_fluid_mb{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",type=\"%s\",fluid=\"%s\"} %ld\n",
        esc(team).c_str(), dim, c.x, c.y, c.z, c.type.c_str(), esc(c.fluid).c_str(), c.fluid_mb);
  out += "# HELP tconstruct_casting_result A finished piece waiting on a TConstruct casting table or basin\n# TYPE tconstruct_casting_result gauge\n";
  for (auto &[team, dim, c] : castings)
    if (c.result.id > 0)
      fmt(out, "tconstruct_casting_result{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",type=\"%s\",item=\"%s\"} 1\n",
          esc(team).c_str(), dim, c.x, c.y, c.z, c.type.c_str(), esc(item_label(c.result).first).c_str());

  // player inventories, from playerdata: main inventory, armor (slots 100-103), ender chest and Galacticraft's
  // extra gear slots, labelled with the player's ServerUtilities team ("" for none)
  {
    const auto names = load_usercache(savepath);
    // (team, player, where, container, item) -> count. container is the item holding it (a backpack, /dev/null), "" when carried
    map<tuple<string, string, string, string, ItemKey>, int64_t> held;
    map<string, map<string, int64_t>> carried_fluids;  // group -> fluid in players' inventory items
    vector<FoodPlayer> food_players;
    map<pair<string, string>, int64_t> inventory_bytes;  // (player, inventory|ender_chest|galacticraft) -> NBT size
    map<string, int64_t> item_max;  // player -> their largest single item's NBT size
    path pd = savepath / "playerdata";
    if (exists(pd)) {
      for (auto &ent : directory_iterator(pd)) {
        if (ent.path().extension() != ".dat") continue;
        auto n = names.find(ent.path().stem().string());
        if (n == names.end()) continue;
        string lower = n->second;
        for (char &ch : lower) ch = tolower(ch);
        auto t = claims.member_team.find(lower);
        string team = t != claims.member_team.end() ? t->second : "";
        NbtTag p;
        try {
          p = loadGzipNbt(ent.path());
        } catch (const exception &e) {
          continue;
        }
        set<string> player_backpacks_seen;
        // Spice of Life's full history, what /foodlist counts (its History list is only the recent window)
        {
          FoodPlayer fp{n->second, team, team.empty() ? "player:" + n->second : team, {}};
          const NbtTag *h = p.get("ForgeData");
          for (const char *k : {"PlayerPersisted", "SpiceOfLifeHistory", "FullHistory", "Foods"}) h = h ? h->get(k) : nullptr;
          if (h)
            for (auto &f : h->list) {
              int id = (int)f.num("id", -1);
              auto name = ids.find(id);
              if (name != ids.end()) fp.eaten.insert(name->second + ":" + to_string((int)f.num("Damage")));
            }
          food_players.push_back(move(fp));
        }
        static const struct { const char *list, *where; } lists[] = {
          { "Inventory", "inventory" }, { "EnderItems", "ender_chest" }, { "ExtendedInventoryGC", "galacticraft" },
        };
        for (auto &li : lists) {
          const NbtTag *l = p.get(li.list);
          if (!l) continue;
          // the walker counts each stack, then whatever it holds, under the name of the item holding it.
          // the player's backpack files count once across all their slots
          for (auto &stack : l->list) {
            string where = li.where;
            if (where == "inventory" && stack.num("Slot") >= 100) where = "armor";
            ItemWalk w{savepath, id_of, {}, [&](int id, int damage, int64_t count, const string &holder) {
              ItemKey k{id, damage};
              held[{team, n->second, where, holder, k}] += count;
              return item_label(k).first;
            }, [&](const string &fluid, int64_t mb) {
              carried_fluids[team.empty() ? "player:" + n->second : team][fluid] += mb;
            }};
            w.seen = player_backpacks_seen;
            w.walk(stack, "", 0);
            player_backpacks_seen = w.seen;
            for (auto &[uid, b] : w.backpack_bytes) backpack_bytes[uid] = b;
            item_max[n->second] = max(item_max[n->second], nbt_payload_size(stack));
          }
          // the inventory and the ender chest each go to the client in one window packet
          inventory_bytes[{n->second, li.where}] = nbt_payload_size(*l);
        }
      }
    }
    out += "# HELP player_item_fluids Fluid in players' inventory items, in mB\n# TYPE player_item_fluids gauge\n";
    for (auto &[group, m] : carried_fluids)
      for (auto &[fluid, mb] : m)
        fmt(out, "player_item_fluids{group=\"%s\",fluid=\"%s\"} %ld\n", esc(group).c_str(), esc(fluid).c_str(), mb);
    // the food planner's snapshot: per team its claimed containers, members' items and machines
    if (foods_loaded()) {
      FoodSnapshot fs;
      auto key = [&](const ItemKey &k) {
        auto n = ids.find(k.id);
        return n == ids.end() ? string() : n->second + ":" + to_string(k.damage);
      };
      for (auto &[tk, its] : items)
        for (auto &[k, c] : its)
          if (string s = key(k); !s.empty()) fs.groups[tk.first].held[s] += c;
      for (auto &[team, dim, m] : machines) fs.groups[team].machines.push_back(m.id);
      // fluid in tanks and machines (not pipes, that's on its way somewhere), in mB like the recipes count it
      for (auto &[tk, m] : fluids)
        for (auto &[fk, mb] : m)
          if (mb > 0 && fk.second.find("Pipe") == string::npos) fs.groups[tk.first].held["fluid:" + fk.first] += mb;
      for (auto &[tk, m] : item_fluids)
        for (auto &[fluid, mb] : m) fs.groups[tk.first].held["fluid:" + fluid] += mb;
      for (auto &[group, m] : carried_fluids)
        for (auto &[fluid, mb] : m) fs.groups[group].held["fluid:" + fluid] += mb;
      // Logistics Pipes crafting modules: what the team's network makes by itself
      for (auto &[team, lc] : lp_crafts) {
        string out = key(lc.out);
        if (out.empty()) continue;
        auto &ins = fs.groups[team].automated[out];
        for (auto &in : lc.in)
          if (string k = key(in); !k.empty() && find(ins.begin(), ins.end(), k) == ins.end()) ins.push_back(k);
      }
      // a Tinkers' Construct smeltery: its melting, alloying and casting (a casting table is trivial to make)
      for (auto &[tk, ts] : tiles)
        for (auto &[type, n] : ts)
          if (n > 0 && type == "TConstruct.Smeltery") fs.groups[tk.first].stations.insert("tconstruct");
      // a boiler (Railcraft's or GregTech's) makes steam, no recipe says so
      for (auto &[team, dim, b] : boilers) fs.groups[team].free_fluids.insert("steam");
      for (auto &[team, dim, b] : gt) fs.groups[team].free_fluids.insert("steam");
      for (auto &[k, c] : held) {
        auto &[team, player, where, container, item] = k;
        if (string s = key(item); !s.empty()) fs.groups[team.empty() ? "player:" + player : team].held[s] += c;
      }
      for (auto &fp : food_players) fs.groups[fp.group];
      out += "# HELP foods_eaten_unique Distinct foods a player has eaten, what Spice of Life's /foodlist size counts\n# TYPE foods_eaten_unique gauge\n";
      for (auto &fp : food_players)
        fmt(out, "foods_eaten_unique{player=\"%s\",team=\"%s\"} %zu\n", esc(fp.name).c_str(), esc(fp.team).c_str(), fp.eaten.size());
      fmt(out, "# HELP foods_known_total Foods in the modpack, by AppleCore\n# TYPE foods_known_total gauge\nfoods_known_total %zu\n", foods_total());
      fs.players = move(food_players);
      foods_update(move(fs));
      out += foods_metrics();
    }
    out += "# HELP player_inventory_nbt_bytes Serialized size of a player's inventory, ender chest or Galacticraft slots, each is one packet to the client\n# TYPE player_inventory_nbt_bytes gauge\n";
    for (auto &[k, b] : inventory_bytes)
      fmt(out, "player_inventory_nbt_bytes{player=\"%s\",where=\"%s\"} %ld\n", esc(k.first).c_str(), k.second.c_str(), b);
    out += "# HELP player_item_nbt_bytes_max A player's largest single item, with everything it holds\n# TYPE player_item_nbt_bytes_max gauge\n";
    for (auto &[pl, b] : item_max) fmt(out, "player_item_nbt_bytes_max{player=\"%s\"} %ld\n", esc(pl).c_str(), b);
    out += "# HELP player_items Items players carry, per player and where (inventory, armor, ender_chest, galacticraft), container is the item they're in (a backpack, /dev/null), empty when carried\n# TYPE player_items gauge\n";
    for (auto &[k, count] : held) {
      auto &[team, player, where, container, item] = k;
      auto [name, reg] = item_label(item);
      fmt(out, "player_items{team=\"%s\",player=\"%s\",where=\"%s\",container=\"%s\",item=\"%s\",id=\"%s\",damage=\"%d\"} %ld\n",
          esc(team).c_str(), esc(player).c_str(), where.c_str(), esc(container).c_str(), esc(name).c_str(), esc(reg).c_str(), item.damage, count);
    }
  }

  // packet size: everything a container sends when opened has to fit one packet
  fmt(out, "# HELP minecraft_packet_limit_bytes Largest packet 1.7.10 can send (a 3 byte varint length)\n# TYPE minecraft_packet_limit_bytes gauge\nminecraft_packet_limit_bytes %ld\n",
      packet_limit_bytes);
  out += "# HELP container_nbt_bytes Serialized size of a container's items (sent in one packet when opened), only containers over 64 KiB\n# TYPE container_nbt_bytes gauge\n";
  map<pair<string, int>, int64_t> size_max;
  for (auto &[team, dim, z] : sizes) {
    size_max[{team, dim}] = max(size_max[{team, dim}], z.bytes);
    if (z.bytes > 65536)
      fmt(out, "container_nbt_bytes{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",type=\"%s\"} %ld\n",
          esc(team).c_str(), dim, z.x, z.y, z.z, esc(z.type).c_str(), z.bytes);
  }
  // chunk sizes, to watch bases grow. a region file keeps each chunk's length in sectors in one byte, so a
  // chunk can't be more than 255 sectors (4 KiB each) compressed, past that it can't be saved (chunk overflow)
  fmt(out, "# HELP minecraft_chunk_limit_bytes Largest compressed chunk a region file can hold (255 sectors of 4 KiB)\n# TYPE minecraft_chunk_limit_bytes gauge\nminecraft_chunk_limit_bytes %d\n", 255 * 4096);
  out += "# HELP chunk_compressed_bytes A claimed chunk's size in its region file (zlib compressed)\n# TYPE chunk_compressed_bytes gauge\n";
  for (auto &[team, dim, x, z, c, u] : claimed_chunk_bytes)
    fmt(out, "chunk_compressed_bytes{team=\"%s\",dim=\"%d\",x=\"%d\",z=\"%d\"} %ld\n", esc(team).c_str(), dim, x, z, c);
  out += "# HELP chunk_nbt_bytes A claimed chunk's NBT size, uncompressed\n# TYPE chunk_nbt_bytes gauge\n";
  for (auto &[team, dim, x, z, c, u] : claimed_chunk_bytes)
    fmt(out, "chunk_nbt_bytes{team=\"%s\",dim=\"%d\",x=\"%d\",z=\"%d\"} %ld\n", esc(team).c_str(), dim, x, z, u);
  out += "# HELP region_chunk_bytes_total All saved chunks of a dimension together, compressed and uncompressed\n# TYPE region_chunk_bytes_total gauge\n";
  for (auto &[dim, b] : dim_compressed) {
    fmt(out, "region_chunk_bytes_total{dim=\"%d\",size=\"compressed\"} %ld\n", dim, b);
    fmt(out, "region_chunk_bytes_total{dim=\"%d\",size=\"uncompressed\"} %ld\n", dim, dim_uncompressed[dim]);
  }
  out += "# HELP region_chunk_bytes_max A dimension's largest chunk, compressed and uncompressed\n# TYPE region_chunk_bytes_max gauge\n";
  for (auto &[dim, b] : dim_max_compressed) {
    fmt(out, "region_chunk_bytes_max{dim=\"%d\",size=\"compressed\"} %ld\n", dim, b);
    fmt(out, "region_chunk_bytes_max{dim=\"%d\",size=\"uncompressed\"} %ld\n", dim, dim_max_uncompressed[dim]);
  }
  out += "# HELP region_chunks Saved chunks in a dimension\n# TYPE region_chunks gauge\n";
  for (auto &[dim, n] : dim_chunks) fmt(out, "region_chunks{dim=\"%d\"} %ld\n", dim, n);

  out += "# HELP backpack_nbt_bytes Serialized size of a Backpack mod backpack's contents (one packet when it's opened), in a container or carried\n# TYPE backpack_nbt_bytes gauge\n";
  for (auto &[uid, b] : backpack_bytes) fmt(out, "backpack_nbt_bytes{uid=\"%s\"} %ld\n", esc(uid).c_str(), b);
  out += "# HELP container_nbt_bytes_max The largest container's item NBT, per team and dimension\n# TYPE container_nbt_bytes_max gauge\n";
  for (auto &[k, b] : size_max) fmt(out, "container_nbt_bytes_max{team=\"%s\",dim=\"%d\"} %ld\n", esc(k.first).c_str(), k.second, b);

  static const struct { const char *name, *help; } oven_metrics[] = {
    { "railcraft_coke_oven_cooking", "1 while a Railcraft coke oven is cooking" },
    { "railcraft_coke_oven_cook_ticks", "How far a Railcraft coke oven is into its batch" },
    { "railcraft_coke_oven_total_ticks", "How long the batch takes, from the coke oven recipe for its input (NaN when unknown)" },
    { "railcraft_coke_oven_output_per_second", "Items per second a cooking coke oven makes, from its recipe" },
    { "railcraft_coke_oven_creosote_mb_per_second", "Creosote per second a cooking coke oven makes, from its recipe" },
  };
  for (int k = 0; k < (int)size(oven_metrics); k++) {
    fmt(out, "# HELP %s %s\n# TYPE %s gauge\n", oven_metrics[k].name, oven_metrics[k].help, oven_metrics[k].name);
    for (auto &[team, dim, o] : ovens) {
      double v = k == 0 ? o.cooking : k == 1 ? o.cook_ticks : k == 2 ? o.total_ticks : k == 3 ? o.coke_per_second : o.creosote_mb_per_second;
      string input = o.input.id > 0 ? item_label(o.input).first : "";
      string output;
      if (!o.output.empty()) {
        auto names = item_names.find(o.output);
        output = o.output;
        if (names != item_names.end() && !names->second.empty()) output = names->second.begin()->second;
      }
      fmt(out, "%s{team=\"%s\",dim=\"%d\",x=\"%d\",y=\"%d\",z=\"%d\",input=\"%s\",output=\"%s\"} %g\n", oven_metrics[k].name,
          esc(team).c_str(), dim, o.x, o.y, o.z, esc(input).c_str(), esc(output).c_str(), v);
    }
  }

  out += "# HELP claimed_chunks Chunks claimed with ServerUtilities, per team and dimension\n# TYPE claimed_chunks gauge\n";
  for (auto &[key, n] : claims.claimed)
    fmt(out, "claimed_chunks{team=\"%s\",dim=\"%d\"} %ld\n", esc(key.first).c_str(), key.second, n);
  out += "# HELP claimed_chunks_loaded Claimed chunks that are also force loaded, per team and dimension\n# TYPE claimed_chunks_loaded gauge\n";
  for (auto &[key, n] : claims.claimed)
    fmt(out, "claimed_chunks_loaded{team=\"%s\",dim=\"%d\"} %ld\n", esc(key.first).c_str(), key.second,
        claims.loaded.count(key) ? claims.loaded.at(key) : 0);
}

void collect_all(const path savepath, string &out) {
  auto start = chrono::steady_clock::now();
  collect_pollution(savepath, out);
  collect_world(savepath, out);
  collect_players(savepath, out);
  collect_containers(savepath, out);
  fmt(out, "# HELP exporter_scrape_duration_seconds Time spent reading the save\n# TYPE exporter_scrape_duration_seconds gauge\nexporter_scrape_duration_seconds %f\n",
      chrono::duration<double>(chrono::steady_clock::now() - start).count());
}

// a texture-dump directory: items.json, gt_machines.json and coke_oven.json, whichever are there
static void load_dump(const path &dir) {
  auto load = [](const path &p, auto f) {
    if (!exists(p)) return;
    try {
      json j = json::parse(readFile(p));
      f(j);
    } catch (const exception &e) {
      fprintf(stderr, "failed to load %s: %s\n", p.c_str(), e.what());
    }
  };
  load(dir / "items.json", [](json &j) {
    for (auto &[reg, damages] : j.items())
      for (auto &[damage, name] : damages.items()) item_names[reg][atoi(damage.c_str())] = name.get<string>();
  });
  load(dir / "gt_machines.json", [](json &j) {
    for (auto &[id, name] : j.items()) gt_machine_names[atoi(id.c_str())] = name.get<string>();
  });
  load(dir / "coke_oven.json", [](json &j) {
    for (auto &r : j) {
      CokeRecipe c;
      if (r.contains("output")) {
        c.output = r["output"]["item"].get<string>();
        c.output_damage = r["output"]["damage"].get<int>();
        c.output_count = r["output"]["count"].get<int>();
      }
      if (r.contains("fluid")) {
        c.fluid = r["fluid"].get<string>();
        c.fluid_mb = r["fluid_mb"].get<int>();
      }
      c.cook_ticks = r["cook_ticks"].get<int>();
      coke_recipes[{r["input"]["item"].get<string>(), r["input"]["damage"].get<int>()}] = c;
    }
  });
  // either recipe file: all_recipes.json (everything) or recipes.json (only what leads to food)
  if (exists(dir / "foods.json") && (exists(dir / "all_recipes.json") || exists(dir / "recipes.json")))
    foods_load(dir, [](const string &key) {
      size_t c = key.rfind(':');
      auto names = item_names.find(key.substr(0, c));
      if (names != item_names.end()) {
        auto n = names->second.find(atoi(key.c_str() + c + 1));
        if (n != names->second.end()) return n->second;
        // a damage the dump didn't list, of an item whose every listed damage has the same name (IC2's batteries
        // and tools keep their charge or wear in it): that name. not for items whose damages are different
        // things (GregTech's meta items)
        bool same = !names->second.empty();
        for (auto &[d, nm] : names->second) same &= nm == names->second.begin()->second;
        if (same) return names->second.begin()->second;
      }
      return key;
    });
  printf("loaded %zu item names, %zu GregTech machines, %zu coke oven recipes from %s\n",
         item_names.size(), gt_machine_names.size(), coke_recipes.size(), dir.c_str());
}

// where items come from besides recipes, for the recipe pages: EnhancedLootBags' bags (config/EnhancedLootBags/
// LootBags.xml, next to the world) and BetterQuesting's quest rewards (World/betterquesting/QuestDatabase.json)
static map<string, vector<string>> load_sources(const path &world) {
  map<string, vector<string>> out;
  auto add = [&](string key, const string &what) {
    // "mod:name" is damage 0
    size_t c = key.rfind(':');
    if (c == string::npos || key.find(':') == c || key.find_first_not_of("0123456789", c + 1) != string::npos) key += ":0";
    auto &v = out[key];
    if (find(v.begin(), v.end(), what) == v.end() && v.size() < 6) v.push_back(what);
  };
  // "dreamcraft.lootbag.group.tier_1_lv" -> "Tier 1 LV"
  auto bag_name = [](string g) {
    if (size_t d = g.rfind('.'); d != string::npos) g = g.substr(d + 1);
    for (size_t i = 0; i < g.size(); i++) {
      if (g[i] == '_') g[i] = ' ';
      if (i == 0 || g[i - 1] == ' ') g[i] = toupper(g[i]);
    }
    for (const char *t : {" Lv", " Mv", " Hv", " Ev", " Iv", " Luv", " Zpm", " Uv", " Uhv", " Ae"})
      if (g.size() >= strlen(t) && g.compare(g.size() - strlen(t), string::npos, t) == 0)
        for (size_t i = g.size() - strlen(t) + 1; i < g.size(); i++) g[i] = toupper(g[i]);
    return g;
  };
  path bags = world.parent_path() / "config" / "EnhancedLootBags" / "LootBags.xml";
  if (exists(bags)) {
    string xml = readFile(bags), group;
    auto attr = [](const string &tag, const char *name) {
      string k = string(" ") + name + "=\"";
      size_t a = tag.find(k);
      if (a == string::npos) return string();
      a += k.size();
      return tag.substr(a, tag.find('"', a) - a);
    };
    for (size_t at = 0; (at = xml.find('<', at)) != string::npos; at++) {
      size_t end = xml.find('>', at);
      if (end == string::npos) break;
      string tag = xml.substr(at, end - at);
      if (tag.compare(0, 10, "<LootGroup") == 0) group = bag_name(attr(tag, "GroupName"));
      else if (tag.compare(0, 5, "<Loot") == 0 && tag.compare(0, 10, "<LootGroups") != 0 && !group.empty())
        if (string item = attr(tag, "ItemName"); !item.empty()) add(item, "loot bag: " + group);
    }
  }
  path quests = world / "betterquesting" / "QuestDatabase.json";
  if (exists(quests)) {
    try {
      json db = json::parse(readFile(quests));
      // keep the copy alive, items() only refers into it
      const json all = db.value("questDatabase:9", json::object());
      for (auto &[id, q] : all.items()) {
        string name;
        if (auto p = q.find("properties:10"); p != q.end())
          if (auto b = p->find("betterquesting:10"); b != p->end()) name = b->value("name:8", "");
        // without its colour codes ("§c§lIndustrial Water Purification")
        string clean;
        for (size_t i = 0; i < name.size(); i++) {
          if ((unsigned char)name[i] == 0xc2 && i + 1 < name.size() && (unsigned char)name[i + 1] == 0xa7) { i += 2; continue; }
          clean += name[i];
        }
        function<void(const json &)> walk = [&](const json &j) {
          if (j.is_object()) {
            if (j.contains("id:8") && j["id:8"].is_string() && j.contains("Damage:2"))
              add(j["id:8"].get<string>() + ":" + to_string(j["Damage:2"].get<int>()), "quest: " + clean);
            for (auto &[k, v] : j.items()) walk(v);
          }
        };
        if (auto r = q.find("rewards:9"); r != q.end())
          for (auto &[rk, rw] : r->items()) {
            string kind = rw.value("rewardID:8", "");
            if (kind == "bq_standard:item" || kind == "bq_standard:choice") walk(rw);
          }
      }
    } catch (const exception &e) {
      fprintf(stderr, "failed to read %s: %s\n", quests.c_str(), e.what());
    }
  }
  printf("loaded where %zu items come from (loot bags, quest rewards)\n", out.size());
  return out;
}

static void usage(const char *argv0) {
  printf("usage: %s -p <save path> [-l [addr:]port] [-o <textfile.prom>] [-n <items.json>] [-d <texture-dump dir>]\n"
         "  -n  texture-dump's items.json, gives container_items real names (\"Iron Ingot\")\n"
         "  -d  a texture-dump directory: items.json, gt_machines.json, coke_oven.json, and foods.json, recipes.json,\n"
         "      gt_machine_maps.json for the food planner at /foods/\n"
         "  -l  serve prometheus metrics over http (default :9150)\n"
         "  -o  write a node_exporter textfile every 10s. with -o alone there is no http server,\n"
         "      with both -o and -l it does both\n", argv0);
}

int main(int argc, char **argv) {
  char *savepath = NULL;
  char *prom_out = NULL;
  string listen_addr;
  int port = 9150;
  bool listen = false;
  int opt;
  while ((opt = getopt(argc, argv, "p:o:l:n:d:h")) != -1) {
    switch (opt) {
    case 'd':
      load_dump(optarg);
      break;
    case 'n':
      try {
        // keep the document alive, items() only refers into it
        json names = json::parse(readFile(optarg));
        for (auto &[reg, damages] : names.items())
          for (auto &[damage, name] : damages.items()) item_names[reg][atoi(damage.c_str())] = name.get<string>();
        printf("loaded names for %zu items from %s\n", item_names.size(), optarg);
      } catch (const exception &e) {
        fprintf(stderr, "failed to load %s: %s\n", optarg, e.what());
      }
      break;
    case 'p':
      savepath = optarg;
      break;
    case 'o':
      prom_out = optarg;
      break;
    case 'l': {
      listen = true;
      string l = optarg;
      size_t colon = l.rfind(':');
      if (colon == string::npos) {
        port = atoi(l.c_str());
      } else {
        listen_addr = l.substr(0, colon);
        if (listen_addr.size() >= 2 && listen_addr.front() == '[' && listen_addr.back() == ']')
          listen_addr = listen_addr.substr(1, listen_addr.size() - 2);
        port = atoi(l.c_str() + colon + 1);
      }
      break;
    }
    default:
      usage(argv[0]);
      return 1;
    }
  }
  if (!savepath) {
    puts("error, specify a save path with `-p <path>`");
    usage(argv[0]);
    return 1;
  }
  const path save{savepath};
  if (foods_loaded()) foods_set_sources(load_sources(save));
  // the textfile, like the original exporter wrote for node_exporter's textfile collector
  auto write_textfile = [save, prom_out]() {
    const string tmp = string(prom_out) + ".tmp";
    while (true) {
      string out;
      collect_all(save, out);
      FILE *fh = fopen(tmp.c_str(), "w");
      if (fh) {
        fwrite(out.data(), 1, out.size(), fh);
        fclose(fh);
        // atomic replace so node_exporter never reads a half written file
        rename(tmp.c_str(), prom_out);
      } else {
        perror(tmp.c_str());
      }
      sleep(10);
    }
  };
  if (prom_out && !listen) {
    write_textfile();
    return 0;
  }
  // collecting only reads the save, the file and http scrapes can run side by side
  if (prom_out) thread(write_textfile).detach();
  MetricsServer server(listen_addr, port);
  server.addCollector([save](string &out) { collect_all(save, out); });
  // the food planner page and its data
  server.addHandler([save](const string &target, MetricsServer::Response &r) {
    if (target == "/foods") {
      r.status = "301 Moved Permanently";
      r.ctype = "text/plain";
      r.headers = "Location: /foods/\r\n";
      return true;
    }
    if (target == "/foods/" || target == "/foods/index.html") {
      r.status = "200 OK";
      r.ctype = "text/html; charset=utf-8";
      r.body = foods_html;
      return true;
    }
    // the recipe search
    auto param = [&](const char *name) {
      // a value of the query string, %XX and + decoded
      string want = string(name) + "=";
      for (size_t at = 0; at <= r.query.size();) {
        size_t end = r.query.find('&', at);
        if (end == string::npos) end = r.query.size();
        if (r.query.compare(at, want.size(), want) == 0) {
          string v;
          for (size_t i = at + want.size(); i < end; i++) {
            if (r.query[i] == '+') v += ' ';
            else if (r.query[i] == '%' && i + 2 < end + 1 && isxdigit(r.query[i + 1]) && isxdigit(r.query[i + 2])) {
              v += (char)stoi(r.query.substr(i + 1, 2), nullptr, 16);
              i += 2;
            } else v += r.query[i];
          }
          return v;
        }
        at = end + 1;
      }
      return string();
    };
    if (target == "/recipes") {
      r.status = "301 Moved Permanently";
      r.ctype = "text/plain";
      r.headers = "Location: /recipes/\r\n";
      return true;
    }
    if (target == "/recipes/" || target == "/recipes/index.html") {
      r.status = "200 OK";
      r.ctype = "text/html; charset=utf-8";
      r.body = recipes_html;
      return true;
    }
    if (target == "/recipes/icons.png" || target == "/foods/icons.png") {
      if (recipes_icons_png().empty()) return false;
      r.status = "200 OK";
      r.ctype = "image/png";
      r.body = recipes_icons_png();
      // pages ask for it by its contents' hash (icons.png?v=...), a new sheet is a new address
      r.headers = "Cache-Control: public, max-age=31536000, immutable\r\n";
      return true;
    }
    if (target == "/recipes/convert.json") {
      static once_flag first;
      call_once(first, [&] { string out; collect_containers(save, out); });
      set<string> ban;
      string b = param("ban");
      for (size_t at = 0; at < b.size();) {
        size_t end = b.find(',', at);
        if (end == string::npos) end = b.size();
        if (end > at) ban.insert(b.substr(at, end - at));
        at = end + 1;
      }
      r.status = "200 OK";
      r.ctype = "application/json";
      r.body = recipes_convert_json(param("from"), param("to"), param("group"), ban);
      return true;
    }
    if (target == "/recipes/search.json" || target == "/recipes/item.json" || target == "/recipes/groups.json") {
      static once_flag first;
      call_once(first, [&] { string out; collect_containers(save, out); });
      r.status = "200 OK";
      r.ctype = "application/json";
      r.body = target == "/recipes/search.json" ? recipes_search_json(param("q"))
             : target == "/recipes/groups.json" ? recipes_groups_json()
             : recipes_item_json(param("key"), param("group"), param("recipe").empty() ? -1 : atoi(param("recipe").c_str()),
                                 param("qty").empty() ? 0 : atof(param("qty").c_str()), [&] {
                                   // ban=<fingerprint>,<fingerprint>: recipes turned off on the page
                                   set<string> ban;
                                   string b = param("ban");
                                   for (size_t at = 0; at < b.size();) {
                                     size_t end = b.find(',', at);
                                     if (end == string::npos) end = b.size();
                                     if (end > at) ban.insert(b.substr(at, end - at));
                                     at = end + 1;
                                   }
                                   return ban;
                                 }());
      return true;
    }
    if (target == "/foods/state.json") {
      // a page opened before any scrape: collect once so there's a snapshot
      static once_flag first;
      call_once(first, [&] { string out; collect_containers(save, out); });
      r.status = "200 OK";
      r.ctype = "application/json";
      r.body = foods_state_json();
      return true;
    }
    return false;
  });
  server.serve();
  return 0;
}
