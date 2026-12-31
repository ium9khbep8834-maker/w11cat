// View-only navigation state for the expanded-category panel (WinRT-free).
// It is NOT a second source of truth: every entry is a stable category key
// (cat:<N> / custom:<id>) that is re-validated against Config on every use.
// The category tree remains authoritative (model/category_tree.*).
#pragma once
#include "model/category_tree.h"
#include "storage/config_store.h"
#include <string>
#include <vector>

struct PanelNav {
    bool active = false;
    std::wstring rootKey;             // category whose panel session is open
    std::vector<std::wstring> stack;  // [rootKey, ..., currentKey]
    unsigned long long gen = 0;       // bumped on every navigation change (stale-callback guard)
};

// A captured menu action context: the category it was opened for + nav generation.
struct PanelMenuCtx {
    std::wstring key;
    unsigned long long gen = 0;
    bool valid = false;
};

// ---- queries ----
bool PanelCategoryExists(Config const& cfg, std::wstring const& key);
std::wstring PanelNavCurrent(PanelNav const& nav);
bool PanelNavCanGoBack(PanelNav const& nav);
size_t PanelNavDepth(PanelNav const& nav);

// ---- session / navigation (all validate against cfg; on failure nav is unchanged) ----
bool PanelNavStart(PanelNav& nav, Config const& cfg, std::wstring const& key);
bool PanelNavPush(PanelNav& nav, Config const& cfg, std::wstring const& childKey);
bool PanelNavBack(PanelNav& nav, Config const& cfg);
void PanelNavReset(PanelNav& nav);
// After config changes (delete / move / rename): drop missing entries and rebuild
// the ancestor chain from the deepest surviving node, so the stack always follows
// the real parent links. Becomes inactive when nothing survives.
void PanelNavReconcile(PanelNav& nav, Config const& cfg);

// ---- stale menu-callback guard ----
PanelMenuCtx PanelNavCaptureMenu(PanelNav const& nav);
bool PanelNavMenuStillValid(PanelNav const& nav, Config const& cfg, PanelMenuCtx const& ctx);

// ---- parent resolution for "new subcategory" ----
// Blank-area right-click in the root view (nav inactive) creates at root ("");
// inside an open panel it targets the currently displayed category. An invalid or
// vanished current key is rejected (returns false) - never silently falls back to root.
bool PanelNavParentForCreate(PanelNav const& nav, Config const& cfg, std::wstring& outParent);
// Explicit target (e.g. a card's own key): must exist, otherwise rejected.
bool PanelNavParentForCard(Config const& cfg, std::wstring const& cardKey, std::wstring& outParent);

// ======================= inline implementation (header-only, WinRT-free) =======================
inline bool PanelCategoryExists(Config const& cfg, std::wstring const& key) {
    if (key.empty()) return false;
    if (IsCustomKey(key)) return FindCustomIn(cfg, key) != nullptr;
    return key.rfind(L"cat:", 0) == 0 && CatIdFromKey(key) >= 0;
}

inline std::wstring PanelNavCurrent(PanelNav const& nav) {
    return nav.stack.empty() ? std::wstring() : nav.stack.back();
}
inline bool PanelNavCanGoBack(PanelNav const& nav) { return nav.stack.size() > 1; }
inline size_t PanelNavDepth(PanelNav const& nav) { return nav.stack.size(); }

inline void PanelNavReset(PanelNav& nav) {
    nav.active = false;
    nav.rootKey.clear();
    nav.stack.clear();
    nav.gen++;
}

inline bool PanelNavStart(PanelNav& nav, Config const& cfg, std::wstring const& key) {
    if (!PanelCategoryExists(cfg, key)) return false;
    nav.active = true;
    nav.rootKey = key;
    nav.stack.clear();
    nav.stack.push_back(key);
    nav.gen++;
    return true;
}

inline bool PanelNavPush(PanelNav& nav, Config const& cfg, std::wstring const& childKey) {
    if (!nav.active || nav.stack.empty()) return false;
    if (!PanelCategoryExists(cfg, childKey)) return false;
    if (childKey == nav.stack.back()) return false;
    if (ParentKeyOf(cfg, childKey) != nav.stack.back()) return false; // direct child only
    nav.stack.push_back(childKey);
    nav.gen++;
    return true;
}

inline bool PanelNavBack(PanelNav& nav, Config const& cfg) {
    if (!nav.active || nav.stack.size() <= 1) return false;
    nav.stack.pop_back();
    while (!nav.stack.empty() && !PanelCategoryExists(cfg, nav.stack.back())) nav.stack.pop_back();
    nav.gen++;
    if (nav.stack.empty() || nav.stack.front() != nav.rootKey) {
        nav.active = false;
        nav.stack.clear();
        nav.rootKey.clear();
        return false;
    }
    return true;
}

inline void PanelNavReconcile(PanelNav& nav, Config const& cfg) {
    if (!nav.active) return;
    std::wstring cur = PanelNavCurrent(nav);
    if (PanelCategoryExists(cfg, cur)) {
        std::vector<std::wstring> chain = PathKeysOf(cfg, cur);
        if (!chain.empty()) {
            if (nav.rootKey.empty() || !PanelCategoryExists(cfg, nav.rootKey)) nav.rootKey = chain.front();
            size_t idx = 0;
            bool found = false;
            for (size_t i = 0; i < chain.size(); i++) {
                if (chain[i] == nav.rootKey) { idx = i; found = true; break; }
            }
            std::vector<std::wstring> next;
            if (found) next.assign(chain.begin() + idx, chain.end());
            else { next = chain; nav.rootKey = chain.front(); }
            if (next != nav.stack) { nav.stack.swap(next); nav.gen++; }
            return;
        }
    }
    while (!nav.stack.empty()) {
        nav.stack.pop_back();
        if (!nav.stack.empty() && PanelCategoryExists(cfg, nav.stack.back())) break;
    }
    if (nav.stack.empty() || !PanelCategoryExists(cfg, nav.stack.front())) {
        nav.stack.clear();
        nav.rootKey.clear();
        nav.active = false;
        nav.gen++;
        return;
    }
    nav.rootKey = nav.stack.front();
    nav.gen++;
}

inline PanelMenuCtx PanelNavCaptureMenu(PanelNav const& nav) {
    PanelMenuCtx c;
    c.key = PanelNavCurrent(nav);
    c.gen = nav.gen;
    c.valid = nav.active && !c.key.empty();
    return c;
}

inline bool PanelNavMenuStillValid(PanelNav const& nav, Config const& cfg, PanelMenuCtx const& ctx) {
    if (!ctx.valid || !nav.active) return false;
    if (ctx.gen != nav.gen) return false;
    if (ctx.key != PanelNavCurrent(nav)) return false;
    return PanelCategoryExists(cfg, ctx.key);
}

inline bool PanelNavParentForCreate(PanelNav const& nav, Config const& cfg, std::wstring& outParent) {
    if (!nav.active) { outParent.clear(); return true; } // root view -> root-level category
    std::wstring cur = PanelNavCurrent(nav);
    if (cur.empty() || !PanelCategoryExists(cfg, cur)) return false; // reject, never fall back to root
    outParent = cur;
    return true;
}

inline bool PanelNavParentForCard(Config const& cfg, std::wstring const& cardKey, std::wstring& outParent) {
    if (!PanelCategoryExists(cfg, cardKey)) return false;
    outParent = cardKey;
    return true;
}
