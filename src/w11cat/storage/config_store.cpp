#include "storage/config_store.h"
#include "core/log.h"
#include "model/category_tree.h"
#include "model/json.h"
#include "platform/file_utils.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <set>

std::recursive_mutex g_cfgMu;
Config g_cfg;
std::wstring g_cfgPath;
bool g_configReadOnly = false;

std::wstring KeyForCat(int catId) { return L"cat:" + std::to_wstring(catId); }
std::wstring CustomKey(std::wstring const& id) { return L"custom:" + id; }
bool IsCustomKey(std::wstring const& key) { return key.rfind(L"custom:", 0) == 0; }

int CatIdFromKey(std::wstring const& key) {
    if (key.size() <= 4 || key.compare(0, 4, L"cat:") != 0) return -1;
    std::wstring digits = key.substr(4);
    if (digits.size() > 10) return -1;
    if (digits[0] == L'0' && digits.size() > 1) return -1; // reject non-canonical "cat:01"
    long long v = 0;
    for (wchar_t c : digits) {
        if (c < L'0' || c > L'9') return -1;
        v = v * 10 + (long long)(c - L'0');
        if (v > 2147483647LL) return -1;
    }
    return (int)v;
}

bool IsValidCustomId(std::wstring const& id) {
    if (id.empty() || id.size() > 64) return false;
    for (wchar_t c : id) {
        bool ok = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || c == L'_' || c == L'-';
        if (!ok) return false;
    }
    return true;
}

bool IsValidGroupKey(std::wstring const& key) {
    if (key.rfind(L"cat:", 0) == 0) return CatIdFromKey(key) >= 0;
    if (IsCustomKey(key)) return IsValidCustomId(key.substr(7));
    return false;
}

CustomCategory const* FindCustomIn(Config const& cfg, std::wstring const& key) {
    if (!IsCustomKey(key)) return nullptr;
    std::wstring id = key.substr(7);
    for (auto const& c : cfg.customs) if (c.id == id) return &c;
    return nullptr;
}
CustomCategory* FindCustomIn(Config& cfg, std::wstring const& key) {
    if (!IsCustomKey(key)) return nullptr;
    std::wstring id = key.substr(7);
    for (auto& c : cfg.customs) if (c.id == id) return &c;
    return nullptr;
}
CustomCategory* FindCustomByKey(std::wstring const& key) {
    return FindCustomIn(g_cfg, key);
}

