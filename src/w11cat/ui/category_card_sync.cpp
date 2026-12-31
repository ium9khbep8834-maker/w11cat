#include "ui/category_card_sync.h"
#include "core/log.h"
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
}

void SyncCardItems(wuxc::ItemsControl const& ic, std::wstring const& key,
                   CardSnapshotProvider const& snapshot) {
    CardSyncSnapshot snap = snapshot(key);
    if (!snap.dirty) return;

    wf::IInspectable cachedStack{nullptr};
    {
        std::lock_guard<std::mutex> lk(g_stackMu);
        auto itCache = g_stackCache.find(key);
        if (itCache != g_stackCache.end()) cachedStack = itCache->second;
    }

    auto src = ic.ItemsSource();
    auto ov = src.try_as<wfc::IObservableVector<wf::IInspectable>>();
    if (!ov) return;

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
    uint32_t cur = ov.Size();
    for (uint32_t i = 0; i < cur; i++) {
        auto el = ov.GetAt(i);
        std::wstring cls = ClassOfObj(el);
        if (w11sm::IsOverflowStackClass(cls)) {
            if (!stackFound) {
                stackFound = true;
                stackObj = el;
                // Flatten the native overflow stack items into the effective preview order.
                try {
                    auto iv = el.try_as<wfc::IVector<wf::IInspectable>>();
                    if (iv) {
                        uint32_t inner = iv.Size();
                        for (uint32_t k = 0; k < inner; k++) addPreviewItem(iv.GetAt(k));
                    }
                } catch (hresult_error const& e) {
                    Log(L"[card] stack read failed key=%ls hresult 0x%08X", key.c_str(), (unsigned)e.code().value);
                } catch (...) {
                    Log(L"[card] stack read failed key=%ls unknown exception", key.c_str());
                }
                continue;
            }
            // Any additional nested vector is treated as an opaque nested item.
        }
        addPreviewItem(el);
    }
    if (!stackObj) stackObj = cachedStack;
    if (stackFound && stackObj) {
        std::lock_guard<std::mutex> lk(g_stackMu);
        g_stackCache[key] = stackObj;
    }
    wfc::IVector<wf::IInspectable> stackVec{nullptr};
    if (stackObj) stackVec = stackObj.try_as<wfc::IVector<wf::IInspectable>>();
    bool hasUsableStack = stackVec != nullptr;

    w11card::CardLayout plan = w11card::PlanCardLayout(curSeq, snap.desiredIds, hasUsableStack);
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
    std::vector<wf::IInspectable> topObjs = resolveItems(plan.topSlots);
    std::vector<wf::IInspectable> overflowObjs = resolveItems(plan.overflowItems);

    bool changed = false;
    if (plan.overflow && stackVec) {
        bool stackChanged = false;
        if (!RewriteVectorItems(stackVec, overflowObjs, stackChanged)) {
            // Fallback: keep the native stack object but leave its previous content.
        }
        if (stackChanged) changed = true;
    }
    std::vector<wf::IInspectable> target = topObjs;
    if (plan.overflow && stackObj) target.push_back(stackObj);

    bool sameTop = ov.Size() == (uint32_t)target.size();
    if (sameTop) {
        for (uint32_t i = 0; i < ov.Size(); i++) {
            auto e = ov.GetAt(i);
            if (!e || winrt::get_abi(e) != winrt::get_abi(target[i])) { sameTop = false; break; }
        }
    }
    if (!sameTop) {
        try {
            ClearObservableVector(ov);
            for (auto const& o : target) ov.Append(o);
            changed = true;
        } catch (hresult_error const& e) {
            Log(L"[card] sync failed key=%ls hresult 0x%08X", key.c_str(), (unsigned)e.code().value);
            return;
        }
    }
    if (changed) {
        uint32_t nestedInTop = 0;
        for (auto const& it : plan.topSlots) if (it.kind == w11card::SeqItem::Kind::Nested) nestedInTop++;
        std::wstring suffix = unknownTiles ? (L", droppedUnknown=" + std::to_wstring(unknownTiles)) : L"";
        Log(L"[card] sync key=%ls top=%u nested=%u overflow=%d overflowItems=%u (desired=%u%ls)",
            key.c_str(), (unsigned)topObjs.size(), nestedInTop, plan.overflow ? 1 : 0,
            (unsigned)overflowObjs.size(), (unsigned)snap.desiredIds.size(), suffix.c_str());
    }
}

} // namespace w11ui
