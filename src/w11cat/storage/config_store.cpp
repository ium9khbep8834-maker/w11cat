#include "storage/config_store.h"
#include "core/log.h"
#include "model/json.h"
#include "platform/file_utils.h"
#include <cstdlib>

std::recursive_mutex g_cfgMu;
Config g_cfg;
std::wstring g_cfgPath;

std::wstring KeyForCat(int catId) { return L"cat:" + std::to_wstring(catId); }
std::wstring CustomKey(std::wstring const& id) { return L"custom:" + id; }
bool IsCustomKey(std::wstring const& key) { return key.rfind(L"custom:", 0) == 0; }
int CatIdFromKey(std::wstring const& key) {
    if (key.rfind(L"cat:", 0) != 0) return -1;
    return _wtoi(key.c_str() + 4);
}
CustomCategory* FindCustomByKey(std::wstring const& key) {
    if (!IsCustomKey(key)) return nullptr;
    std::wstring id = key.substr(7);
    for (auto& c : g_cfg.customs) if (c.id == id) return &c;
    return nullptr;
}

void LoadConfigLocked() {
    g_cfg = Config{};
    std::string raw;
    if (!ReadFileUtf8(g_cfgPath, raw, 1024 * 1024)) return;
    JVal root;
    if (!JParseDocument(raw, root) || root.t != JVal::T::Obj) {
        Log(L"[cfg] config.json invalid or too complex; using defaults");
        g_cfg = Config{};
        return;
    }
    constexpr size_t kMaxCustoms = 64;
    constexpr size_t kMaxAppsPerCustom = 500;
    constexpr size_t kMaxRenames = 256;
    constexpr size_t kMaxIcons = 256;
    constexpr size_t kMaxAppDest = 4096;
    constexpr size_t kMaxKeyLen = 128;
    constexpr size_t kMaxNameLen = 256;
    if (auto const* cs = root.get("customs"); cs && cs->t == JVal::T::Arr) {
        for (auto const& e : cs->a) {
            if (g_cfg.customs.size() >= kMaxCustoms) break;
            if (e.t != JVal::T::Obj) continue;
            CustomCategory c;
            c.id = U82W(e.str("id"));
            c.name = U82W(e.str("name"));
            if (c.id.empty() || c.id.size() > kMaxKeyLen || c.name.empty() || c.name.size() > kMaxNameLen) continue;
            if (auto const* apps = e.get("apps"); apps && apps->t == JVal::T::Arr) {
                for (auto const& a : apps->a) {
                    if (c.apps.size() >= kMaxAppsPerCustom) break;
                    if (a.t != JVal::T::Str || a.s.empty() || a.s.size() > kMaxNameLen * 3) continue;
                    std::wstring an = U82W(a.s);
                    if (!an.empty() && an.size() <= kMaxNameLen) c.apps.push_back(std::move(an));
                }
            }
            g_cfg.customs.push_back(std::move(c));
        }
    }
    if (auto const* rn = root.get("renames"); rn && rn->t == JVal::T::Obj) {
        for (auto const& kv : rn->o) {
            if (g_cfg.renames.size() >= kMaxRenames) break;
            if (kv.second.t != JVal::T::Str || kv.second.s.empty() || kv.second.s.size() > kMaxNameLen * 3) continue;
            std::wstring k = U82W(kv.first), v = U82W(kv.second.s);
            if (k.empty() || k.size() > kMaxKeyLen || v.empty() || v.size() > kMaxNameLen) continue;
            g_cfg.renames[k] = v;
        }
    }
    if (auto const* ic = root.get("icons"); ic && ic->t == JVal::T::Obj) {
        for (auto const& kv : ic->o) {
            if (g_cfg.icons.size() >= kMaxIcons) break;
            if (kv.second.t != JVal::T::Obj) continue;
            std::wstring k = U82W(kv.first);
            if (k.empty() || k.size() > kMaxKeyLen) continue;
            std::wstring p = U82W(kv.second.str("path"));
            std::wstring g = U82W(kv.second.str("glyph"));
            if (!p.empty()) {
                std::wstring safe = SafeLocalPath(p, 1024);
                if (safe.empty()) {
                    Log(L"[cfg] ignored unsafe icon path for key=%ls", k.c_str());
                    p.clear();
                } else {
                    p = safe;
                }
            }
            if (g.size() > 16) g.clear();
            if (!p.empty() || !g.empty()) g_cfg.icons[k] = {p, g};
        }
    }
    if (auto const* ad = root.get("appDest"); ad && ad->t == JVal::T::Obj) {
        for (auto const& kv : ad->o) {
            if (g_cfg.appDest.size() >= kMaxAppDest) break;
            if (kv.second.t != JVal::T::Str || kv.second.s.empty() || kv.second.s.size() > kMaxNameLen * 3) continue;
            std::wstring k = U82W(kv.first), v = U82W(kv.second.s);
            if (k.empty() || k.size() > kMaxNameLen || v.size() > kMaxNameLen) continue;
            g_cfg.appDest[k] = v;
        }
    }
}

std::string SerializeConfigLocked() {
    std::string j = "{\n  \"version\": 1,\n  \"customs\": [";
    for (size_t i = 0; i < g_cfg.customs.size(); i++) {
        auto const& c = g_cfg.customs[i];
        if (i) j += ",";
        j += "\n    {\"id\": \"" + JEsc(W2U8(c.id)) + "\", \"name\": \"" + JEsc(W2U8(c.name)) + "\", \"apps\": [";
        for (size_t k = 0; k < c.apps.size(); k++) {
            if (k) j += ", ";
            j += "\"" + JEsc(W2U8(c.apps[k])) + "\"";
        }
        j += "]}";
    }
    j += g_cfg.customs.empty() ? "],\n" : "\n  ],\n";
    j += "  \"renames\": {";
    {
        bool first = true;
        for (auto const& kv : g_cfg.renames) {
            if (!first) j += ",";
            first = false;
            j += "\n    \"" + JEsc(W2U8(kv.first)) + "\": \"" + JEsc(W2U8(kv.second)) + "\"";
        }
        j += first ? "},\n" : "\n  },\n";
    }
    j += "  \"icons\": {";
    {
        bool first = true;
        for (auto const& kv : g_cfg.icons) {
            if (!first) j += ",";
            first = false;
            j += "\n    \"" + JEsc(W2U8(kv.first)) + "\": {\"path\": \"" + JEsc(W2U8(kv.second.first)) + "\", \"glyph\": \"" + JEsc(W2U8(kv.second.second)) + "\"}";
        }
        j += first ? "},\n" : "\n  },\n";
    }
    j += "  \"appDest\": {";
    {
        bool first = true;
        for (auto const& kv : g_cfg.appDest) {
            if (!first) j += ",";
            first = false;
            j += "\n    \"" + JEsc(W2U8(kv.first)) + "\": \"" + JEsc(W2U8(kv.second)) + "\"";
        }
        j += first ? "}\n" : "\n  }\n";
    }
    j += "}\n";
    return j;
}