namespace {
void BackupFileBestEffort(std::wstring const& path, std::wstring const& suffix, char const* reason) {
    if (path.empty()) return;
    std::wstring bak = path + suffix;
    if (!CopyFileW(path.c_str(), bak.c_str(), FALSE)) {
        Log(L"[cfg] config backup failed (%S) dst=%ls err=%lu", reason, bak.c_str(), GetLastError());
    } else {
        Log(L"[cfg] config backed up (%S) -> %ls", reason, bak.c_str());
    }
}

bool ReadIntField(JVal const& root, char const* key, int& out) {
    auto const* v = root.get(key);
    if (!v || v->t != JVal::T::Num) return false;
    if (!std::isfinite(v->n) || v->n != std::floor(v->n) || v->n < -2147483648.0 || v->n > 2147483647.0) return false;
    out = (int)v->n;
    return true;
}

// Parses the schema shared by legacy v1 and current v2 into cfg. Strict validation
// drops only individually invalid entries (never silently loses valid user data).
void ParseConfigFields(JVal const& root, Config& cfg) {
    constexpr size_t kMaxCustoms = 64;
    constexpr size_t kMaxAppsPerCustom = 500;
    constexpr size_t kMaxRenames = 256;
    constexpr size_t kMaxIcons = 256;
    constexpr size_t kMaxAppDest = 4096;
    constexpr size_t kMaxKeyLen = 128;
    constexpr size_t kMaxNameLen = 256;
    std::set<std::wstring> seenIds;
    if (auto const* cs = root.get("customs"); cs && cs->t == JVal::T::Arr) {
        for (auto const& e : cs->a) {
            if (cfg.customs.size() >= kMaxCustoms) break;
            if (e.t != JVal::T::Obj) continue;
            CustomCategory c;
            c.id = U82W(e.str("id"));
            c.name = U82W(e.str("name"));
            if (!IsValidCustomId(c.id) || c.name.empty() || c.name.size() > kMaxNameLen) continue;
            if (seenIds.count(c.id)) continue;
            // v3 optional "parent": "" | "cat:<N>" | "custom:<id>". Malformed values
            // fall back to root; dangling links are repaired by NormalizeCategoryTree.
            if (auto const* par = e.get("parent"); par && par->t == JVal::T::Str) {
                std::wstring p = U82W(par->s);
                if (p == L"" || (p.size() <= kMaxKeyLen && IsValidParentSpec(p))) c.parent = p;
                else Log(L"[cfg] custom id=%ls has malformed parent spec; treated as root", c.id.c_str());
            }
            if (auto const* apps = e.get("apps"); apps && apps->t == JVal::T::Arr) {
                for (auto const& a : apps->a) {
                    if (c.apps.size() >= kMaxAppsPerCustom) break;
                    if (a.t != JVal::T::Str || a.s.empty() || a.s.size() > kMaxNameLen * 3) continue;
                    std::wstring an = U82W(a.s);
                    if (!an.empty() && an.size() <= kMaxNameLen &&
                        std::find(c.apps.begin(), c.apps.end(), an) == c.apps.end()) {
                        c.apps.push_back(std::move(an));
                    }
                }
            }
            // v4 optional "members": unified order of direct apps and direct child
            // categories. [{"k":"app","v":"<app name>"},{"k":"cat","v":"custom:<id>"}]
            if (auto const* ms = e.get("members"); ms && ms->t == JVal::T::Arr) {
                for (auto const& m : ms->a) {
                    if (c.members.size() >= kMaxAppsPerCustom + kMaxCustoms) break;
                    if (m.t != JVal::T::Obj) continue;
                    std::wstring k = U82W(m.str("k"));
                    std::wstring v = U82W(m.str("v"));
                    if (v.empty() || v.size() > kMaxNameLen * 3) continue;
                    CategoryMember mm;
                    if (k == L"app") {
                        if (v.size() > kMaxNameLen) continue;
                        mm.isCategory = false;
                    } else if (k == L"cat") {
                        if (v.size() > kMaxKeyLen || !IsCustomKey(v) || !IsValidCustomId(v.substr(7))) continue;
                        mm.isCategory = true;
                    } else {
                        continue;
                    }
                    bool dup = false;
                    for (auto const& ex : c.members) if (ex.isCategory == mm.isCategory && ex.ref == v) { dup = true; break; }
                    if (dup) continue;
                    mm.ref = v;
                    c.members.push_back(std::move(mm));
                }
            }
            seenIds.insert(c.id);
            cfg.customs.push_back(std::move(c));
        }
    }
    if (auto const* rn = root.get("renames"); rn && rn->t == JVal::T::Obj) {
        for (auto const& kv : rn->o) {
            if (cfg.renames.size() >= kMaxRenames) break;
            if (kv.second.t != JVal::T::Str || kv.second.s.empty() || kv.second.s.size() > kMaxNameLen * 3) continue;
            std::wstring k = U82W(kv.first), v = U82W(kv.second.s);
            if (!IsValidGroupKey(k) || k.size() > kMaxKeyLen || v.empty() || v.size() > kMaxNameLen) continue;
            cfg.renames[k] = v;
        }
    }
    if (auto const* ic = root.get("icons"); ic && ic->t == JVal::T::Obj) {
        for (auto const& kv : ic->o) {
            if (cfg.icons.size() >= kMaxIcons) break;
            if (kv.second.t != JVal::T::Obj) continue;
            std::wstring k = U82W(kv.first);
            if (!IsValidGroupKey(k) || k.size() > kMaxKeyLen) continue;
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
            if (!p.empty() || !g.empty()) cfg.icons[k] = {p, g};
        }
    }
    if (auto const* ad = root.get("appDest"); ad && ad->t == JVal::T::Obj) {
        for (auto const& kv : ad->o) {
            if (cfg.appDest.size() >= kMaxAppDest) break;
            if (kv.second.t != JVal::T::Str || kv.second.s.empty() || kv.second.s.size() > kMaxNameLen * 3) continue;
            std::wstring k = U82W(kv.first), v = U82W(kv.second.s);
            if (k.empty() || k.size() > kMaxNameLen) continue;
            if (v != L"none" && !IsValidGroupKey(v)) continue;
            cfg.appDest[k] = v;
        }
    }
}
} // namespace

