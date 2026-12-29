#pragma once
#include <string>
#include <vector>
#include <map>
#include <mutex>

struct CustomCategory {
    std::wstring id;
    std::wstring name;
    std::vector<std::wstring> apps;
};
struct Config {
    std::vector<CustomCategory> customs;
    std::map<std::wstring, std::wstring> renames;                        // catKey -> display name
    std::map<std::wstring, std::pair<std::wstring, std::wstring>> icons; // catKey -> {path, glyph}
    std::map<std::wstring, std::wstring> appDest;                        // appName -> catKey | "none"
};

extern std::recursive_mutex g_cfgMu;
extern Config g_cfg;
extern std::wstring g_cfgPath;

std::wstring KeyForCat(int catId);
std::wstring CustomKey(std::wstring const& id);
bool IsCustomKey(std::wstring const& key);
int CatIdFromKey(std::wstring const& key);
CustomCategory* FindCustomByKey(std::wstring const& key);

void LoadConfigLocked();
std::string SerializeConfigLocked();
