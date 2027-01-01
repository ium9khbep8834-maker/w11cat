#include "model/category_tree.h"
#include <algorithm>
#include <set>

namespace {
constexpr size_t kMaxNameLen = 256;

CustomCategory* FindCustom(Config& cfg, std::wstring const& key) {
    return FindCustomIn(cfg, key);
}
CustomCategory const* FindCustom(Config const& cfg, std::wstring const& key) {
    return FindCustomIn(cfg, key);
}

bool ParentExists(Config const& cfg, std::wstring const& parent) {
    if (parent.empty()) return true;
    if (!IsValidParentSpec(parent)) return false;
    if (IsCustomKey(parent)) return FindCustom(cfg, parent) != nullptr;
    return true; // "cat:<N>" with a structurally valid id
}

// Depth with a step guard so corrupt data can never hang; returns 0 for
// unknown / broken chains.
size_t DepthRaw(Config const& cfg, std::wstring const& key) {
    size_t steps = 0;
    std::wstring cur = key;
    while (true) {
        if (++steps > cfg.customs.size() + kMaxCategoryDepth + 8) return 0;
        if (IsCustomKey(cur)) {
            auto const* c = FindCustom(cfg, cur);
            if (!c) return 0;
            if (c->parent.empty()) return steps;
            cur = c->parent;
        } else if (cur.rfind(L"cat:", 0) == 0) {
            return steps;
        } else {
            return 0;
        }
    }
}

std::vector<std::wstring> SubtreeKeys(Config const& cfg, std::wstring const& rootKey) {
    std::vector<std::wstring> out;
    out.push_back(rootKey);
    for (size_t i = 0; i < out.size(); i++) {
        for (auto const& c : cfg.customs) {
            if (c.parent == out[i]) {
                std::wstring k = CustomKey(c.id);
                if (std::find(out.begin(), out.end(), k) == out.end()) out.push_back(k);
            }
        }
    }
    return out;
}

std::vector<size_t> ChildrenIndices(Config const& cfg, std::wstring const& parentKey) {
    std::vector<size_t> out;
    for (size_t i = 0; i < cfg.customs.size(); i++) {
        if (cfg.customs[i].parent == parentKey && CustomKey(cfg.customs[i].id) != parentKey) out.push_back(i);
    }
    return out;
}

std::wstring NameOf(Config const& cfg, std::wstring const& key) {
    if (auto const* c = FindCustom(cfg, key)) return c->name;
    return key;
}
} // namespace

bool IsValidParentSpec(std::wstring const& parent) {
    if (parent.empty()) return true;
    if (parent.size() > 128) return false;
    if (parent.rfind(L"cat:", 0) == 0) return CatIdFromKey(parent) >= 0;
    if (IsCustomKey(parent)) return IsValidCustomId(parent.substr(7));
    return false;
}

bool IsRootParent(std::wstring const& parent) { return parent.empty(); }

std::wstring ParentKeyOf(Config const& cfg, std::wstring const& key) {
    if (auto const* c = FindCustom(cfg, key)) return c->parent;
    return L"";
}

std::vector<std::wstring> ChildKeysOf(Config const& cfg, std::wstring const& parentKey) {
    std::vector<std::wstring> out;
    for (auto const& c : cfg.customs) {
        if (c.parent == parentKey) out.push_back(CustomKey(c.id));
    }
    return out;
}

size_t CategoryDepthOf(Config const& cfg, std::wstring const& key) { return DepthRaw(cfg, key); }

bool IsDescendantOf(Config const& cfg, std::wstring const& candidate, std::wstring const& ancestor) {
    if (candidate.empty() || ancestor.empty() || candidate == ancestor) return false;
    std::wstring cur = candidate;
    for (size_t steps = 0; steps <= cfg.customs.size() + 2; steps++) {
        auto const* c = FindCustom(cfg, cur);
        if (!c) return false;
        std::wstring p = c->parent;
        if (p.empty()) return false;
        if (p == ancestor) return true;
        if (!IsCustomKey(p)) return false;
        cur = p;
    }
    return false;
}

