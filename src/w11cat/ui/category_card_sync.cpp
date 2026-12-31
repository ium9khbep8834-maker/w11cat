#include "ui/category_card_sync.h"
#include "core/log.h"
#include "core/perf.h"
#include "model/card_layout.h"
#include "model/startmenu_classes.h"
#include "platform/winrt_class.h"
#include <mutex>

using namespace winrt;
namespace wf = winrt::Windows::Foundation;
namespace wfc = winrt::Windows::Foundation::Collections;
namespace wuxc = winrt::Windows::UI::Xaml::Controls;
using w11platform::ClassOfObj;
using w11sm::IsTileClass;

namespace w11ui {
namespace {

std::mutex g_stackMu;
std::map<std::wstring, wf::IInspectable> g_stackCache;

void ClearObservableVector(wfc::IObservableVector<wf::IInspectable> const& v) {
    while (v.Size() > 0) v.RemoveAt(v.Size() - 1);
}

bool RewriteVectorItems(wfc::IVector<wf::IInspectable> const& vec,
                        std::vector<wf::IInspectable> const& items, bool& changed) {
    changed = false;
    uint32_t cur = vec.Size();
    bool same = cur == (uint32_t)items.size();
    if (same) {
        for (uint32_t i = 0; i < cur; i++) {
            auto e = vec.GetAt(i);
            if (!e || winrt::get_abi(e) != winrt::get_abi(items[i])) { same = false; break; }
        }
    }
    if (same) return true;
    try {
        while (vec.Size() > 0) vec.RemoveAt(vec.Size() - 1);
        for (auto const& o : items) vec.Append(o);
        changed = true;
        return true;
    } catch (hresult_error const& e) {
        Log(L"[card] stack rewrite failed hresult 0x%08X", (unsigned)e.code().value);
        return false;
    } catch (...) {
        Log(L"[card] stack rewrite failed (unknown exception)");
        return false;
    }
}

} // namespace

void ResetCardSyncState() {
    std::lock_guard<std::mutex> lk(g_stackMu);
    g_stackCache.clear();
    w11perf::Gauge("cache.stack", 0.0);
}

void SyncCardItems(wuxc::ItemsControl const& ic, std::wstring const& key,
                   CardSnapshotProvider const& snapshot) {
    CardSyncSnapshot snap = snapshot(key);
    if (!snap.dirty) {
        w11perf::Add("card.sync.notDirty", 1);
        return;
    }
    w11perf::Scope syncScope("card.sync");

    wf::IInspectable cachedStack{nullptr};
    {
        w11perf::Scope cacheScope("card.cacheLookup");
        std::lock_guard<std::mutex> lk(g_stackMu);
        auto itCache = g_stackCache.find(key);
        if (itCache != g_stackCache.end()) cachedStack = itCache->second;
    }

    wfc::IObservableVector<wf::IInspectable> ov{nullptr};
    {
        w11perf::Scope sourceScope("card.getSource");
        auto src = ic.ItemsSource();
        ov = src.try_as<wfc::IObservableVector<wf::IInspectable>>();
    }
    if (!ov) {
        w11perf::Add("card.fail.noSource", 1);
        syncScope.fail();
        return;
    }

    std::vector<w11card::SeqItem> curSeq;
    std::vector<wf::IInspectable> opaqueObjs;
    uint32_t unknownTiles = 0;
    auto addPreviewItem = [&](wf::IInspectable const& el) {
        if (!el) return;
        std::wstring cls = ClassOfObj(el);
        if (IsTileClass(cls)) {
            auto it = snap.abiToId.find(winrt::get_abi(el));
            if (it != snap.abiToId.end()) {
                w11card::SeqItem s;
                s.kind = w11card::SeqItem::Kind::Tile;
                s.appId = it->second;
                curSeq.push_back(s);
                return;
            }
            if (cls == L"StartMenu.AllAppsTileViewModel") {
                // Unmappable regular tile: never leave it as a blank slot.
                unknownTiles++;
                return;
            }
            // SuiteTile / preview wrapper: preserve as opaque nested item.
        }
        w11card::SeqItem s;
        s.kind = w11card::SeqItem::Kind::Nested;
        s.opaqueId = (uint32_t)opaqueObjs.size();
        opaqueObjs.push_back(el);
        curSeq.push_back(s);
    };

    wf::IInspectable stackObj{nullptr};
    bool stackFound = false;
    {
        w11perf::Scope classifyScope("card.classify");
        uint32_t cur = ov.Size();
        w11perf::Add("card.preview.items", cur);
        for (uint32_t i = 0; i < cur; i++) {
            auto el = ov.GetAt(i);
            std::wstring cls = ClassOfObj(el);
            if (w11sm::IsOverflowStackClass(cls)) {
                if (!stackFound) {
                    stackFound = true;
                    stackObj = el;
                    w11perf::Add("card.preview.stackObjects", 1);
                    // Flatten the native overflow stack items into the effective preview order.
                    w11perf::Scope stackReadScope("card.stackRead");
                    try {
                        auto iv = el.try_as<wfc::IVector<wf::IInspectable>>();
                        if (iv) {
                            uint32_t inner = iv.Size();
                            w11perf::Add("card.stackReadItems", inner);
                            for (uint32_t k = 0; k < inner; k++) addPreviewItem(iv.GetAt(k));
                        }
                    } catch (hresult_error const& e) {
                        stackReadScope.fail();
                        w11perf::Add("card.fail.stackRead", 1);
                        Log(L"[card] stack read failed key=%ls hresult 0x%08X", key.c_str(), (unsigned)e.code().value);
                    } catch (...) {
                        stackReadScope.fail();
                        w11perf::Add("card.fail.stackRead", 1);
                        Log(L"[card] stack read failed key=%ls unknown exception", key.c_str());
                    }
                    continue;
                }
                // Any additional nested vector is treated as an opaque nested item.
            }
            addPreviewItem(el);
        }
        w11perf::Add("card.preview.nested", opaqueObjs.size());
        w11perf::Add("card.preview.unknownTiles", unknownTiles);
    }
    if (!stackObj) stackObj = cachedStack;
    if (stackFound && stackObj) {
        std::lock_guard<std::mutex> lk(g_stackMu);
        g_stackCache[key] = stackObj;
        w11perf::Gauge("cache.stack", (double)g_stackCache.size());
    }
    wfc::IVector<wf::IInspectable> stackVec{nullptr};
    {
        w11perf::Scope stackLookupScope("card.stackLookup");
        if (stackObj) stackVec = stackObj.try_as<wfc::IVector<wf::IInspectable>>();
    }
    bool hasUsableStack = stackVec != nullptr;

    w11card::CardLayout plan;
    {
        w11perf::Scope planScope("card.plan");
        plan = w11card::PlanCardLayout(curSeq, snap.desiredIds, hasUsableStack);
    }
    std::vector<wf::IInspectable> topObjs;
    std::vector<wf::IInspectable> overflowObjs;
    {
        w11perf::Scope resolveScope("card.resolve");
        auto resolveItems = [&](std::vector<w11card::SeqItem> const& seq) {
            std::vector<wf::IInspectable> out;
            for (auto const& it : seq) {
                if (it.kind == w11card::SeqItem::Kind::Tile) {
                    auto f = snap.desiredVms.find(it.appId);
                    if (f != snap.desiredVms.end() && f->second) out.push_back(f->second);
                } else if (it.opaqueId < opaqueObjs.size() && opaqueObjs[it.opaqueId]) {
                    out.push_back(opaqueObjs[it.opaqueId]);
                }
            }
            return out;
        };
        topObjs = resolveItems(plan.topSlots);
        overflowObjs = resolveItems(plan.overflowItems);
    }

    bool changed = false;
    if (plan.overflow && stackVec) {
        w11perf::Scope stackWriteScope("card.stackWrite");
        bool stackChanged = false;
        if (!RewriteVectorItems(stackVec, overflowObjs, stackChanged)) {
            stackWriteScope.fail();
            w11perf::Add("card.fail.stackWrite", 1);
            // Fallback: keep the native stack object but leave its previous content.
        } else if (stackChanged) {
            w11perf::Add("card.stackChanged", 1);
        }
        if (stackChanged) changed = true;
    }
    std::vector<wf::IInspectable> target = topObjs;
    if (plan.overflow && stackObj) target.push_back(stackObj);

    bool sameTop = false;
    {
        w11perf::Scope compareScope("card.topCompare");
        sameTop = ov.Size() == (uint32_t)target.size();
        if (sameTop) {
            for (uint32_t i = 0; i < ov.Size(); i++) {
                auto e = ov.GetAt(i);
                if (!e || winrt::get_abi(e) != winrt::get_abi(target[i])) { sameTop = false; break; }
            }
        }
    }
    if (!sameTop) {
        w11perf::Scope writeScope("card.itemsWrite");
        try {
            ClearObservableVector(ov);
            for (auto const& o : target) ov.Append(o);
            changed = true;
            w11perf::Add("card.topChanged", 1);
        } catch (hresult_error const& e) {
            writeScope.fail();
            syncScope.fail();
            w11perf::Add("card.fail.topWrite", 1);
            Log(L"[card] sync failed key=%ls hresult 0x%08X", key.c_str(), (unsigned)e.code().value);
            return;
        }
    } else {
        w11perf::Add("card.unchanged", 1);
    }
    if (changed) {
        w11perf::Add("card.changed", 1);
        uint32_t nestedInTop = 0;
        for (auto const& it : plan.topSlots) if (it.kind == w11card::SeqItem::Kind::Nested) nestedInTop++;
        std::wstring suffix = unknownTiles ? (L", droppedUnknown=" + std::to_wstring(unknownTiles)) : L"";
        Log(L"[card] sync key=%ls top=%u nested=%u overflow=%d overflowItems=%u (desired=%u%ls)",
            key.c_str(), (unsigned)topObjs.size(), nestedInTop, plan.overflow ? 1 : 0,
            (unsigned)overflowObjs.size(), (unsigned)snap.desiredIds.size(), suffix.c_str());
    }
}

} // namespace w11ui