ConfigLoadStatus LoadConfigLocked() {
    g_cfg = Config{};
    g_configReadOnly = false;
    std::string raw;
    if (g_cfgPath.empty() || !ReadFileUtf8(g_cfgPath, raw, 1024 * 1024)) {
        // Missing file is normal first-run; an existing but unreadable/oversize file
        // is treated as corrupt and backed up without blocking startup.
        DWORD attr = g_cfgPath.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(g_cfgPath.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES) {
            Log(L"[cfg] config unreadable or too large; backing up and using defaults");
            BackupFileBestEffort(g_cfgPath, L".corrupt.bak", "unreadable");
            return ConfigLoadStatus::RecoveredCorrupt;
        }
        return ConfigLoadStatus::Missing;
    }
    JVal root;
    if (!JParseDocument(raw, root) || root.t != JVal::T::Obj) {
        Log(L"[cfg] config.json invalid or too complex; backed up, using defaults");
        BackupFileBestEffort(g_cfgPath, L".corrupt.bak", "invalid-json");
        return ConfigLoadStatus::RecoveredCorrupt;
    }
    int version = 0;
    bool hasVersion = (root.get("version") != nullptr);
    if (hasVersion) {
        if (!ReadIntField(root, "version", version) || version < 0) {
            Log(L"[cfg] config.json has invalid version field; backed up, using defaults");
            BackupFileBestEffort(g_cfgPath, L".corrupt.bak", "invalid-version");
            return ConfigLoadStatus::RecoveredCorrupt;
        }
        if (version > kCurrentConfigVersion) {
            // Unknown newer schema: never overwrite or discard it. Keep the original
            // file intact and run read-only with defaults until manually handled.
            g_configReadOnly = true;
            BackupFileBestEffort(g_cfgPath, L".v" + std::to_wstring(version) + L".bak", "unsupported-version");
            Log(L"[cfg] config version %d is newer than supported %d; running read-only with defaults (original file preserved)",
                version, kCurrentConfigVersion);
            return ConfigLoadStatus::UnsupportedVersion;
        }
    } else {
        version = 1; // legacy config without version field
    }
    // Pre-migration backup (once per on-disk version, never overwrites an older
    // backup). The live file itself stays byte-identical until the user's first
    // save, which writes the current schema.
    if (version < kCurrentConfigVersion) {
        std::wstring bak = g_cfgPath + L".v" + std::to_wstring(version) + L".bak";
        if (GetFileAttributesW(bak.c_str()) == INVALID_FILE_ATTRIBUTES) {
            if (CopyFileW(g_cfgPath.c_str(), bak.c_str(), TRUE)) Log(L"[cfg] pre-migration backup -> %ls", bak.c_str());
            else Log(L"[cfg] pre-migration backup failed -> %ls err=%lu", bak.c_str(), GetLastError());
        }
    }
    ParseConfigFields(root, g_cfg);
    // Repair dangling / cyclic / too-deep parent links; valid nodes and user data
    // are preserved and every repair is logged.
    {
        std::vector<std::wstring> warns = NormalizeCategoryTree(g_cfg);
        for (auto const& w : warns) Log(L"[cfg] category tree normalized: %ls", w.c_str());
    }
    // v4 member-model sanitize + back-compat derivation. Runs after tree repair so
    // child references can be validated against surviving nodes.
    {
        for (auto& c : g_cfg.customs) {
            std::wstring myKey = CustomKey(c.id);
            if (c.members.empty()) {
                // v1/v2/v3 semantics: direct child categories in customs order, then apps.
                for (auto const& ck : ChildKeysOf(g_cfg, myKey)) c.members.push_back(CategoryMember{true, ck});
                for (auto const& an : c.apps) c.members.push_back(CategoryMember{false, an});
            } else {
                // Validate: cat refs must point at a direct child; unknown refs dropped.
                std::vector<CategoryMember> kept;
                for (auto const& m : c.members) {
                    if (!m.isCategory) { kept.push_back(m); continue; }
                    CustomCategory const* ch = FindCustomIn(g_cfg, m.ref);
                    if (ch && ch->parent == myKey) kept.push_back(m);
                    else Log(L"[cfg] members: dropped invalid child ref '%ls' in %ls", m.ref.c_str(), myKey.c_str());
                }
                c.members.swap(kept);
            }
            // Keep every direct child and every configured app reachable through the
            // unified order (append missing ones at the end; keeps v3 flows working).
            for (auto const& ck : ChildKeysOf(g_cfg, myKey)) {
                bool found = false;
                for (auto const& m : c.members) if (m.isCategory && m.ref == ck) { found = true; break; }
                if (!found) c.members.push_back(CategoryMember{true, ck});
            }
            for (auto const& an : c.apps) {
                bool found = false;
                for (auto const& m : c.members) if (!m.isCategory && m.ref == an) { found = true; break; }
                if (!found) c.members.push_back(CategoryMember{false, an});
            }
            // apps[] stays the back-compat view: app refs in member order.
            c.apps.clear();
            for (auto const& m : c.members) if (!m.isCategory) c.apps.push_back(m.ref);
        }
    }
    if (version < kCurrentConfigVersion) {
        Log(L"[cfg] migrated config from version %d to %d in memory (written on next save)", version, kCurrentConfigVersion);
        return ConfigLoadStatus::Migrated;
    }
    return ConfigLoadStatus::Loaded;
}

std::string SerializeConfigLocked() {
    std::string j = "{\n  \"version\": " + std::to_string(kCurrentConfigVersion) + ",\n  \"customs\": [";
    for (size_t i = 0; i < g_cfg.customs.size(); i++) {
        auto const& c = g_cfg.customs[i];
        if (i) j += ",";
        j += "\n    {\"id\": \"" + JEsc(W2U8(c.id)) + "\", \"name\": \"" + JEsc(W2U8(c.name)) +
             "\", \"parent\": \"" + JEsc(W2U8(c.parent)) + "\", \"apps\": [";
        for (size_t k = 0; k < c.apps.size(); k++) {
            if (k) j += ", ";
            j += "\"" + JEsc(W2U8(c.apps[k])) + "\"";
        }
        j += "], \"members\": [";
        for (size_t k = 0; k < c.members.size(); k++) {
            auto const& m = c.members[k];
            if (k) j += ", ";
            j += (m.isCategory ? "{\"k\": \"cat\", \"v\": \"" : "{\"k\": \"app\", \"v\": \"") + JEsc(W2U8(m.ref)) + "\"}";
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
