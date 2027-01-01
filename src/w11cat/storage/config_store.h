#pragma once
#include <string>
#include <vector>
#include <map>
#include <mutex>

// v4 unified member entry: one ordered list per category that mixes direct apps
// and direct child categories. `isCategory == false` -> `ref` is an app display
// name; `true` -> `ref` is a "custom:<id>" key of a direct child.
struct CategoryMember {
    bool isCategory = false;
    std::wstring ref;
};

struct CustomCategory {
    std::wstring id;
    std::wstring name;
    // Parent link: "" (root), "custom:<id>" or "cat:<N>". Single source of truth
    // for the category tree; children are always derived from this field.
    std::wstring parent;
    std::vector<std::wstring> apps;      // back-compat view: apps in member order
    std::vector<CategoryMember> members; // v4 unified order; empty -> derived from parent/apps (v3 semantics)
};
struct Config {
    // In-memory config always reflects the current schema (kCurrentConfigVersion).
    // Older on-disk versions (v1 / v2 / v3) are migrated on load;
    // newer unknown versions put the store into read-only recovery mode.
    std::vector<CustomCategory> customs;
    std::map<std::wstring, std::wstring> renames;                        // catKey -> display name
    std::map<std::wstring, std::pair<std::wstring, std::wstring>> icons; // catKey -> {path, glyph}
    std::map<std::wstring, std::wstring> appDest;                        // appName -> catKey | "none"
};

enum class ConfigLoadStatus {
    Missing,             // no config file: defaults
    Loaded,              // current-version config loaded
    Migrated,            // older version loaded and migrated in memory (saved as current on next write)
    RecoveredCorrupt,    // invalid/unparseable file backed up; defaults loaded
    UnsupportedVersion,  // file from a newer version preserved untouched; read-only defaults
};

// v3 added CustomCategory::parent (nested categories). v4 adds the unified
// members order (apps + child categories interleaved); v1/v2/v3 load unchanged
// with members derived from parent/apps order and are written back as v4 on the
// next user-initiated save.
constexpr int kCurrentConfigVersion = 4;

extern std::recursive_mutex g_cfgMu;
extern Config g_cfg;
extern std::wstring g_cfgPath;
extern bool g_configReadOnly; // true when an unsupported-version file must not be overwritten

std::wstring KeyForCat(int catId);
std::wstring CustomKey(std::wstring const& id);
bool IsCustomKey(std::wstring const& key);
// Strict parse of "cat:<non-negative decimal, no sign/space/leading zero/overflow>";
// returns -1 for any malformed key.
int CatIdFromKey(std::wstring const& key);
bool IsValidCustomId(std::wstring const& id);
bool IsValidGroupKey(std::wstring const& key);
CustomCategory const* FindCustomIn(Config const& cfg, std::wstring const& key);
CustomCategory* FindCustomIn(Config& cfg, std::wstring const& key);
CustomCategory* FindCustomByKey(std::wstring const& key);

ConfigLoadStatus LoadConfigLocked();
std::string SerializeConfigLocked();
