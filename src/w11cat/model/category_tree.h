// Pure tree model for nested categories (WinRT-free, offline unit tested).
// Single source of truth: CustomCategory::parent. Sibling order is the relative
// order of entries in Config::customs (children lists are always derived).
#pragma once
#include "storage/config_store.h"
#include <string>
#include <utility>
#include <vector>

constexpr size_t kMaxCategoryDepth = 32;
// Product-level nesting cap (stage 7.2-E: five levels, root = level 1).
// Used by load normalization, create and move validation; kMaxCategoryDepth stays
// as an internal safety bound for pure tree helpers.
constexpr size_t kMaxProductCategoryDepth = 5;

struct TreeResult {
    bool ok = false;
    std::wstring error;
};

struct CategoryTarget {
    std::wstring key;
    std::wstring label;   // "A / B / C" path label
    size_t depth = 0;     // 0-based depth (root = 0)
    bool isNative = false;
};

// Structural validity of a parent value: "" | "cat:<N>" | "custom:<id>".
bool IsValidParentSpec(std::wstring const& parent);
bool IsRootParent(std::wstring const& parent);

// ---- queries (pure, no mutation) ----
std::wstring ParentKeyOf(Config const& cfg, std::wstring const& key);
std::vector<std::wstring> ChildKeysOf(Config const& cfg, std::wstring const& parentKey);
size_t CategoryDepthOf(Config const& cfg, std::wstring const& key); // root = 1
bool IsDescendantOf(Config const& cfg, std::wstring const& candidate, std::wstring const& ancestor);
std::vector<std::wstring> PathKeysOf(Config const& cfg, std::wstring const& key);
// "wanted", or "wanted 2", "wanted 3"... so siblings never share a display name.
std::wstring UniqueSiblingName(Config const& cfg, std::wstring const& parentKey, std::wstring const& wanted);
// Ordered move targets: native categories, then custom nodes in tree order.
// `excludeSubtreeOf` (custom key) and its descendants are omitted.
std::vector<CategoryTarget> ListCategoryTargets(Config const& cfg,
                                                std::vector<std::pair<std::wstring, std::wstring>> const& nativeRoots,
                                                std::wstring const& excludeSubtreeOf);

// Repairs malformed / dangling / cyclic / too-deep parent links (-> root) and
// drops appDest entries pointing at missing custom nodes. Valid data is kept
// untouched. Returns a human-readable warning per repair.
std::vector<std::wstring> NormalizeCategoryTree(Config& cfg);

// ---- mutations (validate first; cfg untouched on failure) ----
TreeResult CreateCustomUnder(Config& cfg, std::wstring const& id, std::wstring const& name, std::wstring const& parent);
TreeResult RenameCustom(Config& cfg, std::wstring const& key, std::wstring const& newName);
TreeResult MoveCustom(Config& cfg, std::wstring const& key, std::wstring const& newParent);
TreeResult DeleteCustom(Config& cfg, std::wstring const& key, bool recursive);
TreeResult RestoreAppToNative(Config& cfg, std::wstring const& app);