std::vector<std::wstring> PathKeysOf(Config const& cfg, std::wstring const& key) {
    std::vector<std::wstring> out;
    std::wstring cur = key;
    for (size_t steps = 0; steps <= cfg.customs.size() + 2; steps++) {
        if (cur.empty()) break;
        if (std::find(out.begin(), out.end(), cur) != out.end()) break; // corrupt cycle guard
        out.push_back(cur);
        auto const* c = FindCustom(cfg, cur);
        if (!c) break;
        cur = c->parent;
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::wstring UniqueSiblingName(Config const& cfg, std::wstring const& parentKey, std::wstring const& wanted) {
    auto taken = [&](std::wstring const& n) {
        for (auto const& c : cfg.customs) {
            if (c.parent == parentKey && c.name == n) return true;
        }
        return false;
    };
    if (!taken(wanted)) return wanted;
    for (int n = 2; n < 100000; n++) {
        std::wstring cand = wanted + L" " + std::to_wstring(n);
        if (!taken(cand)) return cand;
    }
    return wanted;
}

std::vector<CategoryTarget> ListCategoryTargets(Config const& cfg,
                                                std::vector<std::pair<std::wstring, std::wstring>> const& nativeRoots,
                                                std::wstring const& excludeSubtreeOf) {
    std::vector<CategoryTarget> out;
    auto excluded = [&](std::wstring const& key) {
        return !excludeSubtreeOf.empty() && (key == excludeSubtreeOf || IsDescendantOf(cfg, key, excludeSubtreeOf));
    };
    std::set<std::wstring> visited;
    // Iterative DFS: each frame is (key, label, depth, isNative, childCursor)
    struct Frame {
        std::wstring key;
        std::wstring label;
        size_t depth;
        bool isNative;
        std::vector<size_t> children;
        size_t next;
    };
    auto makeFrame = [&](std::wstring const& key, std::wstring const& label, size_t depth, bool isNative) {
        Frame f;
        f.key = key;
        f.label = label;
        f.depth = depth;
        f.isNative = isNative;
        f.next = 0;
        if (!isNative) f.children = ChildrenIndices(cfg, key);
        else {
            // custom nodes parented under a native category
            for (size_t i = 0; i < cfg.customs.size(); i++) {
                if (cfg.customs[i].parent == key) f.children.push_back(i);
            }
        }
        return f;
    };
    std::vector<Frame> stack;
    auto pushRoot = [&](std::wstring const& key, std::wstring const& label, bool isNative) {
        if (excluded(key) || visited.count(key)) return;
        visited.insert(key);
        out.push_back(CategoryTarget{key, label, 0, isNative});
        stack.push_back(makeFrame(key, label, 0, isNative));
        while (!stack.empty()) {
            Frame& top = stack.back();
            if (top.next >= top.children.size()) {
                stack.pop_back();
                continue;
            }
            size_t ci = top.children[top.next++];
            std::wstring ck = CustomKey(cfg.customs[ci].id);
            if (excluded(ck) || visited.count(ck)) continue;
            visited.insert(ck);
            std::wstring label = top.label + L" / " + cfg.customs[ci].name;
            size_t depth = top.depth + 1;
            out.push_back(CategoryTarget{ck, label, depth, false});
            stack.push_back(makeFrame(ck, label, depth, false));
        }
    };
    for (auto const& nr : nativeRoots) {
        if (nr.first.empty()) continue;
        pushRoot(nr.first, nr.second, true);
    }
    for (auto const& c : cfg.customs) {
        if (!c.parent.empty()) continue;
        pushRoot(CustomKey(c.id), c.name, false);
    }
    return out;
}

std::vector<std::wstring> NormalizeCategoryTree(Config& cfg) {
    std::vector<std::wstring> warns;
    // 1) structural validity / dangling / self reference
    for (auto& c : cfg.customs) {
        if (c.parent.empty()) continue;
        std::wstring own = CustomKey(c.id);
        if (!IsValidParentSpec(c.parent)) {
            warns.push_back(L"node " + own + L": malformed parent -> root");
            c.parent.clear();
        } else if (c.parent == own) {
            warns.push_back(L"node " + own + L": self parent -> root");
            c.parent.clear();
        } else if (IsCustomKey(c.parent) && !FindCustom(cfg, c.parent)) {
            warns.push_back(L"node " + own + L": parent " + c.parent + L" missing -> root");
            c.parent.clear();
        }
    }
    // 2) cycles: break the link of the first node found on a cycle
    for (size_t guard = 0; guard <= cfg.customs.size() + 1; guard++) {
        bool broke = false;
        for (auto& c : cfg.customs) {
            std::wstring own = CustomKey(c.id);
            std::wstring cur = c.parent;
            size_t steps = 0;
            while (!cur.empty() && IsCustomKey(cur) && steps <= cfg.customs.size() + 1) {
                if (cur == own) {
                    warns.push_back(L"node " + own + L": cyclic parent chain -> root");
                    c.parent.clear();
                    broke = true;
                    break;
                }
                auto const* p = FindCustom(cfg, cur);
                if (!p) break;
                cur = p->parent;
                steps++;
            }
            if (broke) break;
        }
        if (!broke) break;
    }
    // 3) depth limit: detach deepest offender to root until all fit
    for (size_t guard = 0; guard <= cfg.customs.size() + 1; guard++) {
        bool fixed = false;
        for (auto& c : cfg.customs) {
            if (c.parent.empty()) continue;
            size_t d = DepthRaw(cfg, CustomKey(c.id));
            if (d == 0 || d > kMaxProductCategoryDepth) {
                warns.push_back(L"node " + CustomKey(c.id) + L": depth exceeds limit -> root");
                c.parent.clear();
                fixed = true;
                break;
            }
        }
        if (!fixed) break;
    }
    // 4) appDest pointing at missing custom nodes -> drop (app returns to native)
    for (auto it = cfg.appDest.begin(); it != cfg.appDest.end();) {
        if (IsCustomKey(it->second) && !FindCustom(cfg, it->second)) {
            warns.push_back(L"appDest '" + it->first + L"' -> missing category " + it->second + L" removed");
            it = cfg.appDest.erase(it);
        } else {
            ++it;
        }
    }
    return warns;
}

TreeResult CreateCustomUnder(Config& cfg, std::wstring const& id, std::wstring const& name, std::wstring const& parent) {
    if (!IsValidCustomId(id)) return {false, L"invalid id"};
    if (name.empty() || name.size() > kMaxNameLen) return {false, L"invalid name"};
    for (auto const& c : cfg.customs) {
        if (c.id == id) return {false, L"duplicate id"};
    }
    if (!ParentExists(cfg, parent)) return {false, L"parent does not exist"};
    size_t base = parent.empty() ? 0 : DepthRaw(cfg, parent);
    if (base + 1 > kMaxProductCategoryDepth) return {false, L"max depth reached"};
    CustomCategory c;
    c.id = id;
    c.name = name;
    c.parent = parent;
    cfg.customs.push_back(std::move(c));
    return {true, L""};
}

TreeResult RenameCustom(Config& cfg, std::wstring const& key, std::wstring const& newName) {
    auto* c = FindCustom(cfg, key);
    if (!c) return {false, L"category does not exist"};
    if (newName.empty() || newName.size() > kMaxNameLen) return {false, L"invalid name"};
    c->name = newName;
    return {true, L""};
}

TreeResult MoveCustom(Config& cfg, std::wstring const& key, std::wstring const& newParent) {
    auto* c = FindCustom(cfg, key);
    if (!c) return {false, L"category does not exist"};
    if (!newParent.empty()) {
        if (!IsValidParentSpec(newParent)) return {false, L"invalid target"};
        if (newParent == key) return {false, L"cannot move into itself"};
        if (IsCustomKey(newParent)) {
            if (!FindCustom(cfg, newParent)) return {false, L"target does not exist"};
            if (IsDescendantOf(cfg, newParent, key)) return {false, L"cannot move into own descendant"};
        }
    }
    // Height of the moved subtree (relative), so the deepest descendant still fits.
    size_t relHeight = 0;
    if (IsCustomKey(key)) {
        for (auto const& k : SubtreeKeys(cfg, key)) {
            size_t d = DepthRaw(cfg, k);
            size_t kd = DepthRaw(cfg, key);
            if (d > kd) relHeight = std::max(relHeight, d - kd);
        }
    }
    size_t newBase = newParent.empty() ? 0 : DepthRaw(cfg, newParent);
    if (newBase + 1 + relHeight > kMaxProductCategoryDepth) return {false, L"max depth reached"};
    c->parent = newParent;
    return {true, L""};
}

TreeResult DeleteCustom(Config& cfg, std::wstring const& key, bool recursive) {
    auto* c = FindCustom(cfg, key);
    if (!c) return {false, L"category does not exist"};
    std::wstring parent = c->parent;

    if (recursive) {
        std::vector<std::wstring> keys = SubtreeKeys(cfg, key);
        std::set<std::wstring> ks(keys.begin(), keys.end());
        for (auto it = cfg.appDest.begin(); it != cfg.appDest.end();) {
            if (ks.count(it->second)) it = cfg.appDest.erase(it);
            else ++it;
        }
        for (auto const& k : keys) cfg.icons.erase(k);
        cfg.customs.erase(std::remove_if(cfg.customs.begin(), cfg.customs.end(),
                                         [&](CustomCategory const& cc) { return ks.count(CustomKey(cc.id)) > 0; }),
                          cfg.customs.end());
        return {true, L""};
    }

    // Promote: children keep their subtree but attach to the removed node's parent.
    for (auto& cc : cfg.customs) {
        if (cc.parent == key) cc.parent = parent;
    }
    // Direct apps: move to parent (custom parent) / override to native parent / restore native at root.
    std::vector<std::wstring> apps = c->apps;
    for (auto const& kv : cfg.appDest) {
        if (kv.second == key && std::find(apps.begin(), apps.end(), kv.first) == apps.end()) apps.push_back(kv.first);
    }
    bool parentIsCustom = IsCustomKey(parent) && FindCustom(cfg, parent) != nullptr;
    for (auto const& app : apps) {
        if (parentIsCustom) {
            auto* pc = FindCustom(cfg, parent);
            if (std::find(pc->apps.begin(), pc->apps.end(), app) == pc->apps.end()) pc->apps.push_back(app);
            cfg.appDest[app] = parent;
        } else if (parent.rfind(L"cat:", 0) == 0) {
            cfg.appDest[app] = parent;
        } else {
            auto it = cfg.appDest.find(app);
            if (it != cfg.appDest.end() && it->second == key) cfg.appDest.erase(it);
        }
    }
    cfg.icons.erase(key);
    cfg.customs.erase(std::remove_if(cfg.customs.begin(), cfg.customs.end(),
                                     [&](CustomCategory const& cc) { return CustomKey(cc.id) == key; }),
                      cfg.customs.end());
    return {true, L""};
}

TreeResult RestoreAppToNative(Config& cfg, std::wstring const& app) {
    if (app.empty()) return {false, L"empty app"};
    for (auto& c : cfg.customs) c.apps.erase(std::remove(c.apps.begin(), c.apps.end(), app), c.apps.end());
    cfg.appDest.erase(app);
    return {true, L""};
}
