// w11cat.dll — Windows 11 原生开始菜单 Category 视图自定义管理扩展
// 通过 Hook StartMenu.dll 原生 ViewModel/事件处理，在完全保留原生分类卡片
// (StartMenu.CategoryControl + AllAppsGroupViewModel) 的前提下提供：
//   右键编辑菜单 / 重命名 / 自定义图标 / 添加移除应用 / 新建删除自定义分类 / 移动应用 / 持久化
// 目标版本：StartMenu.dll 2610.22004.400.0 (Windows 11 26H2 build 26300)
// DEFINED_GUIDS: 让 DEFINE_GUID 在本编译单元内生成 GUID 定义（DECLSPEC_SELECTANY），
// 从而不依赖 uuid.lib / libuuid.a，便于 zig(mingw) 与 MSVC 两条工具链共用同一份源码。
#define INITGUID
#include <windows.h>
#include <winstring.h>
#include <tlhelp32.h>
#if defined(__MINGW32__)
// zig/mingw-w64 头未提供 shobjidl_core.h 的 IInitializeWithWindow，按 ABI 声明（同一 IID）
#include <unknwn.h>
struct __declspec(uuid("3E68D4BD-7135-4D10-8018-9FB6D9F33FA1")) IInitializeWithWindow : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Initialize(HWND hwnd) = 0;
};
__CRT_UUID_DECL(IInitializeWithWindow, 0x3E68D4BD, 0x7135, 0x4D10, 0x80, 0x18, 0x9F, 0xB6, 0xD9, 0xF3, 0x3F, 0xA1)
#else
#include <shobjidl_core.h>
#endif
#include <wincodec.h>
#include <wrl/client.h>
#include <share.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <algorithm>
#include <atomic>
#include <cwctype>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#undef GetCurrentTime
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>
#include <winrt/Windows.UI.Xaml.Input.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Media.Imaging.h>
#include <winrt/Windows.UI.Xaml.Shapes.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Storage.Pickers.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Security.Cryptography.h>

#include "MinHook.h"
#include "image_limits.h"
#include "rva_table.h"

using namespace winrt;
namespace wf = winrt::Windows::Foundation;
namespace wfc = winrt::Windows::Foundation::Collections;
namespace wux = winrt::Windows::UI::Xaml;
namespace wuxc = winrt::Windows::UI::Xaml::Controls;
namespace wuxp = winrt::Windows::UI::Xaml::Controls::Primitives;
namespace wuxi = winrt::Windows::UI::Xaml::Input;
namespace wuxm = winrt::Windows::UI::Xaml::Media;
namespace wuxmi = winrt::Windows::UI::Xaml::Media::Imaging;
namespace wuxs = winrt::Windows::UI::Xaml::Shapes;
namespace wui = winrt::Windows::UI;
namespace wuc = winrt::Windows::UI::Core;
namespace wgi = winrt::Windows::Graphics::Imaging;
namespace wsp = winrt::Windows::Storage::Pickers;
namespace wst = winrt::Windows::Storage;

#include "core/log.h"
#include "core/perf.h"
#include "version_gen.h"
#include "platform/file_utils.h"
#include "platform/winrt_class.h"
#include "model/json.h"
#include "model/app_registry.h"
#include "model/category_model.h"
#include "model/category_tree.h"
#include "model/panel_nav.h"
#include "model/card_layout.h"
#include "model/startmenu_classes.h"
#include "storage/config_store.h"
#include "ui/image_loader.h"
#include "ui/category_card_sync.h"
#include "runtime/lifecycle_core.h"

// Rate-limited log for recoverable unknown exceptions (never fail silently,
// but avoid flooding the log from per-frame visual-tree parsing).
static void LogUnknownException(int line) {
    w11perf::Add("exceptions.unknown", 1);
    static std::atomic<uint64_t> lastLogMs{0};
    static std::atomic<uint32_t> suppressed{0};
    uint64_t now = GetTickCount64();
    uint64_t prev = lastLogMs.load(std::memory_order_relaxed);
    if (now - prev > 5000 && lastLogMs.compare_exchange_strong(prev, now)) {
        Log(L"[warn] recoverable unknown exception caught at line %d (suppressed=%u)", line, (unsigned)suppressed.exchange(0));
    } else {
        suppressed.fetch_add(1, std::memory_order_relaxed);
    }
}

// ================= [E3P-R11] 统一事件时间线 [tl] 与崩溃现场捕获（VEH） =================
// 阶段 7.2-E3 P0 排查基建：
//   - Tl(): 全局递增序号 + QPC(ms) + 线程 ID；仅 runtime\trace.txt 存在且首字符非 '0' 时输出；
//   - VEH：捕获 failfast/异常瞬间的 RIP、异常参数、stowed exception 原始内存与栈回溯模块偏移，
//          以独立原始写入落 crash.log（不经过 Log 的锁/缓冲，避免崩溃线程持锁死锁）。
static std::atomic<uint64_t> g_tlSeq{0};

static bool E3pTraceEnabled() {
    static std::atomic<uint64_t> lastMs{0};
    static std::atomic<bool> cached{false};
    uint64_t now = GetTickCount64();
    uint64_t prev = lastMs.load(std::memory_order_relaxed);
    if (prev && now - prev < 500) return cached.load(std::memory_order_relaxed);
    lastMs.store(now, std::memory_order_relaxed);
    bool on = false;
    HANDLE h = CreateFileW(L"F://w11cat-7.2c-artifacts//stage72e//runtime//trace.txt", GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        char b[16]{}; DWORD r = 0;
        if (ReadFile(h, b, 15, &r, nullptr) && r > 0 && b[0] != '0') on = true;
        CloseHandle(h);
    }
    cached.store(on, std::memory_order_relaxed);
    return on;
}

static void Tl(wchar_t const* fmt, ...) {
    if (!E3pTraceEnabled()) return;
    uint64_t s = g_tlSeq.fetch_add(1, std::memory_order_relaxed) + 1;
    LARGE_INTEGER f{}, c{};
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    uint64_t ms = f.QuadPart ? (uint64_t)((c.QuadPart * (LONGLONG)1000) / f.QuadPart) : 0;
    wchar_t msg[1024];
    va_list ap; va_start(ap, fmt);
    int n = vswprintf(msg, 1024, fmt, ap);
    va_end(ap);
    if (n < 0) msg[0] = 0;
    Log(L"[tl] #%llu qpc=%llu tid=%lu %ls", (unsigned long long)s, (unsigned long long)ms, (unsigned long)GetCurrentThreadId(), msg);
}

static wchar_t g_crashLogPath[900] = {0};
static bool E3pMemReadable(void const* p, size_t n) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(p, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return ((uintptr_t)p + n) <= ((uintptr_t)mbi.BaseAddress + mbi.RegionSize);
}
static void CwStr(wchar_t* buf, int cap, int& len, wchar_t const* s) {
    while (s && *s && len < cap - 1) buf[len++] = *s++;
    buf[len] = 0;
}
static void CwHex(wchar_t* buf, int cap, int& len, unsigned long long v) {
    wchar_t tmp[24]; int t = 0;
    if (!v) tmp[t++] = L'0';
    while (v && t < 20) { unsigned d = (unsigned)(v & 0xF); tmp[t++] = (wchar_t)(d < 10 ? L'0' + d : L'a' + d - 10); v >>= 4; }
    while (t > 0 && len < cap - 1) buf[len++] = tmp[--t];
    buf[len] = 0;
}
static void CwDec(wchar_t* buf, int cap, int& len, unsigned long long v) {
    wchar_t tmp[24]; int t = 0;
    if (!v) tmp[t++] = L'0';
    while (v && t < 20) { tmp[t++] = (wchar_t)(L'0' + (v % 10)); v /= 10; }
    while (t > 0 && len < cap - 1) buf[len++] = tmp[--t];
    buf[len] = 0;
}
static void E3pCrashRaw(wchar_t const* text) {
    if (!g_crashLogPath[0] || !text) return;
    HANDLE h = CreateFileW(g_crashLogPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    char utf8[4096];
    int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, (int)sizeof(utf8), nullptr, nullptr);
    if (n > 1) { DWORD wr = 0; WriteFile(h, utf8, (DWORD)(n - 1), &wr, nullptr); }
    CloseHandle(h);
}
static void E3pFmtModOff(wchar_t* buf, int cap, int& len, unsigned long long addr) {
    HMODULE hm = nullptr;
    unsigned long long base = 0;
    if (addr && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)(uintptr_t)addr, &hm) && hm)
        base = (unsigned long long)(uintptr_t)hm;
    CwStr(buf, cap, len, L"0x"); CwHex(buf, cap, len, addr);
    CwStr(buf, cap, len, L"(base=0x"); CwHex(buf, cap, len, base);
    CwStr(buf, cap, len, L" +0x"); CwHex(buf, cap, len, addr - base); CwStr(buf, cap, len, L")");
}
static LONG CALLBACK E3pVehHandler(PEXCEPTION_POINTERS ep) {
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code == 0x406D1388 || code == 0xE06D7363) return EXCEPTION_CONTINUE_SEARCH;
    wchar_t line[1400]; int len = 0;
    CwStr(line, 1400, len, L"\n[veh] code=0x"); CwHex(line, 1400, len, code);
    CwStr(line, 1400, len, L" tid="); CwDec(line, 1400, len, GetCurrentThreadId());
    if (ep->ContextRecord) {
        CwStr(line, 1400, len, L" rip="); E3pFmtModOff(line, 1400, len, (unsigned long long)ep->ContextRecord->Rip);
        CwStr(line, 1400, len, L" rsp=0x"); CwHex(line, 1400, len, ep->ContextRecord->Rsp);
    }
    CwStr(line, 1400, len, L" nparams="); CwDec(line, 1400, len, ep->ExceptionRecord->NumberParameters);
    for (DWORD i = 0; i < ep->ExceptionRecord->NumberParameters && i < 4; i++) {
        CwStr(line, 1400, len, L" p"); CwDec(line, 1400, len, i);
        CwStr(line, 1400, len, L"=0x"); CwHex(line, 1400, len, (unsigned long long)ep->ExceptionRecord->ExceptionInformation[i]);
    }
    CwStr(line, 1400, len, L"\n"); E3pCrashRaw(line);
    if (code == 0xC0000005 && ep->ContextRecord) {
        // AV 现场：记录全部通用寄存器与栈顶（[rsp] 常为触发间接调用的返回地址）
        auto* c = ep->ContextRecord;
        wchar_t rl[1200]; int rn = 0;
        CwStr(rl, 1200, rn, L"[veh] regs rax="); CwHex(rl, 1200, rn, c->Rax);
        CwStr(rl, 1200, rn, L" rcx="); CwHex(rl, 1200, rn, c->Rcx);
        CwStr(rl, 1200, rn, L" rdx="); CwHex(rl, 1200, rn, c->Rdx);
        CwStr(rl, 1200, rn, L" rbx="); CwHex(rl, 1200, rn, c->Rbx);
        CwStr(rl, 1200, rn, L" rsi="); CwHex(rl, 1200, rn, c->Rsi);
        CwStr(rl, 1200, rn, L" rdi="); CwHex(rl, 1200, rn, c->Rdi);
        CwStr(rl, 1200, rn, L" rbp="); CwHex(rl, 1200, rn, c->Rbp);
        CwStr(rl, 1200, rn, L" r8="); CwHex(rl, 1200, rn, c->R8);
        CwStr(rl, 1200, rn, L" r9="); CwHex(rl, 1200, rn, c->R9);
        CwStr(rl, 1200, rn, L" r10="); CwHex(rl, 1200, rn, c->R10);
        CwStr(rl, 1200, rn, L" r11="); CwHex(rl, 1200, rn, c->R11);
        CwStr(rl, 1200, rn, L" r12="); CwHex(rl, 1200, rn, c->R12);
        CwStr(rl, 1200, rn, L" r13="); CwHex(rl, 1200, rn, c->R13);
        CwStr(rl, 1200, rn, L" r14="); CwHex(rl, 1200, rn, c->R14);
        CwStr(rl, 1200, rn, L" r15="); CwHex(rl, 1200, rn, c->R15);
        CwStr(rl, 1200, rn, L"\n"); E3pCrashRaw(rl);
        unsigned long long sp = (unsigned long long)c->Rsp;
        for (int i = 0; i < 24; i++) {
            unsigned long long v = 0;
            if (!E3pMemReadable((void*)(uintptr_t)(sp + i * 8), 8)) break;
            memcpy(&v, (void*)(uintptr_t)(sp + i * 8), 8);
            wchar_t sl[600]; int sn = 0;
            CwStr(sl, 600, sn, L"[veh] stk[+"); CwDec(sl, 600, sn, i * 8); CwStr(sl, 600, sn, L"]=0x"); CwHex(sl, 600, sn, v);
            CwStr(sl, 600, sn, L" "); E3pFmtModOff(sl, 600, sn, v);
            CwStr(sl, 600, sn, L"\n"); E3pCrashRaw(sl);
        }
    }
    if (code == 0xC000027B && ep->ExceptionRecord->NumberParameters >= 2) {
        for (int which = 0; which < 2; which++) {
            unsigned long long pv = (unsigned long long)ep->ExceptionRecord->ExceptionInformation[which];
            if (!E3pMemReadable((void*)(uintptr_t)pv, 96)) continue;
            unsigned int dw[24]{};
            memcpy(dw, (void*)(uintptr_t)pv, 96);
            wchar_t ln[1200]; int l = 0;
            CwStr(ln, 1200, l, L"[veh] p"); CwDec(ln, 1200, l, which); CwStr(ln, 1200, l, L" struct-dump:");
            for (int k = 0; k < 24; k++) {
                CwStr(ln, 1200, l, L" "); CwHex(ln, 1200, l, dw[k]);
                if (l > 1050) { CwStr(ln, 1200, l, L"\n"); E3pCrashRaw(ln); l = 0; CwStr(ln, 1200, l, L"[veh]   cont:"); }
            }
            CwStr(ln, 1200, l, L"\n"); E3pCrashRaw(ln);
            for (int i = 0; i < 4; i++) {
                unsigned long long q = 0;
                memcpy(&q, (char*)(uintptr_t)pv + i * 8, 8);
                if (q < 0x10000 || !E3pMemReadable((void*)(uintptr_t)q, 96)) continue;
                unsigned int s2[24]{}; memcpy(s2, (void*)(uintptr_t)q, 96);
                wchar_t l2[1600]; int l2n = 0;
                CwStr(l2, 1600, l2n, L"[veh] p"); CwDec(l2, 1600, l2n, which); CwStr(l2, 1600, l2n, L"["); CwDec(l2, 1600, l2n, i); CwStr(l2, 1600, l2n, L"] -> 0x"); CwHex(l2, 1600, l2n, q);
                CwStr(l2, 1600, l2n, L" dw="); for (int k = 0; k < 12; k++) { CwStr(l2, 1600, l2n, L" "); CwHex(l2, 1600, l2n, s2[k]); }
                for (int k = 0; k < 23; k++) {
                    unsigned long long v = 0; memcpy(&v, (char*)(uintptr_t)q + k * 4, 8);
                    if (v > 0x700000000000ULL && v < 0x800000000000ULL) {
                        CwStr(l2, 1600, l2n, L" | code@"); CwDec(l2, 1600, l2n, k * 4); CwStr(l2, 1600, l2n, L"="); E3pFmtModOff(l2, 1600, l2n, v);
                        if (l2n > 1500) break;
                    }
                }
                CwStr(l2, 1600, l2n, L"\n"); E3pCrashRaw(l2);
            }
        }
    }
    void* frames[64]{};
    USHORT nf = RtlCaptureStackBackTrace(0, 64, frames, nullptr);
    for (USHORT i = 0; i < nf; i++) {
        wchar_t fl[600]; int fln = 0;
        CwStr(fl, 600, fln, L"[veh] frame["); CwDec(fl, 600, fln, i); CwStr(fl, 600, fln, L"] ");
        E3pFmtModOff(fl, 600, fln, (unsigned long long)(uintptr_t)frames[i]);
        CwStr(fl, 600, fln, L"\n"); E3pCrashRaw(fl);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static void E3pCrashInit(std::wstring const& dir) {
    std::wstring p = dir + L"\\crash.log";
    if (p.size() < 880) wcsncpy(g_crashLogPath, p.c_str(), 880);
    static bool installed = false;
    if (!installed) { installed = true; AddVectoredExceptionHandler(1, E3pVehHandler); }
    wchar_t mods[900]; int ml = 0;
    wchar_t const* names[] = { L"StartMenu.dll", L"Windows.UI.Xaml.dll", L"ntdll.dll", L"KERNELBASE.dll", L"CoreMessaging.dll", L"Windows.UI.Core.dll" };
    CwStr(mods, 900, ml, L"[veh] ==== attach pid="); CwDec(mods, 900, ml, GetCurrentProcessId()); CwStr(mods, 900, ml, L" mods:");
    for (auto nm : names) {
        HMODULE hm = GetModuleHandleW(nm);
        CwStr(mods, 900, ml, L" "); CwStr(mods, 900, ml, nm); CwStr(mods, 900, ml, L"=0x"); CwHex(mods, 900, ml, (unsigned long long)(uintptr_t)hm);
    }
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)(uintptr_t)&E3pCrashInit, &self))
        { CwStr(mods, 900, ml, L" w11cat=0x"); CwHex(mods, 900, ml, (unsigned long long)(uintptr_t)self); }
    CwStr(mods, 900, ml, L"\n"); E3pCrashRaw(mods);
}

static std::atomic<bool> g_dirty{false};
static void SaveConfigLocked() {
    if (g_configReadOnly) {
        // A newer, unsupported config file exists on disk. Never overwrite it:
        // in-memory edits stay for this session only, the file is preserved as-is.
        Log(L"[cfg] config is read-only (newer schema on disk); changes kept in memory, file NOT overwritten");
        g_dirty.store(true);
        return;
    }
    std::string data = SerializeConfigLocked();
    if (!WriteFileUtf8(g_cfgPath, data)) Log(L"[cfg] save FAILED path=%ls", g_cfgPath.c_str());
    g_dirty.store(true); // 配置变更：下一 tick 立即重放 ApplyPass + VisualPass
}

// ============================================================ 运行时地址（集中定义在 rva_table.h）
using namespace w11rva;
static BYTE* g_base = nullptr;
static DWORD g_startMenuSize = 0;
static bool g_supportedVersion = false;
static bool MemReadable(void const* p, size_t n);

static std::wstring GetModuleVersionString(HMODULE hMod) {
    wchar_t path[1024];
    if (!hMod || !GetModuleFileNameW(hMod, path, 1024)) return L"";
    HMODULE ver = LoadLibraryW(L"version.dll");
    if (!ver) return L"";
    using FnSize = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
    using FnInfo = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
    using FnQuery = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, PUINT);
    auto fSize = (FnSize)GetProcAddress(ver, "GetFileVersionInfoSizeW");
    auto fInfo = (FnInfo)GetProcAddress(ver, "GetFileVersionInfoW");
    auto fQuery = (FnQuery)GetProcAddress(ver, "VerQueryValueW");
    std::wstring result;
    if (fSize && fInfo && fQuery) {
        DWORD dummy = 0;
        DWORD sz = fSize(path, &dummy);
        if (sz > 0 && sz < 1024 * 1024) {
            std::vector<BYTE> buf(sz);
            if (fInfo(path, 0, sz, buf.data())) {
                VS_FIXEDFILEINFO* fi = nullptr;
                UINT len = 0;
                if (fQuery(buf.data(), L"\\", (LPVOID*)&fi, &len) && fi && len >= sizeof(VS_FIXEDFILEINFO)) {
                    wchar_t v[64];
                    swprintf(v, 64, L"%u.%u.%u.%u",
                        (unsigned)HIWORD(fi->dwFileVersionMS), (unsigned)LOWORD(fi->dwFileVersionMS),
                        (unsigned)HIWORD(fi->dwFileVersionLS), (unsigned)LOWORD(fi->dwFileVersionLS));
                    result = v;
                }
            }
        }
    }
    FreeLibrary(ver);
    return result;
}

static DWORD QueryStartMenuModuleSizeOnce() {
    DWORD size = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me)) {
            do {
                if (_wcsicmp(me.szModule, L"StartMenu.dll") == 0) {
                    size = me.modBaseSize;
                    break;
                }
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }
    if (size == 0 && g_base) {
        // During early injection the Toolhelp module snapshot can briefly report
        // SizeOfImage=0; fall back to the loader's module information.
        struct W11ModuleInfo { LPVOID base; DWORD size; LPVOID entry; };
        using GetModInfoFn = BOOL(WINAPI*)(HANDLE, HMODULE, W11ModuleInfo*, DWORD);
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        auto fn = k32 ? (GetModInfoFn)GetProcAddress(k32, "K32GetModuleInformation") : nullptr;
        if (fn) {
            W11ModuleInfo mi{};
            if (fn(GetCurrentProcess(), (HMODULE)g_base, &mi, sizeof(mi))) size = mi.size;
        }
    }
    return size;
}

static void ProbeStartMenuModuleInfo() {
    g_supportedVersion = false;
    g_startMenuSize = 0;
    if (!g_base) return;
    for (int attempt = 0; attempt < 20 && g_startMenuSize == 0; attempt++) {
        g_startMenuSize = QueryStartMenuModuleSizeOnce();
        if (g_startMenuSize > 0) break;
        Sleep(25);
    }
    std::wstring ver = GetModuleVersionString((HMODULE)g_base);
    g_supportedVersion = (ver.size() > 0 && ver == w11rva::kSupportedStartMenuVersion && g_startMenuSize > 0);
    Log(L"[init] StartMenu.dll version=%ls expected=%ls base=%p size=0x%X supported=%d",
        ver.empty() ? L"unknown" : ver.c_str(), w11rva::kSupportedStartMenuVersion, g_base, (unsigned)g_startMenuSize, g_supportedVersion ? 1 : 0);
}

static void* ReadGlobalPtr(DWORD rva) {
    if (!g_base || !g_supportedVersion) return nullptr;
    if (g_startMenuSize && rva + sizeof(void*) > g_startMenuSize) return nullptr;
    void* addr = g_base + rva;
    if (!MemReadable(addr, sizeof(void*))) return nullptr;
    return *(void**)addr;
}

using GetDisplayNameFn = int32_t(__stdcall*)(void* self, void** out);
using GetObjFn = int32_t(__stdcall*)(void* self, void** out);
using GetCatIdFn = int32_t(__stdcall*)(void* self, int32_t* out);
using CreateInstFn = int32_t(__stdcall*)(void* self, HSTRING name, void* resolver, void** out);
using CtxFn = void(__cdecl*)(void* self, void* senderPtr, void* argsPtr);

static GetDisplayNameFn g_getDisplayNameOrig = nullptr;
static GetDisplayNameFn g_getZoomedNameOrig = nullptr;
static GetCatIdFn g_getCategoryId = nullptr;
static GetObjFn g_getApps = nullptr;
static GetObjFn g_getCatGroups = nullptr;      // 指向原始实现（MinHook trampoline）
static GetObjFn g_getCatGroupsOrig = nullptr;  // Hook 后保存的原函数入口
static std::atomic<uint64_t> g_lastApplyMs{0};
static GetDisplayNameFn g_tileGetName = nullptr;
static GetDisplayNameFn g_suiteGetName = nullptr;
static CreateInstFn g_createInst = nullptr;
static void* g_createSelf = nullptr; // IAllAppsGroupViewModelFactory* (factory+8)
static void* g_groupFactoryObj = nullptr; // owned ref

static CtxFn g_ccCtxOrig = nullptr;
static CtxFn g_frameCtxOrig = nullptr;
static CtxFn g_allAppsCtxOrig = nullptr;
static CtxFn g_univTileCtxOrig = nullptr;
static CtxFn g_univTileClickOrig = nullptr;   // [FIX3C] UniversalTileContainer::OnItemClick trampoline
static CtxFn g_seeAllTappedOrig = nullptr;
static CtxFn g_applyTplOrig = nullptr;
// CategoryControl::OnCategoryOpened(void* self)（RVA 0x11DC6C）：原生展开分类（触发 CategoryOpened 事件）
using OnCategoryOpenedFn = void(__cdecl*)(void* self);
static OnCategoryOpenedFn g_onCategoryOpened = nullptr;
static OnCategoryOpenedFn g_onCategoryOpenedOrig = nullptr;   // MinHook trampoline（原生实现）

static bool SigCheck(DWORD rva, BYTE const* sig, size_t len) {
    if (!g_base || !sig || len == 0) return false;
    if (g_startMenuSize && (rva > g_startMenuSize || len > g_startMenuSize - rva)) return false;
    if (!MemReadable(g_base + rva, len)) return false;
    return memcmp(g_base + rva, sig, len) == 0;
}

// ============================================================ 共享状态
static std::atomic<HWND> g_coreHwnd{nullptr};
// 开始菜单是否处于展开状态（由 CoreWindow.VisibilityChanged 事件维护，比看前台窗口可靠）
static bool g_menuVisible = true;
static UINT g_runMsg = 0;
static std::function<void()> g_uiTask;
static std::mutex g_taskMu;
static std::mutex g_uiSeq;   // 串行化 UI 任务投递（worker 与卸载流程不能互相覆盖 g_uiTask）

// UI 线程数据（由 g_cfgMu 保护）
static std::map<void*, std::wstring> g_customPtrToKey;     // group abi -> custom key
static std::map<void*, std::wstring> g_customAbiHistory;   // 曾创建过的自定义组 abi -> key（重开后旧 VM 仍可识别）
static std::map<std::wstring, wf::IInspectable> g_customGroups; // custom key -> group object
static std::map<std::wstring, void*> g_ccImplByKey; // key -> CategoryControl 实现对象 this（OnCategoryOpened 用）
static std::vector<void*> g_implPending;   // 模板应用时 DataContext 尚未就绪的 CategoryControl impl（延迟解析，避免重开后丢映射）
static std::map<void*, void*> g_implByInner; // CategoryControl 内部 XAML 对象 -> 实现对象 this（由卡片元素反查）
// 配置真正改变了应用归属的分组（cat:N / custom:id）：只有这些卡片的槽位需要修正
static std::set<std::wstring> g_dirtyKeys;
static std::map<int, std::wstring> g_nativeNames;          // catId -> native display name
static PanelNav g_nav;   // 面板导航 view 状态（rootKey + stack<key>；数据源仍为 category_tree）

// ================= [FIX3C] 规范 COM 身份工具（隔离构建副本；不改生产分支） =================
// 用 QI(IUnknown) 规范化对象身份：同一 COM 对象的所有接口子对象 QI(IUnknown) 结果一致。
// 禁止用裸默认接口/子接口指针作为跨接口身份；custom 组映射按 canonical IUnknown 维护，
// 组删除即擦除，避免地址复用后命中已销毁对象的旧 key（P0-1 根因之一）。
static void Fix3cRelAbi(void* p) {
    if (!p) return;
    void** vt = *(void***)p;
    if (vt && vt[2]) { typedef uint32_t(__stdcall* RelFn)(void*); ((RelFn)vt[2])(p); }
}
static void* Fix3cCanonicalUnk(void* abi) {
    if (!abi) return nullptr;
    void** vt = *(void***)abi;
    if (!vt || !vt[0]) return nullptr;
    GUID g{};
    if (FAILED(CLSIDFromString(L"{00000000-0000-0000-C000-000000000046}", &g))) return nullptr;
    void* out = nullptr;
    typedef int32_t(__stdcall* QIFn)(void*, GUID const&, void**);
    if (((QIFn)vt[0])(abi, g, &out) != 0) return nullptr;
    return out; // 调用方负责 Fix3cRelAbi
}
static std::map<void*, std::wstring> g_customUnkToKey; // canonical IUnknown -> custom key（仅存活组）
static void Fix3cRegisterCustomGroup(std::wstring const& key, void* groupAbi) {
    void* unk = Fix3cCanonicalUnk(groupAbi);
    if (!unk) return;
    g_customUnkToKey[unk] = key;
    Fix3cRelAbi(unk);
}
static void Fix3cForgetCustomGroup(void* groupAbi) {
    void* unk = Fix3cCanonicalUnk(groupAbi);
    if (!unk) return;
    g_customUnkToKey.erase(unk);
    Fix3cRelAbi(unk);
}

// ================= [E3P] 正式整合层状态（定义前置；函数体见文件后部 [E3P] 区块） =================
struct E3pSuiteRec {
    std::wstring key;
    uint64_t gen = 0;
    uint64_t bornMs = 0;      // 创建时刻；写入父组集合前必须沉降 ≥1200ms（异步 InitializeComponent）
    wf::IInspectable suite;   // AllAppsSuiteViewModel（持有引用）
    void* unk = nullptr;      // canonical IUnknown（仅身份值，不持有引用）
    std::wstring display;
    std::wstring sig;         // 成员签名；变更触发重建（旧对象延迟释放）
};
struct E3pWrapRec {
    std::wstring name;
    wf::IInspectable wrap;    // AllAppsSuiteTileViewModel（持有引用，按应用缓存复用）
};
struct E3pState {
    bool nativeMode = true;   // false = 回退旧 fix3c 合成视图路径（仅排障用）
    uint64_t gen = 0;
    std::map<std::wstring, E3pSuiteRec> suites;   // key -> rec（持有）
    std::map<void*, std::wstring> byUnk;          // canonical unk -> key（仅身份）
    std::map<std::wstring, E3pWrapRec> wraps;     // app name -> 包装磁贴缓存（持有）
    std::vector<E3pSuiteRec> pendingRelease;      // 延迟 1.5s 释放（异步 InitializeComponent）
    uint64_t releaseAtMs = 0;
    std::vector<std::pair<std::wstring, std::wstring>> drill; // (key, display) 弹层下钻栈
    void* lastUtcSelf = nullptr;                  // 最近一次 Suite 点击的 UTC impl（产品返回用）
    wuxc::Button backBtn{nullptr};                // 弹层内产品返回按钮
    void* backBtnModal = nullptr;                 // 已注入按钮的弹层元素
};
static E3pState g_e3p;
static bool E3pNativeMode() { return g_e3p.nativeMode; }
static void E3pResetDrill() {
    if (!g_e3p.drill.empty() || g_e3p.lastUtcSelf) Log(L"[e3p.nav] drill reset (was depth=%u)", (unsigned)g_e3p.drill.size());
    g_e3p.drill.clear();
    g_e3p.lastUtcSelf = nullptr;
}
static void E3pTickRelease() {
    if (!g_e3p.releaseAtMs) return;
    if (GetTickCount64() < g_e3p.releaseAtMs) return;
    g_e3p.releaseAtMs = 0;
    if (!g_e3p.pendingRelease.empty()) {
        Log(L"[e3p] deferred release suites=%d", (int)g_e3p.pendingRelease.size());
        for (auto& rec : g_e3p.pendingRelease) Tl(L"release.suite key=%ls gen=%llu abi=%p", rec.key.c_str(), (unsigned long long)rec.gen, rec.suite ? winrt::get_abi(rec.suite) : nullptr);
    }
    g_e3p.pendingRelease.clear();
}
// 其余 [E3P] 函数（Suite 构造/同步/重放/返回按钮）实现见文件后部 [E3P] 区块
static void E3pModalTick();
static void E3pSyncCustomGroup(void* groupAbi, std::wstring const& key);
static void E3pSyncNativeGroup(void* groupAbi, std::wstring const& key);
static void E3pDropKey(std::wstring const& key);
static void E3pDiag();
static void E3pGoUp();
static void E3pTestGoto(std::wstring const& display);
// AppRegistry 是应用名称/原生分类/身份/存在状态/顺序的唯一数据源；
// g_appVms 仅保存当前快照中 AppId -> WinRT VM 强引用，两者都由 g_cfgMu 保护。
static AppRegistry g_appRegistry;
static std::map<AppId, wf::IInspectable> g_appVms;
static wuxc::MenuFlyout g_activeMenu{nullptr};
static wf::IAsyncOperation<wuxc::ContentDialogResult> g_pendingDialogOp{nullptr};
static wuxc::ContentDialog g_currentDialog{nullptr};
static bool g_dialogHiding = false;
static std::atomic<bool> g_pickerBusy{false};    // 文件选择器打开中，失焦不算菜单收起
static wf::IAsyncOperation<wst::StorageFile> g_pendingPickOp{nullptr};
static std::wstring g_lastSummary;

// ============================================================ DLL 生命周期状态机
// 状态定义与纯决策函数见 runtime/lifecycle_core.h：
//   Unloaded -> Initializing -> Running -> Stopping -> Stopped
//                                     \-> Failed（可重试卸载；保留 worker 句柄与 Hook 状态）
// 规则：WorkerThread 未退出 / Hook 回调未结束前绝不 MH_Uninitialize、绝不丢弃线程句柄；
//       非 Unloaded/Stopped 状态拒绝重新初始化。
using DllState = w11life::State;
static std::atomic<int> g_state{ (int)DllState::Unloaded };
static std::atomic<int> g_hookActive{ 0 };
static HANDLE g_stopEvent = nullptr;
static HANDLE g_workerThread = nullptr;   // 受 g_lifeMu 保护；线程仍存活时绝不 CloseHandle
static DWORD g_workerThreadId = 0;
static std::mutex g_lifeMu;
static bool g_mhInitialized = false;
static bool g_windowEventsInstalled = false;
// Window/CoreWindow event tokens so a re-initialization in the same host does
// not leave old handlers attached (and therefore cannot register duplicates).
static wux::Window g_evWindow{nullptr};
static wuc::CoreWindow g_evCoreWindow{nullptr};
static winrt::event_token g_evWinActivated{};
static winrt::event_token g_evCoreVisibility{};
static winrt::event_token g_evCoreActivated{};
static bool g_evHasWinActivated = false;
static bool g_evHasCoreVisibility = false;
static bool g_evHasCoreActivated = false;

// 每个 Hook 入口都必须在最前面创建 HookCallScope：
//  - 先递增 g_hookActive，再检查状态，保证卸载等待期间不会有未计数的回调在跑；
//  - 状态不是 Running 时直接转发原始实现（trampoline 在 MH_Uninitialize 之前不会被释放）；
//  - 析构时递减 g_hookActive（覆盖原始调用返回后）。
struct HookCallScope {
    bool running = false;
    HookCallScope() {
        g_hookActive.fetch_add(1, std::memory_order_acq_rel);
        running = (g_state.load(std::memory_order_acquire) == (int)DllState::Running);
    }
    ~HookCallScope() { g_hookActive.fetch_sub(1, std::memory_order_acq_rel); }
    HookCallScope(HookCallScope const&) = delete;
    HookCallScope& operator=(HookCallScope const&) = delete;
};

// ============================================================ WinRT 辅助
template <typename T>
static T Borrow(void* abi) {
    T obj{nullptr};
    if (abi) {
        wf::IInspectable insp{nullptr};
        winrt::copy_from_abi(insp, abi);
        try { obj = insp.try_as<T>(); } catch (...) { LogUnknownException(__LINE__); }
    }
    return obj;
}
using w11platform::ClassOfAbi;
using w11platform::ClassOfObj;
using w11sm::IsTileClass;
static std::wstring TakeHStringRaw(void* raw) {
    HSTRING h = (HSTRING)raw;
    if (!h) return L"";
    UINT32 len = 0;
    const wchar_t* p = WindowsGetStringRawBuffer(h, &len);
    std::wstring s(p ? p : L"", len);
    WindowsDeleteString(h);
    return s;
}
static std::wstring GetGroupNativeName(void* groupAbi) {
    if (!g_getDisplayNameOrig || !groupAbi) return L"";
    void* raw = nullptr;
    if (g_getDisplayNameOrig(groupAbi, &raw) == 0 && raw) return TakeHStringRaw(raw);
    return L"";
}
static void* FindInterfacePtrForThunk(void* obj, void* thunkAddr) {
    if (!obj || !thunkAddr || !g_base) return nullptr;
    // cppwinrt 多接口实现对象：扫描对象头部的各接口子对象 vfptr，
    // 找到 vtable 中包含目标 produce thunk 的那个接口指针。
    for (int off = 0; off <= 0x100; off += 8) {
        void** vt = nullptr;
        __try { vt = *(void***)((BYTE*)obj + off); } __except (EXCEPTION_EXECUTE_HANDLER) { break; }
        if (!vt) continue;
        if ((BYTE*)vt < g_base || (BYTE*)vt >= g_base + 0x800000) continue;
        for (int i = 0; i < 20; i++) {
            if (vt[i] == thunkAddr) return (BYTE*)obj + off;
        }
    }
    return nullptr;
}
static std::wstring GetAppNameByClass(void* vmAbi, std::wstring const& cls) {
    if (!vmAbi) return L"";
    void* raw = nullptr;
    int32_t hr = -1;
    if (cls == L"StartMenu.AllAppsSuiteTileViewModel" && g_suiteGetName) {
        void* self = FindInterfacePtrForThunk(vmAbi, (void*)g_suiteGetName);
        if (self) hr = g_suiteGetName(self, &raw);
    } else if (g_tileGetName) {
        void* self = FindInterfacePtrForThunk(vmAbi, (void*)g_tileGetName);
        if (self) hr = g_tileGetName(self, &raw);
    }
    if (hr == 0 && raw) return TakeHStringRaw(raw);
    return L"";
}
static std::wstring GetAppName(wf::IInspectable const& vm) {
    if (!vm) return L"";
    return GetAppNameByClass(winrt::get_abi(vm), ClassOfObj(vm));
}
// ============================================================ Hook: get_DisplayName
static std::wstring GroupKeyOf(void* self) {
    if (!g_getCategoryId || !self) return L"";
    int32_t cat = -1;
    if (g_getCategoryId(self, &cat) == 0 && cat >= 0) return KeyForCat(cat);
    return L"";
}
static int32_t __stdcall GetDisplayName_Hook(void* self, void** out) {
    HookCallScope scope;
    if (!scope.running || !g_getDisplayNameOrig) {
        return g_getDisplayNameOrig ? g_getDisplayNameOrig(self, out) : (int32_t)0x80004005;
    }
    int32_t hr = g_getDisplayNameOrig(self, out);
    w11perf::Add("hook.displayName.calls", 1);
    w11perf::Scope hookScope("hook.displayName.extra");
    try {
        if (hr == 0 && out && *out) {
            std::wstring ov;
            bool has = false;
            {
                std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                auto it = g_customPtrToKey.find(self);
                if (it != g_customPtrToKey.end()) {
                    auto* c = FindCustomByKey(it->second);
                    if (c && !c->name.empty()) { ov = c->name; has = true; }
                } else {
                    auto rn = g_cfg.renames.find(GroupKeyOf(self));
                    if (rn != g_cfg.renames.end() && !rn->second.empty()) { ov = rn->second; has = true; }
                }
            }
            if (has) {
                HSTRING nh = nullptr;
                if (SUCCEEDED(WindowsCreateString(ov.c_str(), (UINT32)ov.size(), &nh))) {
                    WindowsDeleteString((HSTRING)*out);
                    *out = nh;
                }
            }
        }
    } catch (hresult_error const& e) {
        hookScope.fail();
        Log(L"[hook] get_DisplayName override failed 0x%08X", (unsigned)e.code().value);
    } catch (...) {
        hookScope.fail();
        Log(L"[hook] get_DisplayName override failed (unknown exception)");
    }
    return hr;
}
static int32_t __stdcall GetZoomedName_Hook(void* self, void** out) {
    HookCallScope scope;
    if (!scope.running || !g_getZoomedNameOrig) {
        return g_getZoomedNameOrig ? g_getZoomedNameOrig(self, out) : (int32_t)0x80004005;
    }
    int32_t hr = g_getZoomedNameOrig(self, out);
    w11perf::Add("hook.zoomedName.calls", 1);
    w11perf::Scope hookScope("hook.zoomedName.extra");
    try {
        if (hr == 0 && out && *out) {
            std::wstring ov;
            bool has = false;
            {
                std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                auto it = g_customPtrToKey.find(self);
                if (it != g_customPtrToKey.end()) {
                    auto* c = FindCustomByKey(it->second);
                    if (c && !c->name.empty()) { ov = c->name; has = true; }
                } else {
                    auto rn = g_cfg.renames.find(GroupKeyOf(self));
                    if (rn != g_cfg.renames.end() && !rn->second.empty()) { ov = rn->second; has = true; }
                }
            }
            if (has) {
                HSTRING nh = nullptr;
                if (SUCCEEDED(WindowsCreateString(ov.c_str(), (UINT32)ov.size(), &nh))) {
                    WindowsDeleteString((HSTRING)*out);
                    *out = nh;
                }
            }
        }
    } catch (hresult_error const& e) {
        hookScope.fail();
        Log(L"[hook] get_ZoomedOutDisplayName override failed 0x%08X", (unsigned)e.code().value);
    } catch (...) {
        hookScope.fail();
        Log(L"[hook] get_ZoomedOutDisplayName override failed (unknown exception)");
    }
    return hr;
}

// ============================================================ 数据引擎
// AppRegistry is the single source of truth for app identity, display name,
// native category, present state and order. g_appVms only maps current AppIds
// to WinRT VM strong references. All access requires g_cfgMu.

static AppEntry const* FindPresentAppByIdLocked(AppId id) {
    AppEntry const* e = g_appRegistry.FindById(id);
    return (e && e->present) ? e : nullptr;
}
static wf::IInspectable VmForAppIdLocked(AppId id) {
    auto it = g_appVms.find(id);
    return it == g_appVms.end() ? wf::IInspectable{nullptr} : it->second;
}
static void* VmAbiForAppIdLocked(AppId id) {
    auto it = g_appVms.find(id);
    if (it == g_appVms.end() || !it->second) return nullptr;
    return winrt::get_abi(it->second);
}
static AppId FindAppIdByVmAbiLocked(void* abi) {
    if (!abi) return 0;
    for (auto const& kv : g_appVms) {
        if (kv.second && winrt::get_abi(kv.second) == abi) return kv.first;
    }
    return 0;
}
// Apps that only appear in our custom groups (removed from their native group by
// SetGroupApps) still need a stable nativeCat fallback for "move back to native".
static int PreserveNativeCatLocked(uintptr_t vmKey, std::wstring const& name) {
    if (vmKey) {
        for (auto const& kv : g_appRegistry.All()) {
            if (kv.second.vmKey == vmKey) return kv.second.nativeCat;
        }
    }
    bool haveName = false;
    int nameCat = -1;
    for (auto const& kv : g_appRegistry.All()) {
        if (kv.second.name == name) {
            if (!haveName) { nameCat = kv.second.nativeCat; haveName = true; }
        }
    }
    return haveName ? nameCat : -1;
}
// Destination / group plan computation lives in the shared CategoryModel
// (model/category_model.cpp). Production only supplies Config + AppRegistry and
// consumes the pure result; no second membership state is kept here.
static std::vector<AppId> DesiredAppIdsForLocked(std::wstring const& key) {
    w11perf::Scope desiredScope("desired.card");
    w11perf::Add("desired.build.calls", 1);
    std::vector<NativeGroupSnapshot> natives;
    if (!IsCustomKey(key)) {
        int catId = CatIdFromKey(key);
        if (catId < 0) return {};
        natives.push_back(NativeGroupSnapshot{catId, std::wstring(), {}});
    }
    DesiredState ds = BuildDesiredState(g_cfg, g_appRegistry, natives);
    if (IsCustomKey(key)) {
        for (auto const& g : ds.customGroups) if (g.key == key) return g.appIds;
        return {};
    }
    for (auto const& g : ds.nativeGroups) if (g.key == key) return g.appIds;
    return {};
}
// Dialog display compatibility: unique display names in registry order.
static std::vector<std::wstring> PresentUniqueNamesLocked() {
    std::vector<std::wstring> names;
    std::set<std::wstring> seen;
    for (AppId id : g_appRegistry.PresentOrder()) {
        AppEntry const* e = FindPresentAppByIdLocked(id);
        if (!e) continue;
        if (seen.insert(e->name).second) names.push_back(e->name);
    }
    return names;
}
static void ReadGroupApps(void* groupAbi, std::vector<std::pair<AppId, void*>>& out) {
    w11perf::Scope readScope("group.read");
    out.clear();
    if (!g_getApps || !groupAbi) { readScope.fail(); return; }
    void* appsRaw = nullptr;
    if (g_getApps(groupAbi, &appsRaw) != 0 || !appsRaw) { readScope.fail(); return; }
    wf::IInspectable appsInsp{nullptr};
    winrt::attach_abi(appsInsp, appsRaw);
    auto vec = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
    if (!vec) { readScope.fail(); return; }
    uint32_t n = vec.Size();
    for (uint32_t i = 0; i < n; i++) {
        wf::IInspectable el = vec.GetAt(i);
        std::wstring cls = ClassOfObj(el);
        if (!IsTileClass(cls)) continue;
        std::wstring nm = GetAppNameByClass(winrt::get_abi(el), cls);
        if (nm.empty()) continue;
        void* abi = winrt::get_abi(el);
        out.emplace_back(FindAppIdByVmAbiLocked(abi), abi);
    }
}
static void SetGroupApps(void* groupAbi, std::vector<AppId> const& desired, bool keepFolders) {
    (void)keepFolders;
    w11perf::Scope setScope("group.set");
    uint64_t writeOps = 0;
    if (!g_getApps || !groupAbi) { setScope.fail(); return; }
    void* appsRaw = nullptr;
    if (g_getApps(groupAbi, &appsRaw) != 0 || !appsRaw) { setScope.fail(); return; }
    wf::IInspectable appsInsp{nullptr};
    winrt::attach_abi(appsInsp, appsRaw);
    auto vec = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
    if (!vec) { setScope.fail(); return; }

    // 当前分组项：普通应用磁贴映射为 AppId；套件/文件夹等非磁贴对象作为不透明嵌套项保留，
    // 并按原位置（与保留磁贴之间的间隔）合并，不再一律挪到最前。
    std::vector<w11card::SeqItem> curSeq;
    std::vector<wf::IInspectable> opaqueObjs;
    uint32_t nestedCount = 0;
    uint32_t n = vec.Size();
    for (uint32_t i = 0; i < n; i++) {
        wf::IInspectable el = vec.GetAt(i);
        if (!el) continue;
        std::wstring cls = ClassOfObj(el);
        if (IsTileClass(cls)) {
            AppId id = FindAppIdByVmAbiLocked(winrt::get_abi(el));
            if (id != 0) {
                w11card::SeqItem s;
                s.kind = w11card::SeqItem::Kind::Tile;
                s.appId = id;
                curSeq.push_back(s);
                continue;
            }
            // 未登记的磁贴对象：无法映射为 AppId，但也不应静默丢弃
        }
        w11card::SeqItem s;
        s.kind = w11card::SeqItem::Kind::Nested;
        s.opaqueId = (uint32_t)opaqueObjs.size();
        opaqueObjs.push_back(el);
        curSeq.push_back(s);
        nestedCount++;
    }
    std::vector<w11card::SeqItem> merged = w11card::MergeDesiredItems(curSeq, desired);
    std::vector<void*> wantAbis;
    std::vector<wf::IInspectable> wantObjs;
    uint32_t wantTiles = 0;
    uint32_t wantNested = 0;
    for (auto const& it : merged) {
        wf::IInspectable obj{nullptr};
        if (it.kind == w11card::SeqItem::Kind::Tile) {
            obj = VmForAppIdLocked(it.appId);
            if (obj) wantTiles++;
        } else if (it.opaqueId < opaqueObjs.size()) {
            obj = opaqueObjs[it.opaqueId];
            if (obj) wantNested++;
        }
        if (!obj) continue;
        void* a = winrt::get_abi(obj);
        bool dup = false;
        for (auto w : wantAbis) { if (w == a) { dup = true; break; } }
        if (dup) continue;
        wantAbis.push_back(a);
        wantObjs.push_back(obj);
    }
    // 增量同步：先删掉目标里没有的项（从尾往前），再逐位置补齐/替换。
    // 不能整体清空重建 —— 集合一旦瞬时为空，原生展开的分类视图会立刻收起，
    // 表现就是「在展开的分类里移动一个应用就被踢回卡片视图」。
    for (uint32_t i = vec.Size(); i > 0; i--) {
        void* a = winrt::get_abi(vec.GetAt(i - 1));
        bool keep = false;
        for (auto w : wantAbis) { if (w == a) { keep = true; break; } }
        if (!keep) { vec.RemoveAt(i - 1); writeOps++; }
    }
    for (uint32_t i = 0; i < (uint32_t)wantObjs.size(); i++) {
        if (i < vec.Size()) {
            if (winrt::get_abi(vec.GetAt(i)) == wantAbis[i]) continue;
            for (uint32_t j = vec.Size(); j > i; j--) {
                if (winrt::get_abi(vec.GetAt(j - 1)) == wantAbis[i]) { vec.RemoveAt(j - 1); writeOps++; break; }
            }
            vec.InsertAt(i, wantObjs[i]);
            writeOps++;
        } else {
            vec.Append(wantObjs[i]);
            writeOps++;
        }
    }
    while (vec.Size() > (uint32_t)wantObjs.size()) { vec.RemoveAt(vec.Size() - 1); writeOps++; }
    w11perf::Add("group.set.writeOps", writeOps);
    w11perf::Add("group.set.items", wantObjs.size());
    Log(L"[apply] group %p synced -> %d items (%u apps, %u nested) (diff)", groupAbi, (int)wantObjs.size(),
        wantTiles, wantNested);
}

static wf::IInspectable CreateGroup(std::wstring const& name, std::vector<AppId> const& appIds) {
    if (!g_createInst || !g_createSelf || !g_getApps) return nullptr;
    void* resolver = ReadGlobalPtr(RVA_GLOBAL_RESOLVER);
    if (!resolver) return nullptr;
    HSTRING hname = nullptr;
    if (FAILED(WindowsCreateString(name.c_str(), (UINT32)name.size(), &hname))) return nullptr;
    void* out = nullptr;
    int32_t hr = g_createInst(g_createSelf, hname, resolver, &out);
    WindowsDeleteString(hname);
    if (hr != 0 || !out) {
        Log(L"[apply] CreateInstance('%ls') hr=0x%08X out=%p", name.c_str(), (unsigned)hr, out);
        return nullptr;
    }
    wf::IInspectable group{nullptr};
    winrt::attach_abi(group, out);
    void* appsRaw = nullptr;
    if (g_getApps(out, &appsRaw) == 0 && appsRaw) {
        wf::IInspectable appsInsp{nullptr};
        winrt::attach_abi(appsInsp, appsRaw);
        auto appsVec = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
        if (appsVec) {
            for (AppId id : appIds) {
                wf::IInspectable vm = VmForAppIdLocked(id);
                if (vm) appsVec.Append(vm);
            }
        }
    }
    return group;
}
static bool VectorContainsAbi(wfc::IVector<wf::IInspectable> const& vec, void* abi) {
    uint32_t n = vec.Size();
    for (uint32_t i = 0; i < n; i++) {
        try { if (winrt::get_abi(vec.GetAt(i)) == abi) return true; } catch (...) { LogUnknownException(__LINE__); }
    }
    return false;
}
static void RemoveFromVector(wfc::IVector<wf::IInspectable> const& vec, void* abi) {
    for (uint32_t i = vec.Size(); i > 0; i--) {
        try { if (winrt::get_abi(vec.GetAt(i - 1)) == abi) vec.RemoveAt(i - 1); } catch (...) { LogUnknownException(__LINE__); }
    }
}

static void ApplyPass() {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    w11perf::Scope applyScope("apply.total");
    if (!g_base || !g_getCatGroups || !g_getCategoryId || !g_getApps) {
        applyScope.fail();
        w11perf::Add("apply.incomplete", 1);
        Log(L"[apply] incomplete snapshot: required resolver missing");
        return;
    }
    void* allApps = ReadGlobalPtr(RVA_GLOBAL_ALLAPPS);
    if (!allApps) {
        applyScope.fail();
        w11perf::Add("apply.incomplete", 1);
        Log(L"[apply] incomplete snapshot: AllApps global pointer unavailable");
        return;
    }
    g_lastApplyMs.store(GetTickCount64());
    void* vecRaw = nullptr;
    if (g_getCatGroups(allApps, &vecRaw) != 0 || !vecRaw) {
        applyScope.fail();
        w11perf::Add("apply.incomplete", 1);
        Log(L"[apply] incomplete snapshot: CategorizedGroups read failed");
        return;
    }
    {
        static void* lastVec = nullptr;
        if (vecRaw != lastVec) { Log(L"[vec] CategorizedGroups %p -> %p", lastVec, vecRaw); lastVec = vecRaw; }
    }
    wf::IInspectable vecInsp{nullptr};
    winrt::attach_abi(vecInsp, vecRaw);
    auto vec = vecInsp.try_as<wfc::IVector<wf::IInspectable>>();
    if (!vec) {
        applyScope.fail();
        w11perf::Add("apply.incomplete", 1);
        Log(L"[apply] incomplete snapshot: CategorizedGroups is not IVector<IInspectable>");
        return;
    }

    struct NativeSnap {
        void* abi = nullptr;
        int catId = -1;
        std::wstring name;
        std::vector<std::wstring> appNames; // logging signature
        std::vector<size_t> obsIndices;     // indices into snapshot.apps / obsVms
        std::vector<AppId> appIds;          // converted after registry update
    };
    AppSnapshot snapshot;
    std::vector<wf::IInspectable> obsVms;
    std::map<void*, size_t> obsByAbi;
    std::vector<NativeSnap> snaps;
    bool complete = true;
    std::wstring incompleteReason;

    {
    w11perf::Scope enumScope("apply.enum");
    try {
        // ---- 1. Native categories and their tiles ----
        uint32_t n = vec.Size();
        for (uint32_t i = 0; i < n && complete; i++) {
            wf::IInspectable el = vec.GetAt(i);
            if (!el) { complete = false; incompleteReason = L"null group element"; break; }
            void* abi = winrt::get_abi(el);
            if (!abi) { complete = false; incompleteReason = L"null group ABI"; break; }
            if (g_customPtrToKey.count(abi)) continue; // our own custom group, not native
            int32_t cat = -1;
            if (g_getCategoryId(abi, &cat) != 0 || cat < 0) {
                complete = false;
                incompleteReason = L"get_CategoryId failed for group abi";
                break;
            }
            NativeSnap s;
            s.abi = abi;
            s.catId = cat;
            s.name = GetGroupNativeName(abi);
            void* appsRaw = nullptr;
            if (g_getApps(abi, &appsRaw) != 0 || !appsRaw) {
                complete = false;
                incompleteReason = L"get_Apps failed for native category " + std::to_wstring(cat);
                break;
            }
            wf::IInspectable appsInsp{nullptr};
            winrt::attach_abi(appsInsp, appsRaw);
            auto appsVec = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
            if (!appsVec) {
                complete = false;
                incompleteReason = L"Apps is not IVector<IInspectable> for native category " + std::to_wstring(cat);
                break;
            }
            uint32_t m = appsVec.Size();
            uint32_t nestedCount = 0;
            for (uint32_t j = 0; j < m; j++) {
                wf::IInspectable app = appsVec.GetAt(j);
                if (!app) {
                    complete = false;
                    incompleteReason = L"null app element in native category " + std::to_wstring(cat);
                    break;
                }
                std::wstring cls = ClassOfObj(app);
                if (!IsTileClass(cls)) { nestedCount++; w11perf::Add("apply.nested_items", 1); continue; }
                void* vmAbi = winrt::get_abi(app);
                if (!vmAbi) {
                    complete = false;
                    incompleteReason = L"tile VM ABI missing in native category " + std::to_wstring(cat);
                    break;
                }
                std::wstring an = GetAppNameByClass(vmAbi, cls);
                if (an.empty()) {
                    complete = false;
                    incompleteReason = L"tile display name unreadable in native category " + std::to_wstring(cat) + L" class=" + cls;
                    break;
                }
                if (obsByAbi.count(vmAbi)) continue; // same VM already observed
                size_t idx = snapshot.apps.size();
                snapshot.apps.push_back(AppObservation{an, cat, (uintptr_t)vmAbi});
                obsVms.push_back(app);
                obsByAbi[vmAbi] = idx;
                s.appNames.push_back(an);
                s.obsIndices.push_back(idx);
            }
            if (!complete) break;
            {
                std::wstring sig = std::to_wstring(m) + L"/" + std::to_wstring(s.appNames.size()) + L"/" + std::to_wstring(nestedCount);
                static std::map<int, std::wstring> lastNativeCounts;
                if (lastNativeCounts[cat] != sig) {
                    lastNativeCounts[cat] = sig;
                    Log(L"[apply] native cat=%d '%ls' items=%u apps=%u nested=%u", cat, s.name.c_str(), m,
                        (unsigned)s.appNames.size(), nestedCount);
                }
            }
            snaps.push_back(std::move(s));
        }

        // ---- 2. Apps in our custom groups (moved out of native groups) ----
        // They are still live apps; observing their VMs keeps them present in the
        // registry and preserves their nativeCat fallback after several scans.
        for (auto const& kv : g_customGroups) {
            if (!complete) break;
            wf::IInspectable grp = kv.second;
            if (!grp) { complete = false; incompleteReason = L"custom group object missing"; break; }
            void* gAbi = winrt::get_abi(grp);
            void* appsRaw = nullptr;
            if (g_getApps(gAbi, &appsRaw) != 0 || !appsRaw) {
                complete = false;
                incompleteReason = L"get_Apps failed for custom group";
                break;
            }
            wf::IInspectable appsInsp{nullptr};
            winrt::attach_abi(appsInsp, appsRaw);
            auto appsVec = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
            if (!appsVec) {
                complete = false;
                incompleteReason = L"Apps is not IVector<IInspectable> for custom group";
                break;
            }
            uint32_t m = appsVec.Size();
            for (uint32_t j = 0; j < m; j++) {
                wf::IInspectable app = appsVec.GetAt(j);
                if (!app) { complete = false; incompleteReason = L"null app element in custom group"; break; }
                std::wstring cls = ClassOfObj(app);
                if (!IsTileClass(cls)) continue;
                void* vmAbi = winrt::get_abi(app);
                if (!vmAbi) { complete = false; incompleteReason = L"tile VM ABI missing in custom group"; break; }
                std::wstring an = GetAppNameByClass(vmAbi, cls);
                if (an.empty()) {
                    complete = false;
                    incompleteReason = L"tile display name unreadable in custom group class=" + cls;
                    break;
                }
                if (obsByAbi.count(vmAbi)) continue; // already observed in native category
                int preservedCat = PreserveNativeCatLocked((uintptr_t)vmAbi, an);
                snapshot.apps.push_back(AppObservation{an, preservedCat, (uintptr_t)vmAbi});
                obsVms.push_back(app);
                obsByAbi[vmAbi] = snapshot.apps.size() - 1;
            }
        }
    } catch (hresult_error const& e) {
        wchar_t buf[160];
        swprintf(buf, 160, L"hresult 0x%08X during app enumeration", (unsigned)e.code().value);
        complete = false;
        incompleteReason = buf;
    } catch (...) {
        complete = false;
        incompleteReason = L"unknown exception during app enumeration";
    }
    } // apply.enum

    if (!complete) {
        applyScope.fail();
        w11perf::Add("apply.incomplete", 1);
        Log(L"[apply] incomplete snapshot (%ls); registry/VM map unchanged, no absence counted", incompleteReason.c_str());
        return;
    }
    if (snaps.empty()) {
        applyScope.fail();
        w11perf::Add("apply.incomplete", 1);
        Log(L"[apply] incomplete snapshot: no confirmable native categories; registry/VM map unchanged");
        return;
    }
    if (snapshot.apps.empty()) {
        applyScope.fail();
        w11perf::Add("apply.incomplete", 1);
        Log(L"[apply] incomplete snapshot: zero observed apps in %d native categories; registry/VM map unchanged", (int)snaps.size());
        return;
    }

    // ---- 3. Update a trial registry copy; commit only after VM mapping validates ----
    // A rejected snapshot must not leave the registry updated without matching VMs,
    // because every category plan is derived from registry state.
    AppRegistry trial = g_appRegistry;
    std::set<AppId> knownBefore;
    size_t totalBefore = trial.All().size();
    for (auto const& kv : trial.All()) knownBefore.insert(kv.first);
    RegistryUpdate ru;
    {
        w11perf::Scope regScope("apply.registryUpdate");
        ru = trial.Update(snapshot);
    }
    if (ru.observationIds.size() != snapshot.apps.size() || ru.observationIds.size() != obsVms.size()) {
        applyScope.fail();
        w11perf::Add("apply.registryRejected", 1);
        Log(L"[apply] ERROR registry observationIds mismatch obs=%d apps=%d vms=%d; registry unchanged",
            (int)ru.observationIds.size(), (int)snapshot.apps.size(), (int)obsVms.size());
        return;
    }
    std::map<AppId, wf::IInspectable> newVms;
    bool mapOk = true;
    std::wstring mapErr;
    {
        w11perf::Scope mapScope("apply.mapValidate");
        for (size_t i = 0; i < ru.observationIds.size(); i++) {
            AppId id = ru.observationIds[i];
            if (id == 0) { mapOk = false; mapErr = L"observation AppId is 0"; break; }
            AppEntry const* te = trial.FindById(id);
            if (!te || !te->present) { mapOk = false; mapErr = L"observation AppId has no present entry"; break; }
            if (newVms.find(id) != newVms.end()) { mapOk = false; mapErr = L"duplicate AppId for two observations"; break; }
            if (!obsVms[i]) { mapOk = false; mapErr = L"observation VM is null"; break; }
            if ((uintptr_t)winrt::get_abi(obsVms[i]) != snapshot.apps[i].vmKey) {
                mapOk = false;
                mapErr = L"observation VM ABI does not match vmKey";
                break;
            }
            newVms.emplace(id, obsVms[i]);
        }
        if (!mapOk) mapScope.fail();
    }
    if (!mapOk) {
        applyScope.fail();
        w11perf::Add("apply.registryRejected", 1);
        Log(L"[apply] ERROR registry AppId->VM mapping invalid (%ls); registry/VM map unchanged", mapErr.c_str());
        return;
    }

    // Diagnostic events only: renames/prunes are logged, never applied to config.
    // Config migration/pruning is not part of the stage-3 production call chain.
    if (ru.anyChange) {
        size_t addedCount = 0;
        for (AppId id : ru.observationIds) if (!knownBefore.count(id)) addedCount++;
        Log(L"[registry] snapshot apps=%d live=%d added=%d pruned=%d renamed=%d totalBefore=%d totalNow=%d",
            (int)snapshot.apps.size(), (int)ru.liveOrder.size(), (int)addedCount, (int)ru.removedNames.size(),
            (int)ru.renamed.size(), (int)totalBefore, (int)trial.All().size());
        for (auto const& rn : ru.renamed) {
            Log(L"[registry] rename event (diagnostic only): '%ls' -> '%ls'", rn.first.c_str(), rn.second.c_str());
        }
        for (auto const& rm : ru.removedNames) {
            Log(L"[registry] pruned event (diagnostic only): '%ls'", rm.c_str());
        }
    }

    // Commit registry + VM map together; then convert observation indices to AppIds.
    g_appRegistry = trial;
    g_appVms.swap(newVms);
    for (auto& s : snaps) {
        s.appIds.clear();
        for (size_t idx : s.obsIndices) s.appIds.push_back(ru.observationIds[idx]);
    }
    for (auto const& s : snaps) if (!s.name.empty()) g_nativeNames[s.catId] = s.name;

    {
        static std::wstring lastSig;
        std::wstring sig;
        for (auto& s : snaps) {
            sig += L" |" + std::to_wstring(s.catId) + L":" + s.name + L"=";
            for (size_t k = 0; k < s.appNames.size() && k < 6; k++) sig += s.appNames[k] + L",";
            sig += L"(n=" + std::to_wstring(s.appNames.size()) + L")";
        }
        if (sig != lastSig) {
            lastSig = sig;
            Log(L"[scan]%ls", sig.c_str());
        }
    }

    // ---- 4. CategoryModel: single pure desired-state computation ----
    std::vector<NativeGroupSnapshot> nativeSnaps;
    nativeSnaps.reserve(snaps.size());
    for (auto const& s : snaps) nativeSnaps.push_back(NativeGroupSnapshot{s.catId, s.name, s.appIds});
    DesiredState desiredState;
    {
        w11perf::Scope desiredScope("desired.apply");
        w11perf::Add("desired.build.calls", 1);
        desiredState = BuildDesiredState(g_cfg, g_appRegistry, nativeSnaps);
    }
    {
        static std::wstring lastPlanSig;
        std::wstring psig = L"n=" + std::to_wstring(desiredState.nativeGroups.size()) + L" c=" +
                            std::to_wstring(desiredState.customGroups.size()) + L" dirty=" +
                            std::to_wstring(desiredState.dirtyKeys.size()) + L" nativeChanges=" +
                            (desiredState.nativeChanges ? L"1" : L"0");
        if (psig != lastPlanSig) { lastPlanSig = psig; Log(L"[plan] %ls", psig.c_str()); }
    }
    // Groups whose card ItemsSource must be owned by this DLL.
    // Nested (hidden) custom groups have no card, so they need no card sync work.
    g_dirtyKeys = desiredState.dirtyKeys;
    for (auto itd = g_dirtyKeys.begin(); itd != g_dirtyKeys.end();) {
        if (IsCustomKey(*itd)) {
            auto const* c = FindCustomByKey(*itd);
            if (c && !IsRootParent(c->parent)) itd = g_dirtyKeys.erase(itd);
            else ++itd;
        } else {
            ++itd;
        }
    }

    // 1) Fix native group app lists (plan order parallels nativeSnaps order).
    {
        w11perf::Scope nativeScope("apply.syncNative");
        for (size_t si = 0; si < snaps.size(); si++) {
            auto& s = snaps[si];
            GroupPlan const* plan = nullptr;
            std::wstring wantKey = KeyForCat(s.catId);
            for (auto const& g : desiredState.nativeGroups) { if (g.key == wantKey) { plan = &g; break; } }
            if (!plan) { Log(L"[apply] plan missing for native cat=%d; group left untouched", s.catId); continue; }
            if (!AppListsEqual(s.appIds, plan->appIds)) {
                w11perf::Add("native.changed", 1);
                Log(L"[apply] native cat=%d '%ls' apps %d -> %d", s.catId, s.name.c_str(), (int)s.appIds.size(), (int)plan->appIds.size());
                SetGroupApps(s.abi, plan->appIds, true);
            } else {
                w11perf::Add("native.unchanged", 1);
            }
            // [E3P] 原生组的子分类 Suite 重放（幂等差量；原生项不动）
            if (g_e3p.nativeMode) E3pSyncNativeGroup(s.abi, wantKey);
        }
    }

    // 2) Remove deleted custom groups.
    for (auto it = g_customGroups.begin(); it != g_customGroups.end();) {
        if (!FindCustomByKey(it->first)) {
            void* abi = winrt::get_abi(it->second);
            RemoveFromVector(vec, abi);
            g_customPtrToKey.erase(abi);
            Fix3cForgetCustomGroup(abi);
            E3pDropKey(it->first);   // [E3P] 同步清理 Suite 注册与身份映射
            w11ui::ForgetCardSyncKey(it->first);
            w11perf::Add("custom.deleted", 1);
            Log(L"[apply] removed custom group %ls", it->first.c_str());
            it = g_customGroups.erase(it);
        } else {
            ++it;
        }
    }

    // 3) Ensure custom groups exist and match the plan (one plan per cfg.customs, same order).
    {
    w11perf::Scope customScope("apply.syncCustom");
    for (size_t ci = 0; ci < g_cfg.customs.size(); ci++) {
        std::wstring key = CustomKey(g_cfg.customs[ci].id);
        GroupPlan const* plan = nullptr;
        if (ci < desiredState.customGroups.size() && desiredState.customGroups[ci].key == key) plan = &desiredState.customGroups[ci];
        else { for (auto const& g : desiredState.customGroups) { if (g.key == key) { plan = &g; break; } } }
        if (!plan) { Log(L"[apply] plan missing for custom '%ls'; group left untouched", key.c_str()); continue; }
        std::wstring const& groupName = plan->name;
        std::vector<AppId> const& desired = plan->appIds;
        // 只有根级（parent == ""）自定义分类出现在开始菜单根卡片网格；
        // 嵌套分类保留原生组对象但不上根向量（隐藏组：维持应用 VM 观测，不在根网格露面）。
        bool isRootCat = IsRootParent(g_cfg.customs[ci].parent);
        auto it = g_customGroups.find(key);
        if (it != g_customGroups.end()) {
            void* abi = winrt::get_abi(it->second);
            if (isRootCat && !VectorContainsAbi(vec, abi)) {
                // 原生在开始菜单关闭/重开后重建 CategorizedGroups（换入新的原生 VM）：
                // 优先把原有自定义组对象放回向量，保持 VM 身份稳定；否则卡片里的 impl/DataContext 会指向
                // 被丢弃的旧 VM，重开后右键「打开分类」就会消失。
                bool readded = false;
                try { vec.Append(it->second); readded = VectorContainsAbi(vec, abi); } catch (...) { LogUnknownException(__LINE__); }
                if (readded) {
                    w11perf::Add("custom.readded", 1);
                    Log(L"[apply] root custom group '%ls' re-appended with stable VM abi=%p", groupName.c_str(), abi);
                } else {
                    g_customPtrToKey.erase(abi);
                    Fix3cForgetCustomGroup(abi);
                    g_customGroups.erase(it);
                    it = g_customGroups.end();
                    Log(L"[apply] root custom group '%ls' vanished from vector, recreating", groupName.c_str());
                }
            }
        }
        if (it == g_customGroups.end()) {
            wf::IInspectable grp = g_e3p.nativeMode ? CreateGroup(groupName, std::vector<AppId>{}) : CreateGroup(groupName, desired);
            if (!grp) { customScope.fail(); continue; }
            void* abi = winrt::get_abi(grp);
            if (isRootCat) vec.Append(grp);
            g_customGroups[key] = grp;
            g_customPtrToKey[abi] = key;
            Fix3cRegisterCustomGroup(key, abi);
            g_customAbiHistory[abi] = key;
            if (g_customAbiHistory.size() > 256) g_customAbiHistory.erase(g_customAbiHistory.begin());
            if (g_e3p.nativeMode && isRootCat) E3pSyncCustomGroup(abi, key);   // [E3P] 统一成员模型填充（Suite + 原生磁贴）
            w11perf::Add("custom.created", 1);
            Log(L"[apply] created %ls custom group '%ls' key=%ls apps=%d abi=%p",
                isRootCat ? L"visible" : L"hidden", groupName.c_str(), key.c_str(), (int)desired.size(), abi);
        } else {
            void* abi = winrt::get_abi(it->second);
            if (isRootCat && !VectorContainsAbi(vec, abi)) {
                vec.Append(it->second);
                Log(L"[apply] custom group '%ls' promoted to visible", groupName.c_str());
            } else if (!isRootCat && VectorContainsAbi(vec, abi)) {
                RemoveFromVector(vec, abi);
                w11ui::ForgetCardSyncKey(key);
                Log(L"[apply] custom group '%ls' demoted to hidden", groupName.c_str());
            }
            if (g_e3p.nativeMode && isRootCat) {
                // [E3P] 统一成员模型差量同步（幂等；Suite/磁贴身份稳定时 ops=0）
                w11perf::Add("custom.e3sync", 1);
                E3pSyncCustomGroup(abi, key);
            } else if (g_e3p.nativeMode) {
                w11perf::Add("custom.e3hidden", 1);   // 隐藏嵌套组不参与根网格展示，Apps 保持 v3 应用视图
            } else {
            std::vector<std::pair<AppId, void*>> cur;
            ReadGroupApps(abi, cur);
            bool same = cur.size() == desired.size();
            if (same) {
                for (size_t k = 0; k < cur.size(); k++) {
                    if (cur[k].first != desired[k]) { same = false; break; }
                    void* want = VmAbiForAppIdLocked(desired[k]);
                    if (cur[k].second != want) { same = false; break; }
                }
            }
            if (!same) {
                w11perf::Add("custom.updated", 1);
                Log(L"[apply] refresh custom group '%ls' -> %d apps", groupName.c_str(), (int)desired.size());
                SetGroupApps(abi, desired, false);
            } else {
                w11perf::Add("custom.unchanged", 1);
            }
            }
        }
    }
    } // apply.syncCustom
    w11perf::Gauge("registry.present", (double)g_appRegistry.PresentCount());
    w11perf::Gauge("registry.total", (double)g_appRegistry.All().size());
    w11perf::Gauge("appVms.size", (double)g_appVms.size());
    w11perf::Gauge("groups.custom", (double)g_customGroups.size());
    w11perf::Gauge("dirty.keys", (double)g_dirtyKeys.size());
    w11perf::Gauge("apply.last.categories", (double)snaps.size());
    w11perf::Gauge("apply.last.apps", (double)snapshot.apps.size());
    w11perf::Gauge("apply.last.desiredGroups", (double)(desiredState.nativeGroups.size() + desiredState.customGroups.size()));
}

// ============================================================ 视觉层（卡片标签 / 自定义图标徽标）
static std::wstring CurrentDisplayNameFor(std::wstring const& key) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    std::wstring fallback = key;
    int cat = CatIdFromKey(key);
    auto itn = g_nativeNames.find(cat);
    if (itn != g_nativeNames.end()) fallback = itn->second;
    return DisplayNameForGroup(g_cfg, key, fallback);
}
static bool UpdateBadge(wux::FrameworkElement badge, std::wstring const& iconPath, std::wstring const& iconGlyph) {
    std::wstring sig;
    if (!iconPath.empty()) sig = L"p|" + iconPath + L"|" + ImageFileSignature(iconPath);
    else if (!iconGlyph.empty()) sig = L"g|" + iconGlyph;
    std::wstring cur;
    try {
        auto t = badge.Tag();
        if (t) { cur = winrt::unbox_value<hstring>(t).c_str(); }
    } catch (...) { LogUnknownException(__LINE__); }
    if (cur == sig) return badge.Visibility() == wux::Visibility::Visible;
    wux::UIElement child{nullptr};
    if (!iconPath.empty()) {
        auto src = GetImageSource(iconPath);
        if (src) {
            wuxc::Image img;
            img.Source(src);
            img.Width(16);
            img.Height(16);
            img.Stretch(wuxm::Stretch::Uniform);
            img.HorizontalAlignment(wux::HorizontalAlignment::Center);
            img.VerticalAlignment(wux::VerticalAlignment::Center);
            child = img;
        }
    }
    if (!child && !iconGlyph.empty()) {
        wuxc::FontIcon fi;
        fi.FontFamily(wuxm::FontFamily(L"Segoe Fluent Icons"));
        fi.Glyph(iconGlyph);
        fi.FontSize(12);
        fi.Foreground(wuxm::SolidColorBrush(wui::ColorHelper::FromArgb(255, 255, 255, 255)));
        fi.HorizontalAlignment(wux::HorizontalAlignment::Center);
        fi.VerticalAlignment(wux::VerticalAlignment::Center);
        child = fi;
    }
    if (auto border = badge.try_as<wuxc::Border>()) {
        try { border.Child(child); } catch (...) { LogUnknownException(__LINE__); }
    }
    try { badge.Tag(box_value(hstring(sig))); } catch (...) { LogUnknownException(__LINE__); }
    return child != nullptr;
}

// 卡片 ItemsSource 是 StartMenu 自己算出来的「预览槽位」：
//   最多 4 个槽位；应用多于槽位时，末位是一个嵌套的 IObservableVector<IAllAppsItemViewModel>，
//   原生模板把它渲染成「多余应用堆叠」小方块；带套件（文件夹）的分类还会混入 SuiteTile。
// 旧实现无条件重建为「前 4 个磁贴」，把堆叠与套件一起抹掉；而原生约 90s 会就地重建分组，
// 重建瞬间会露出原生内容 → 磁贴闪动。
// 现在的策略：
//   1) 配置没有改动该分组的归属时，完全不碰 ItemsSource，原生视觉原样保留；
//   2) 改动过的分组才逐个补齐槽位，并且始终复用原生「堆叠」集合对象（自建集合模板不认）；
//   3) Hook 原生 UpdateCategoryGroupsAsync 的协程 Resume，在重建返回后的同一 UI 工作项里
//      立刻补回改动，渲染前已恢复，因此不再出现可见闪动。
static std::vector<AppId> DesiredAppIdsFor(std::wstring const& key) {
    return DesiredAppIdsForLocked(key);
}

// Collects the card-sync data snapshot under g_cfgMu; layout/WinRT work is done by
// ui/category_card_sync.cpp.
static w11ui::CardSyncSnapshot CollectCardSyncSnapshot(std::wstring const& key) {
    w11ui::CardSyncSnapshot snap;
    w11perf::Scope snapScope("card.snapshot");
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    if (g_dirtyKeys.count(key) == 0) {
        w11perf::Add("card.snapshot.notDirty", 1);
        return snap;
    }
    snap.dirty = true;
    w11perf::Add("card.snapshot.dirty", 1);
    std::vector<AppId> wantIds = DesiredAppIdsFor(key);
    w11perf::Add("card.snapshot.desiredItems", wantIds.size());
    for (AppId id : wantIds) {
        wf::IInspectable vm = VmForAppIdLocked(id);
        if (vm) {
            snap.desiredVms[id] = vm;
            snap.desiredIds.push_back(id);
        }
    }
    w11perf::Add("card.snapshot.appVms", g_appVms.size());
    for (auto const& kv : g_appVms) {
        if (kv.second) snap.abiToId[winrt::get_abi(kv.second)] = kv.first;
    }
    return snap;
}

// Weak reference used by the card tree cache. Never keeps XAML elements alive;
// if an element is gone (or does not support IWeakReferenceSource) the cache
// is treated as a miss and the regular visual-tree lookup runs.
struct WeakUiRef {
    winrt::com_ptr<winrt::impl::IWeakReference> ref;
    bool Set(wf::IInspectable const& obj) {
        ref = nullptr;
        if (!obj) return false;
        try {
            winrt::com_ptr<winrt::impl::IWeakReferenceSource> src;
            if (FAILED(winrt::get_unknown(obj)->QueryInterface(
                    winrt::guid_of<winrt::impl::IWeakReferenceSource>(), src.put_void()))) {
                return false;
            }
            return SUCCEEDED(src->GetWeakReference(ref.put()));
        } catch (...) {
            ref = nullptr;
            return false;
        }
    }
    template <typename T>
    T Get() const {
        if (!ref) return nullptr;
        void* p = nullptr;
        if (FAILED(ref->Resolve(winrt::guid_of<T>(), &p)) || !p) return nullptr;
        T out{nullptr};
        winrt::attach_abi(out, p);
        return out;
    }
};

struct CardTreeCacheEntry {
    WeakUiRef card;
    WeakUiRef label;
    WeakUiRef badge;
    WeakUiRef rootGrid;
};

// UI-thread cache of card label/badge/root-grid elements, keyed by category key.
// Entries hold only weak references; validity is checked every tick against the
// current CategoryControl identity, element attachment and text/visibility.
static std::map<std::wstring, CardTreeCacheEntry> g_cardTreeCache;

static bool IsAttachedTo(wux::DependencyObject node, wux::DependencyObject ancestor) {
    if (!node || !ancestor) return false;
    void* target = winrt::get_abi(ancestor);
    wux::DependencyObject cur = node;
    for (int d = 0; d < 32 && cur; d++) {
        if (winrt::get_abi(cur) == target) return true;
        try { cur = wuxm::VisualTreeHelper::GetParent(cur); } catch (...) { return false; }
    }
    return false;
}

static void UpdateCard(wux::DependencyObject cardDo) {
    w11perf::Scope cardScope("updateCard");
    auto fe = cardDo.try_as<wux::FrameworkElement>();
    if (!fe) { w11perf::Add("updateCard.skip.noFe", 1); return; }
    auto dc = fe.DataContext();
    if (!dc || ClassOfObj(dc) != L"StartMenu.AllAppsGroupViewModel") { w11perf::Add("updateCard.skip.nonGroup", 1); return; }
    void* abi = winrt::get_abi(dc);
    std::wstring key;
    bool isCustom = false;
    std::wstring wantName;
    std::wstring iconPath, iconGlyph;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        auto it = g_customPtrToKey.find(abi);
        if (it != g_customPtrToKey.end()) {
            key = it->second;
            isCustom = true;
        } else {
            int32_t cat = -1;
            if (!g_getCategoryId || g_getCategoryId(abi, &cat) != 0 || cat < 0) { w11perf::Add("updateCard.skip.noCategory", 1); return; }
            key = KeyForCat(cat);
        }
        if (isCustom) {
            if (!FindCustomByKey(key)) { w11perf::Add("updateCard.skip.missingCustom", 1); return; }
            wantName = DisplayNameForGroup(g_cfg, key, L"");
        } else {
            std::wstring fallback;
            int cat = CatIdFromKey(key);
            auto itn = g_nativeNames.find(cat);
            if (itn != g_nativeNames.end()) fallback = itn->second;
            else fallback = GetGroupNativeName(abi);
            wantName = DisplayNameForGroup(g_cfg, key, fallback);
        }
        auto iti = g_cfg.icons.find(key);
        if (iti != g_cfg.icons.end()) { iconPath = iti->second.first; iconGlyph = iti->second.second; }
    }
    if (auto ic = cardDo.try_as<wuxc::ItemsControl>()) {
        try { w11ui::SyncCardItems(ic, key, CollectCardSyncSnapshot); } catch (hresult_error const& e) { Log(L"[card] sync tiles failed 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
    }
    bool wantBadge = !iconPath.empty() || !iconGlyph.empty();
    wuxc::TextBlock label{nullptr};
    wux::FrameworkElement badge{nullptr};
    wuxc::Grid rootGrid{nullptr};
    bool treeResolved = false;
    auto cacheIt = g_cardTreeCache.find(key);
    if (cacheIt != g_cardTreeCache.end()) {
        auto cachedCard = cacheIt->second.card.Get<wux::DependencyObject>();
        if (cachedCard && winrt::get_abi(cachedCard) == winrt::get_abi(cardDo)) {
            auto cachedLabel = cacheIt->second.label.Get<wuxc::TextBlock>();
            auto cachedRoot = cacheIt->second.rootGrid.Get<wuxc::Grid>();
            auto cachedBadge = cacheIt->second.badge.Get<wux::FrameworkElement>();
            bool labelOk = cachedLabel && IsAttachedTo(cachedLabel, cardDo);
            bool rootOk = cachedRoot && IsAttachedTo(cachedRoot, cardDo);
            bool badgeOk = cachedBadge && IsAttachedTo(cachedBadge, cardDo);
            if (labelOk && rootOk) {
                label = cachedLabel;
                rootGrid = cachedRoot;
                if (badgeOk) badge = cachedBadge;
                else cacheIt->second.badge.ref = nullptr;
                treeResolved = true;
                w11perf::Add("updateCard.treeCacheHit", 1);
            } else {
                w11perf::Add("updateCard.treeCacheInvalid", 1);
                g_cardTreeCache.erase(cacheIt);
            }
        } else {
            w11perf::Add("updateCard.treeCacheInvalid", 1);
            g_cardTreeCache.erase(cacheIt);
        }
    }
    if (!treeResolved) {
        // 直接子节点 RootGrid
        int n = 0;
        try { n = wuxm::VisualTreeHelper::GetChildrenCount(cardDo); } catch (...) { LogUnknownException(__LINE__); }
        for (int i = 0; i < n; i++) {
            wux::DependencyObject ch{nullptr};
            try { ch = wuxm::VisualTreeHelper::GetChild(cardDo, i); } catch (...) { LogUnknownException(__LINE__); }
            if (!ch) continue;
            auto g = ch.try_as<wuxc::Grid>();
            if (!g) continue;
            auto gfe = ch.try_as<wux::FrameworkElement>();
            if (gfe && gfe.Name() == L"RootGrid") { rootGrid = g; break; }
        }
        if (!rootGrid) { w11perf::Add("updateCard.skip.noRootGrid", 1); Log(L"[card] key=%ls rootGrid missing", key.c_str()); return; }
        // 查找标签 TextBlock 与已有徽标
        {
            w11perf::Scope treeScope("updateCard.tree");
            w11perf::Add("updateCard.treeCacheMiss", 1);
            std::vector<wux::DependencyObject> stack;
            int rc = 0;
            try { rc = wuxm::VisualTreeHelper::GetChildrenCount(rootGrid); } catch (...) { LogUnknownException(__LINE__); }
            for (int i = 0; i < rc; i++) {
                try { auto ch = wuxm::VisualTreeHelper::GetChild(rootGrid, i); if (ch) stack.push_back(ch); } catch (...) { LogUnknownException(__LINE__); }
            }
            int visited = 0;
            while (!stack.empty() && visited < 300) {
                auto node = stack.back();
                stack.pop_back();
                visited++;
                if (auto tb = node.try_as<wuxc::TextBlock>()) {
                    auto tbfe = node.try_as<wux::FrameworkElement>();
                    if (tbfe && tbfe.Name() == L"SeeAllButtonLabelTextblock") label = tb;
                } else if (auto nodeFe = node.try_as<wux::FrameworkElement>()) {
                    if (nodeFe.Name() == L"W11CatIconBadge") badge = nodeFe;
                }
                int cn = 0;
                try { cn = wuxm::VisualTreeHelper::GetChildrenCount(node); } catch (...) { LogUnknownException(__LINE__); }
                for (int i = cn - 1; i >= 0; i--) {
                    try { auto ch = wuxm::VisualTreeHelper::GetChild(node, i); if (ch) stack.push_back(ch); } catch (...) { LogUnknownException(__LINE__); }
                }
            }
            w11perf::Add("updateCard.treeVisited", visited);
        }
        if (label) {
            CardTreeCacheEntry entry;
            bool ok = entry.card.Set(cardDo) && entry.rootGrid.Set(rootGrid) && entry.label.Set(label);
            if (ok) {
                if (badge) entry.badge.Set(badge);
                g_cardTreeCache[key] = std::move(entry);
            } else {
                w11perf::Add("updateCard.treeCacheUnsupported", 1);
                g_cardTreeCache.erase(key);
            }
        } else {
            g_cardTreeCache.erase(key);
        }
    }
    if (label && !wantName.empty()) {
        try { if (label.Text() != wantName) label.Text(wantName); } catch (...) { LogUnknownException(__LINE__); }
    }
    if (!wantBadge) {
        if (badge) {
            try { if (badge.Visibility() != wux::Visibility::Collapsed) badge.Visibility(wux::Visibility::Collapsed); } catch (...) { LogUnknownException(__LINE__); }
        }
        return;
    }
    if (!badge) {
        wuxc::Border b;
        b.Name(L"W11CatIconBadge");
        b.Width(22);
        b.Height(22);
        b.CornerRadius(wux::CornerRadius{11, 11, 11, 11});
        b.HorizontalAlignment(wux::HorizontalAlignment::Right);
        b.VerticalAlignment(wux::VerticalAlignment::Bottom);
        b.Margin(wux::Thickness{0, 0, 8, 5});
        b.IsHitTestVisible(false);
        b.Background(wuxm::SolidColorBrush(wui::ColorHelper::FromArgb(0xCC, 0x33, 0x33, 0x33)));
        try { wuxc::Grid::SetRow(b, 0); wuxc::Grid::SetRowSpan(b, 1); } catch (...) { LogUnknownException(__LINE__); }
        try { wuxc::Canvas::SetZIndex(b, 100); } catch (...) { LogUnknownException(__LINE__); }
        try { rootGrid.Children().Append(b); Log(L"[card] badge appended key=%ls", key.c_str()); } catch (hresult_error const& e) { Log(L"[card] badge append failed 0x%08X", (unsigned)e.code().value); } catch (...) { Log(L"[card] badge append failed (unknown)"); }
        badge = b;
        auto itC = g_cardTreeCache.find(key);
        if (itC != g_cardTreeCache.end()) {
            auto cachedCard = itC->second.card.Get<wux::DependencyObject>();
            if (cachedCard && winrt::get_abi(cachedCard) == winrt::get_abi(cardDo)) itC->second.badge.Set(b);
        }
    }
    bool ok = UpdateBadge(badge, iconPath, iconGlyph);
    wux::Visibility wantVis = ok ? wux::Visibility::Visible : wux::Visibility::Collapsed;
    try { if (badge.Visibility() != wantVis) badge.Visibility(wantVis); } catch (...) { LogUnknownException(__LINE__); }
}

static void VisualPass() {
    auto w = wux::Window::Current();
    if (!w) return;
    auto content = w.Content();
    if (!content) return;
    w11perf::Scope visualScope("visual.total");
    std::vector<wux::DependencyObject> stack;
    stack.push_back(content);
    int visited = 0;
    while (!stack.empty() && visited < 3000) {
        auto node = stack.back();
        stack.pop_back();
        visited++;
        std::wstring cls = ClassOfObj(node);
        if (cls == L"StartMenu.CategoryControl") {
            w11perf::Add("visual.cards", 1);
            try { UpdateCard(node); } catch (hresult_error const& e) { Log(L"[vis] UpdateCard hresult 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
            continue; // 不深入卡片内部
        }
        int n = 0;
        try { n = wuxm::VisualTreeHelper::GetChildrenCount(node); } catch (...) { LogUnknownException(__LINE__); }
        for (int i = n - 1; i >= 0; i--) {
            try { auto ch = wuxm::VisualTreeHelper::GetChild(node, i); if (ch) stack.push_back(ch); } catch (...) { LogUnknownException(__LINE__); }
        }
    }
    w11perf::Add("visual.visited", visited);
}

// ============================================================ 配置变更操作（UI 线程）
static std::wstring NewCustomId() {
    static int counter = 0;
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t buf[64];
    swprintf(buf, 64, L"c%04d%02d%02d%02d%02d%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, counter++);
    return buf;
}
static void PanelLayerMarkDirty();
static void CommitChange() {
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        SaveConfigLocked();
        // 删除/移动/重命名后按真实 parent 链重建导航（view 状态始终跟随 category_tree）
        PanelNavReconcile(g_nav, g_cfg);
    }
    ApplyPass();
    VisualPass();
    PanelLayerMarkDirty();
}
static void AddAppToCategory(std::wstring const& app, std::wstring const& targetKey) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    ConfigAddAppToCategory(g_cfg, g_appRegistry, app, targetKey);
    Log(L"[cfg] AddApp '%ls' -> %ls", app.c_str(), targetKey.c_str());
    SaveConfigLocked();
}
static void RemoveAppFromCategory(std::wstring const& app, std::wstring const& key) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    ConfigRemoveAppFromCategory(g_cfg, app, key);
    Log(L"[cfg] RemoveApp '%ls' from %ls", app.c_str(), key.c_str());
    SaveConfigLocked();
}
static void ApplyRename(std::wstring const& key, std::wstring const& newName) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    if (auto* c = FindCustomByKey(key)) c->name = newName;
    else g_cfg.renames[key] = newName;
    Log(L"[cfg] Rename %ls -> '%ls'", key.c_str(), newName.c_str());
    SaveConfigLocked();
}
static void ApplyIcon(std::wstring const& key, std::wstring const& path, std::wstring const& glyph) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    std::wstring safePath;
    if (!path.empty()) {
        safePath = SafeLocalPath(path, 1024);
        if (safePath.empty()) Log(L"[cfg] rejected unsafe icon path for key=%ls", key.c_str());
    }
    std::wstring g = glyph.size() <= 16 ? glyph : std::wstring();
    if (safePath.empty() && g.empty()) g_cfg.icons.erase(key);
    else g_cfg.icons[key] = {safePath, g};
    Log(L"[cfg] Icon %ls hasPath=%d hasGlyph=%d", key.c_str(), safePath.empty() ? 0 : 1, g.empty() ? 0 : 1);
    SaveConfigLocked();
}
static void CreateCustomCategory(std::wstring const& name, std::wstring const& parentKey) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    std::wstring id = NewCustomId();
    TreeResult r = CreateCustomUnder(g_cfg, id, name, parentKey);
    if (!r.ok) {
        Log(L"[cfg] CreateCustom failed name='%ls' parent=%ls reason=%ls", name.c_str(), parentKey.c_str(), r.error.c_str());
        return;
    }
    Log(L"[cfg] CreateCustom '%ls' id=%ls parent=%ls", name.c_str(), id.c_str(), parentKey.c_str());
    SaveConfigLocked();
}
static void DeleteCustomCategory(std::wstring const& key) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    TreeResult r = DeleteCustom(g_cfg, key, false);
    if (!r.ok) {
        Log(L"[cfg] DeleteCustom %ls failed: %ls", key.c_str(), r.error.c_str());
        return;
    }
    Log(L"[cfg] DeleteCustom %ls (children promoted, apps moved to parent)", key.c_str());
    SaveConfigLocked();
}
static void MoveCustomCategory(std::wstring const& key, std::wstring const& newParent) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    TreeResult r = MoveCustom(g_cfg, key, newParent);
    if (!r.ok) {
        Log(L"[cfg] MoveCustom %ls -> '%ls' failed: %ls", key.c_str(), newParent.c_str(), r.error.c_str());
        return;
    }
    Log(L"[cfg] MoveCustom %ls -> '%ls'", key.c_str(), newParent.c_str());
    SaveConfigLocked();
}
static std::vector<std::pair<std::wstring, std::wstring>> ListCategories() {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    std::vector<std::pair<std::wstring, std::wstring>> natives;
    for (auto const& kv : g_nativeNames) natives.emplace_back(KeyForCat(kv.first), kv.second);
    std::vector<std::pair<std::wstring, std::wstring>> out;
    for (auto const& t : ListCategoryTargets(g_cfg, natives, L"")) out.emplace_back(t.key, t.label);
    return out;
}

// ============================================================ 对话框（原生 ContentDialog）
static bool ConstrainSmokeLayer();
static bool g_smokeApplied = false;
static void PostUi(std::function<void()> fn);
static void HideCurrentDialog(const wchar_t* why);
// 当前前台窗口是否仍属于开始菜单（本进程，或 Win 键打开时接管前台的搜索宿主 SearchHost.exe）
static bool IsStartMenuForeground() {
    HWND fg = GetForegroundWindow();
    if (!fg) return true; // 过渡瞬间取不到前台：先不误判
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) return true;
    bool isSearch = false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) {
        wchar_t buf[MAX_PATH]{};
        DWORD sz = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, buf, &sz)) {
            std::wstring p = buf;
            size_t pos = p.find_last_of(L"\\/");
            if (pos != std::wstring::npos) p = p.substr(pos + 1);
            if (_wcsicmp(p.c_str(), L"SearchHost.exe") == 0) isSearch = true;
        }
        CloseHandle(h);
    }
    return isSearch;
}
// 对话框打开期间每 30ms 在 UI 线程上检查一次前台窗口（DispatcherTimer，避免跨线程调用 WinRT）。
// 用户点桌面/别的窗口 → 前台立刻不再是开始菜单（比开始菜单隐藏事件早 ~140ms）→ 立即 Hide 对话框，
// 这样对话框的关闭淡出与开始菜单的下沉动画并行，不再"等菜单消失完才消失"。
static wux::DispatcherTimer g_dlgFgTimer{nullptr};
static void EnsureDialogFgTimer() {
    if (g_dlgFgTimer) return;
    auto timer = wux::DispatcherTimer();
    timer.Interval(std::chrono::milliseconds(30));
    timer.Tick([](wf::IInspectable const&, wf::IInspectable const&) {
        if (g_state.load(std::memory_order_acquire) != (int)DllState::Running) {
            try { if (g_dlgFgTimer) g_dlgFgTimer.Stop(); } catch (hresult_error const& e) { Log(L"[dlg] timer stop hresult 0x%08X", (unsigned)e.code().value); } catch (...) { Log(L"[dlg] timer stop failed (unknown exception)"); }
            g_dlgFgTimer = nullptr;
            return;
        }
        if (!g_pendingDialogOp || !g_currentDialog || g_dialogHiding) return;
        if (g_pickerBusy.load()) return;
        if (!IsStartMenuForeground()) HideCurrentDialog(L"foreground left start menu");
    });
    g_dlgFgTimer = timer;
}
static void HideCurrentDialog(const wchar_t* why) {
    if (!g_pendingDialogOp || !g_currentDialog) {
        Log(L"[dlg] hide skipped (%ls) pending=%d dialog=%d", why, g_pendingDialogOp ? 1 : 0, g_currentDialog ? 1 : 0);
        return;
    }
    if (g_dialogHiding) return; // 已在隐藏中（多个事件会先后到达）
    g_dialogHiding = true;
    Log(L"[dlg] hiding dialog (%ls)", why);
    try { g_currentDialog.Hide(); } catch (hresult_error const& e) { Log(L"[dlg] Hide failed 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
}
static void ShowDialog(wuxc::ContentDialog dlg, std::function<void(wuxc::ContentDialogResult)> onDone) {
    if (g_pendingDialogOp) { Log(L"[dlg] another dialog is open, skip"); return; }
    try {
        auto op = dlg.ShowAsync();
        g_pendingDialogOp = op;
        g_currentDialog = dlg;
        g_dialogHiding = false;
        g_smokeApplied = false;
        try { EnsureDialogFgTimer(); if (g_dlgFgTimer) g_dlgFgTimer.Start(); } catch (...) { LogUnknownException(__LINE__); }
        // 灰罩弹层若已随 ShowAsync 创建，立刻收缩到开始菜单面板（避免露一下整窗方形的灰罩）；
        // 若还没创建，由 Loaded 回调和 Tick 里继续重试。
        try { if (ConstrainSmokeLayer()) g_smokeApplied = true; } catch (...) { LogUnknownException(__LINE__); }
        try {
            dlg.Loaded([](wf::IInspectable const&, wux::RoutedEventArgs const&) {
                try { if (!g_smokeApplied && ConstrainSmokeLayer()) g_smokeApplied = true; } catch (...) { LogUnknownException(__LINE__); }
            });
        } catch (...) { LogUnknownException(__LINE__); }
        op.Completed([dlg, onDone](wf::IAsyncOperation<wuxc::ContentDialogResult> const& o, wf::AsyncStatus const&) {
            wuxc::ContentDialogResult r = wuxc::ContentDialogResult::None;
            try { r = o.GetResults(); } catch (...) { LogUnknownException(__LINE__); }
            g_pendingDialogOp = nullptr;
            if (g_currentDialog == dlg) g_currentDialog = nullptr;
            g_dialogHiding = false;
            g_smokeApplied = false;
            try { if (g_dlgFgTimer) g_dlgFgTimer.Stop(); } catch (...) { LogUnknownException(__LINE__); }
            Log(L"[dlg] closed result=%d", (int)r);
            try { onDone(r); } catch (hresult_error const& e) { Log(L"[dlg] onDone hresult 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
        });
    } catch (hresult_error const& e) {
        Log(L"[dlg] ShowAsync failed 0x%08X %ls", (unsigned)e.code().value, e.message().c_str());
    }
}
// 窗口级事件（只装一次）：观察 XAML 窗口激活 / CoreWindow 可见性变化，
// 用于在开始菜单收起（下沉动画）时把原生 ContentDialog 一起 Hide 掉
static void InstallWindowEventsOnce() {
    if (g_windowEventsInstalled) return;
    if (g_state.load(std::memory_order_acquire) != (int)DllState::Running) return;
    try {
        auto w = wux::Window::Current();
        if (!w) return;
        try {
            auto tok = w.Activated([](wf::IInspectable const&, wuc::WindowActivatedEventArgs const& a) {
                Log(L"[win] XamlWindow.Activated state=%d", (int)a.WindowActivationState());
                // 窗口失活：如果前台已经不是开始菜单（点了桌面/其它窗口）→ 立刻 Hide 对话框。
                // 若是切到 SearchHost（开始菜单仍开着）不算收起，不能误关。
                if (a.WindowActivationState() == wuc::CoreWindowActivationState::Deactivated && !g_pickerBusy.load() && !IsStartMenuForeground()) {
                    HideCurrentDialog(L"window deactivated");
                }
            });
            g_evWindow = w;
            g_evWinActivated = tok;
            g_evHasWinActivated = true;
        } catch (...) { LogUnknownException(__LINE__); }
        try {
            auto cw = w.CoreWindow();
            if (cw) {
                auto vtok = cw.VisibilityChanged([](wuc::CoreWindow const&, wuc::VisibilityChangedEventArgs const& a) {
                    g_menuVisible = a.Visible();
                    Log(L"[win] CoreWindow.VisibilityChanged visible=%d", a.Visible() ? 1 : 0);
                    if (!a.Visible()) HideCurrentDialog(L"corewindow hidden");
                });
                g_evCoreWindow = cw;
                g_evCoreVisibility = vtok;
                g_evHasCoreVisibility = true;
                auto atok = cw.Activated([](wuc::CoreWindow const&, wuc::WindowActivatedEventArgs const& a) {
                    Log(L"[win] CoreWindow.Activated state=%d", (int)a.WindowActivationState());
                    if (a.WindowActivationState() == wuc::CoreWindowActivationState::Deactivated && !g_pickerBusy.load() && !IsStartMenuForeground()) {
                        HideCurrentDialog(L"corewindow deactivated");
                    }
                });
                g_evCoreActivated = atok;
                g_evHasCoreActivated = true;
            }
        } catch (...) { LogUnknownException(__LINE__); }
        {
            HWND fg0 = GetForegroundWindow();
            DWORD p0 = 0;
            if (fg0) GetWindowThreadProcessId(fg0, &p0);
            g_menuVisible = (p0 == GetCurrentProcessId());
        }
        g_windowEventsInstalled = true;
        Log(L"[win] window events installed");
    } catch (hresult_error const& e) {
        Log(L"[win] install events hresult 0x%08X", (unsigned)e.code().value);
    } catch (...) { LogUnknownException(__LINE__); }
}

static void RevokeWindowEventsOnThread() {
    if (!g_windowEventsInstalled && !g_evWindow && !g_evCoreWindow) return;
    if (g_evWindow && g_evHasWinActivated) {
        try { g_evWindow.Activated(g_evWinActivated); } catch (hresult_error const& e) { Log(L"[win] revoke XamlWindow.Activated hresult 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
    }
    if (g_evCoreWindow) {
        if (g_evHasCoreVisibility) {
            try { g_evCoreWindow.VisibilityChanged(g_evCoreVisibility); } catch (hresult_error const& e) { Log(L"[win] revoke CoreWindow.VisibilityChanged hresult 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
        }
        if (g_evHasCoreActivated) {
            try { g_evCoreWindow.Activated(g_evCoreActivated); } catch (hresult_error const& e) { Log(L"[win] revoke CoreWindow.Activated hresult 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
        }
    }
    g_evWindow = nullptr;
    g_evCoreWindow = nullptr;
    g_evWinActivated = {};
    g_evCoreVisibility = {};
    g_evCoreActivated = {};
    g_evHasWinActivated = false;
    g_evHasCoreVisibility = false;
    g_evHasCoreActivated = false;
    g_windowEventsInstalled = false;
    Log(L"[win] window events revoked");
}
static wuxc::StackPanel MakePanel() {
    wuxc::StackPanel p;
    p.Spacing(8);
    return p;
}
static wuxc::TextBlock MakeHint(std::wstring const& text) {
    wuxc::TextBlock tb;
    tb.Text(text);
    tb.TextWrapping(wux::TextWrapping::Wrap);
    tb.Opacity(0.8);
    return tb;
}
static void PickImageFile(std::function<void(std::wstring const&)> onPicked) {
    try {
        wsp::FileOpenPicker picker;
        picker.SuggestedStartLocation(wsp::PickerLocationId::PicturesLibrary);
        picker.FileTypeFilter().Append(L".png");
        picker.FileTypeFilter().Append(L".jpg");
        picker.FileTypeFilter().Append(L".jpeg");
        picker.FileTypeFilter().Append(L".ico");
        picker.FileTypeFilter().Append(L".bmp");
        HWND hwnd = g_coreHwnd.load();
        if (hwnd) {
            auto init = picker.as<IInitializeWithWindow>();
            init->Initialize(hwnd);
        }
        auto op = picker.PickSingleFileAsync();
        if (!op) return;
        g_pendingPickOp = op;
        g_pickerBusy = true;
        op.Completed([onPicked](wf::IAsyncOperation<wst::StorageFile> const& o, wf::AsyncStatus const&) {
            std::wstring path;
            try { auto f = o.GetResults(); if (f) path = f.Path().c_str(); } catch (...) { LogUnknownException(__LINE__); }
            g_pendingPickOp = nullptr;
            g_pickerBusy = false;
            if (!path.empty()) { try { onPicked(path); } catch (...) { LogUnknownException(__LINE__); } }
        });
    } catch (hresult_error const& e) {
        Log(L"[picker] failed 0x%08X %ls", (unsigned)e.code().value, e.message().c_str());
    }
}

static void ShowRenameDialog(std::wstring key) {
    std::wstring cur = CurrentDisplayNameFor(key);
    wuxc::TextBox tb;
    tb.Text(cur);
    auto panel = MakePanel();
    panel.Children().Append(MakeHint(L"输入新的分类名称："));
    panel.Children().Append(tb);
    wuxc::ContentDialog dlg;
    dlg.Title(box_value(hstring(L"重命名分类")));
    dlg.Content(panel);
    dlg.PrimaryButtonText(L"保存");
    dlg.CloseButtonText(L"取消");
    dlg.DefaultButton(wuxc::ContentDialogButton::Primary);
    ShowDialog(dlg, [tb, key](wuxc::ContentDialogResult r) {
        if (r != wuxc::ContentDialogResult::Primary) return;
        std::wstring nn = tb.Text().c_str();
        TrimW(nn);
        if (nn.empty()) return;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            ApplyRename(key, nn);
        }
        CommitChange();
    });
}

static void ShowIconDialog(std::wstring key) {
    std::wstring curPath, curGlyph;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        auto it = g_cfg.icons.find(key);
        if (it != g_cfg.icons.end()) { curPath = it->second.first; curGlyph = it->second.second; }
    }
    static wchar_t const* kGlyphLabels[] = {L"无", L"★ 星标", L"⚑ 旗标", L"♥ 收藏", L"⚙ 齿轮", L"☰ 列表", L"⚡ 闪电"};
    static wchar_t const* kGlyphCodes[] = {L"", L"\uE734", L"\uE7C1", L"\uEB51", L"\uE713", L"\uE8FD", L"\uE945"};
    constexpr int kGlyphCount = 7;

    auto panel = MakePanel();
    panel.Children().Append(MakeHint(L"图标图片路径（PNG / JPG / ICO / BMP），留空表示不使用图片："));
    wuxc::TextBox tbPath;
    tbPath.Text(curPath);
    panel.Children().Append(tbPath);
    wuxc::Button btnBrowse;
    btnBrowse.Content(box_value(hstring(L"浏览选择图片…")));
    panel.Children().Append(btnBrowse);
    panel.Children().Append(MakeHint(L"或选择内置符号："));
    wuxc::ComboBox cb;
    int sel = 0;
    for (int i = 0; i < kGlyphCount; i++) {
        cb.Items().Append(box_value(hstring(kGlyphLabels[i])));
        if (!curGlyph.empty() && curGlyph == kGlyphCodes[i]) sel = i;
    }
    cb.SelectedIndex(sel);
    panel.Children().Append(cb);
    wuxc::ContentDialog dlg;
    dlg.Title(box_value(hstring(L"自定义分类图标")));
    dlg.Content(panel);
    dlg.PrimaryButtonText(L"保存");
    dlg.CloseButtonText(L"取消");
    dlg.DefaultButton(wuxc::ContentDialogButton::Primary);

    // 浏览按钮：选择文件后更新 tbPath（共享同一 TextBox 对象）
    btnBrowse.Click([tbPath](wf::IInspectable const&, wux::RoutedEventArgs const&) {
        PickImageFile([tbPath](std::wstring const& path) {
            try { tbPath.Text(path); } catch (...) { LogUnknownException(__LINE__); }
        });
    });

    ShowDialog(dlg, [tbPath, cb, key](wuxc::ContentDialogResult r) {
        if (r != wuxc::ContentDialogResult::Primary) return;
        std::wstring path = tbPath.Text().c_str();
        TrimW(path);
        int idx = cb.SelectedIndex();
        std::wstring glyph;
        if (idx >= 0 && idx < kGlyphCount) glyph = kGlyphCodes[idx];
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            ApplyIcon(key, path, glyph);
        }
        CommitChange();
    });
}

static void ShowAddAppsDialog(std::wstring key) {
    std::vector<std::wstring> candidates;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        for (auto const& n : PresentUniqueNamesLocked()) {
            if (EffectiveDestByName(g_cfg, g_appRegistry, n) != key) candidates.push_back(n);
        }
    }
    std::sort(candidates.begin(), candidates.end());
    if (candidates.empty()) {
        wuxc::ContentDialog info;
        info.Title(box_value(hstring(L"添加应用")));
        info.Content(MakeHint(L"没有可添加的应用（所有应用都已在此分类中）。"));
        info.CloseButtonText(L"关闭");
        ShowDialog(info, [](wuxc::ContentDialogResult) {});
        return;
    }
    auto panel = MakePanel();
    panel.Children().Append(MakeHint(L"勾选要添加到该分类的应用："));
    std::vector<std::pair<std::wstring, wuxc::CheckBox>> items;
    auto sp = MakePanel();
    sp.Spacing(2);
    for (auto const& n : candidates) {
        wuxc::CheckBox cb;
        cb.Content(box_value(hstring(n)));
        cb.IsChecked(false);
        sp.Children().Append(cb);
        items.emplace_back(n, cb);
    }
    wuxc::ScrollViewer sv;
    sv.MaxHeight(340);
    sv.VerticalScrollBarVisibility(wuxc::ScrollBarVisibility::Auto);
    sv.Content(sp);
    panel.Children().Append(sv);
    wuxc::ContentDialog dlg;
    dlg.Title(box_value(hstring(L"添加应用")));
    dlg.Content(panel);
    dlg.PrimaryButtonText(L"添加");
    dlg.CloseButtonText(L"取消");
    dlg.DefaultButton(wuxc::ContentDialogButton::Primary);
    ShowDialog(dlg, [items, key](wuxc::ContentDialogResult r) {
        if (r != wuxc::ContentDialogResult::Primary) return;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            for (auto const& it : items) {
                bool checked = false;
                try { auto v = it.second.IsChecked(); checked = v && v.Value(); } catch (...) { LogUnknownException(__LINE__); }
                if (checked) AddAppToCategory(it.first, key);
            }
        }
        CommitChange();
    });
}

static void ShowRemoveAppsDialog(std::wstring key) {
    std::vector<std::wstring> members;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        for (auto const& n : PresentUniqueNamesLocked()) if (EffectiveDestByName(g_cfg, g_appRegistry, n) == key) members.push_back(n);
    }
    std::sort(members.begin(), members.end());
    if (members.empty()) {
        wuxc::ContentDialog info;
        info.Title(box_value(hstring(L"移除应用")));
        info.Content(MakeHint(L"该分类中当前没有应用。"));
        info.CloseButtonText(L"关闭");
        ShowDialog(info, [](wuxc::ContentDialogResult) {});
        return;
    }
    auto panel = MakePanel();
    panel.Children().Append(MakeHint(L"勾选要从该分类移除的应用："));
    std::vector<std::pair<std::wstring, wuxc::CheckBox>> items;
    auto sp = MakePanel();
    sp.Spacing(2);
    for (auto const& n : members) {
        wuxc::CheckBox cb;
        cb.Content(box_value(hstring(n)));
        cb.IsChecked(false);
        sp.Children().Append(cb);
        items.emplace_back(n, cb);
    }
    wuxc::ScrollViewer sv;
    sv.MaxHeight(340);
    sv.VerticalScrollBarVisibility(wuxc::ScrollBarVisibility::Auto);
    sv.Content(sp);
    panel.Children().Append(sv);
    wuxc::ContentDialog dlg;
    dlg.Title(box_value(hstring(L"移除应用")));
    dlg.Content(panel);
    dlg.PrimaryButtonText(L"移除");
    dlg.CloseButtonText(L"取消");
    dlg.DefaultButton(wuxc::ContentDialogButton::Primary);
    ShowDialog(dlg, [items, key](wuxc::ContentDialogResult r) {
        if (r != wuxc::ContentDialogResult::Primary) return;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            for (auto const& it : items) {
                bool checked = false;
                try { auto v = it.second.IsChecked(); checked = v && v.Value(); } catch (...) { LogUnknownException(__LINE__); }
                if (checked) RemoveAppFromCategory(it.first, key);
            }
        }
        CommitChange();
    });
}

static void ShowNewCategoryDialog(std::wstring const& parentKey) {
    std::wstring parentName;
    if (!parentKey.empty()) parentName = CurrentDisplayNameFor(parentKey);
    auto panel = MakePanel();
    if (parentKey.empty()) {
        panel.Children().Append(MakeHint(L"输入新分类的名称（创建后可在卡片右键菜单中添加应用、设置图标）："));
    } else {
        panel.Children().Append(MakeHint(L"在「" + parentName + L"」内新建子分类，输入子分类的名称："));
    }
    wuxc::TextBox tb;
    // 灰色占位文字：不真正预填文字，用户直接输入即可覆盖；不输入直接点「创建」则沿用该名字
    tb.PlaceholderText(L"我的分类");
    panel.Children().Append(tb);
    wuxc::ContentDialog dlg;
    dlg.Title(box_value(hstring(parentKey.empty() ? L"新建自定义分类" : L"新建子分类")));
    dlg.Content(panel);
    dlg.PrimaryButtonText(L"创建");
    dlg.CloseButtonText(L"取消");
    dlg.DefaultButton(wuxc::ContentDialogButton::Primary);
    ShowDialog(dlg, [tb, parentKey](wuxc::ContentDialogResult r) {
        if (r != wuxc::ContentDialogResult::Primary) return;
        std::wstring nn = tb.Text().c_str();
        TrimW(nn);
        if (nn.empty()) nn = L"我的分类";
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            // 同一父级下同名时自动加序号，避免出现两个同名兄弟分类
            nn = UniqueSiblingName(g_cfg, parentKey, nn);
            CreateCustomCategory(nn, parentKey);
        }
        CommitChange();
    });
}

static void ShowDeleteDialog(std::wstring key) {
    std::wstring name = CurrentDisplayNameFor(key);
    size_t childCount = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        childCount = ChildKeysOf(g_cfg, key).size();
    }
    auto panel = MakePanel();
    if (childCount > 0) {
        panel.Children().Append(MakeHint(L"确定要删除自定义分类「" + name + L"」吗？\n它的 " + std::to_wstring(childCount) +
                                          L" 个子分类会提升到上一级，其中的应用归属保持不变。"));
    } else {
        panel.Children().Append(MakeHint(L"确定要删除自定义分类「" + name + L"」吗？\n其中的应用将恢复到系统原有分类中。"));
    }
    wuxc::ContentDialog dlg;
    dlg.Title(box_value(hstring(L"删除分类")));
    dlg.Content(panel);
    dlg.PrimaryButtonText(L"删除");
    dlg.CloseButtonText(L"取消");
    dlg.DefaultButton(wuxc::ContentDialogButton::Close);
    ShowDialog(dlg, [key](wuxc::ContentDialogResult r) {
        if (r != wuxc::ContentDialogResult::Primary) return;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            DeleteCustomCategory(key);
        }
        CommitChange();
    });
}

// ============================================================ 右键菜单
static wuxc::MenuFlyoutItem MakeMenuItem(std::wstring const& text, std::wstring const& glyph, std::function<void()> fn, bool enabled = true) {
    wuxc::MenuFlyoutItem item;
    item.Text(text);
    item.IsEnabled(enabled);
    if (!glyph.empty()) {
        wuxc::FontIcon fi;
        fi.FontFamily(wuxm::FontFamily(L"Segoe Fluent Icons"));
        fi.Glyph(glyph);
        item.Icon(fi);
    }
    if (fn) {
        auto fnCopy = std::make_shared<std::function<void()>>(std::move(fn));
        item.Click([fnCopy, text](wf::IInspectable const&, wux::RoutedEventArgs const&) {
            Log(L"[menu] item clicked: %ls", text.c_str());
            try { (*fnCopy)(); } catch (hresult_error const& e) { Log(L"[menu] click hresult 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
        });
    }
    return item;
}
// 追加「将 app 移动到其它分类」的扁平菜单项（系统 XAML 的 MenuFlyout 不支持二级菜单再嵌套二级菜单，故平铺）
static void AppendMoveTargetItems(wfc::IVector<wuxc::MenuFlyoutItemBase> const& items, std::wstring const& key, std::wstring const& appName) {
    {
        auto appCopy = appName;
        items.Append(MakeMenuItem(L"恢复到系统原分类（根）", L"", [appCopy]() {
            {
                std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                RestoreAppToNative(g_cfg, appCopy);
                Log(L"[cfg] RestoreApp '%ls' -> native", appCopy.c_str());
                SaveConfigLocked();
            }
            CommitChange();
        }));
        items.Append(wuxc::MenuFlyoutSeparator());
    }
    for (auto const& t : ListCategories()) {
        if (t.first == key) continue;
        auto appCopy = appName;
        auto targetKey = t.first;
        items.Append(MakeMenuItem(t.second, L"", [appCopy, targetKey]() {
            {
                std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                AddAppToCategory(appCopy, targetKey);
            }
            CommitChange();
        }));
    }
}

// 分类卡片底部标签（SeeAllButton）的点击已被改为「重命名分类」，这里提供替代的展开入口：
// 直接调用原生 CategoryControl::OnCategoryOpened(impl)，与原生 Tapped/Click 处理器做的事完全一致。
// 注意：必须传 CategoryControl 的 C++ 实现对象指针（impl），不能传 XAML 接口指针（会崩溃）；
// impl 由 OnApplyTemplate 钩子记录（key -> impl）。
// ================= [FIX3C] 前向声明（实现见文件后部隔离块） =================
static bool Spike3cArmed();
static std::wstring Fix3cKeyByUnkStr(void* unk);
static void Fix3cOpenRoot(std::wstring const& key, wchar_t const* src);
static void Fix3cEnterChild(std::wstring const& key, wchar_t const* src);
static void Fix3cBack();
static void Fix3cApplyView();
static bool Fix3cPanelAlive();
static void Fix3cResetUi();
static void Fix3cClearAll();
static void Fix3cTickPendingRelease();
static void PanelLayerDetachUi();
static void PanelLayerMarkDirty();
static void Fix3cDiagState();
static void Fix3cTreeDump();
static bool Fix3cSubtreeHasPreviewLocked(std::wstring const& key, int depth);
static void Fix3cOpenFromMenu(std::wstring const& key);
// [E1] 阶段 7.2-E 实验：真实父分类 Apps 接纳 Suite（仅隔离构建副本）
static bool E1Mode();
static void E1CmdMode(bool on);
static void E1CmdProbe();
static void E1CmdGroups();
static void E1CmdMix(std::wstring const& variant);
static void E1CmdDump(std::wstring const& tag);
static void E1CmdClear();
// [E2] 五层递归原生嵌套实验（仅隔离构建副本）
static void E2CmdBuild(std::wstring const& tag, std::wstring const& display, std::wstring const& sort, std::wstring const& innerTag, int wrapN);
static void E2CmdInject(std::wstring const& tag);
static void E2CmdModal();
// [E2-R3] 五层递归链路专用命令（仅隔离构建副本）
static void E3CmdWrapApps(std::wstring const& tag, std::wstring const& namesCsv);
static void E3CmdSuiteAppend(std::wstring const& parentTag, std::wstring const& childTag);
static void E3CmdSuiteDump(std::wstring const& tag);
// [E3P] 正式整合层（统一成员模型驱动的原生 Suite 构造/注入/重放/返回）
static bool E3pNativeMode();
static void E3pTickRelease();
static void E3pModalTick();
static void E3pSyncCustomGroup(void* groupAbi, std::wstring const& key);
static void E3pSyncNativeGroup(void* groupAbi, std::wstring const& key);
static void E3pDropKey(std::wstring const& key);
static void E3pDiag();
static void E3pGoUp();
static void E3pResetDrill();

static std::wstring KeyFromGroupVmAbi(void* gabi) {
    if (!gabi) return L"";
    // [FIX3C P0-1] 先按 canonical IUnknown 查当前存活的 custom 组（删除即擦除，不受地址复用影响）
    {
        void* unk = Fix3cCanonicalUnk(gabi);
        if (unk) {
            std::wstring k;
            bool found = false;
            {
                std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                auto it = g_customUnkToKey.find(unk);
                if (it != g_customUnkToKey.end()) { k = it->second; found = true; }
            }
            Fix3cRelAbi(unk);
            if (found) return k;
        }
    }
    // 原生分类组：直接读原生 get_CategoryId（不被历史指针映射劫持）
    {
        int32_t cat = -1;
        if (g_getCategoryId && g_getCategoryId(gabi, &cat) == 0 && cat >= 0) return KeyForCat(cat);
    }
    // 同接口指针的存活 custom 映射；历史映射仅作最后兜底
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        auto it = g_customPtrToKey.find(gabi);
        if (it != g_customPtrToKey.end()) return it->second;
        auto itH = g_customAbiHistory.find(gabi);
        if (itH != g_customAbiHistory.end()) return itH->second;
    }
    return L"";
}
// impl 映射可能在开始菜单重开（卡片重建）后过期：调用原生 OnCategoryOpened 前先校验。
// 先做内存可读 + [impl+8] 内部对象 vtable 属于已加载 XAML 模块 的粗校验，
// 避免对已释放对象做 QI/AddRef 崩掉宿主；再读 DataContext 确认仍是该分类。
static bool MemReadable(void const* p, size_t n) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(p, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    auto base = (const BYTE*)mbi.BaseAddress;
    return (const BYTE*)p + n <= base + mbi.RegionSize;
}
static std::wstring KeyFromCategoryImpl(void* impl) {
    if (!impl || !MemReadable((const BYTE*)impl + 8, sizeof(void*))) return L"";
    void* inner = *(void**)((const BYTE*)impl + 8);
    if (!inner || !MemReadable(inner, sizeof(void*))) return L"";
    void* vt = *(void**)inner;
    HMODULE mod = nullptr;
    if (!vt || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)vt, &mod) || !mod) return L"";
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(mod, path, MAX_PATH)) return L"";
    std::wstring modPath = path;
    if (modPath.find(L"Xaml") == std::wstring::npos && modPath.find(L"StartMenu") == std::wstring::npos) return L"";
    try {
        auto fe = Borrow<wux::FrameworkElement>(inner);
        if (!fe) return L"";
        auto dc = fe.DataContext();
        if (!dc || ClassOfObj(dc) != L"StartMenu.AllAppsGroupViewModel") return L"";
        return KeyFromGroupVmAbi(winrt::get_abi(dc));
    } catch (...) { return L""; }
}
// 记录 key -> CategoryControl 实现对象 this，同时登记 inner（[impl+8] 内部 XAML 对象）以便反查
static void RecordCcImpl(std::wstring const& key, void* self, void* cardFeAbi, wchar_t const* src) {
    if (!self) return;
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    auto it = g_ccImplByKey.find(key);
    bool isNew = (it == g_ccImplByKey.end() || it->second != self);
    if (isNew) g_ccImplByKey[key] = self;
    void* inner = MemReadable((const BYTE*)self + 8, sizeof(void*)) ? *(void**)((const BYTE*)self + 8) : nullptr;
    if (inner) {
        g_implByInner[inner] = self;
        try {   // 同时登记内部对象的 FrameworkElement 接口指针（视觉树里 get_abi(FrameworkElement) 就是它），供 Frame 路径反查
            auto fe = Borrow<wux::FrameworkElement>(inner);
            if (fe) {
                void* feAbi = winrt::get_abi(fe);
                if (feAbi) g_implByInner[feAbi] = self;
            }
        } catch (...) { LogUnknownException(__LINE__); }
    }
    if (isNew) Log(L"[card] impl recorded key=%ls impl=%p inner=%p cardFE=%p src=%ls", key.c_str(), self, inner, cardFeAbi, src);
}
// 记录一个 key 暂不可解析的 impl（OnApplyTemplate 触发时 DataContext 通常还没绑定）。
// 待后续 DataContext 就绪后由 TryResolvePendingImpls 解析成 key -> impl 映射。
static void RecordCcPending(void* self) {
    if (!self) return;
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    for (void* p : g_implPending) if (p == self) return;
    if (g_implPending.size() >= 128) g_implPending.erase(g_implPending.begin());
    g_implPending.push_back(self);
    Log(L"[card] impl pending impl=%p (key not ready at apply)", self);
}
// 尝试解析挂起的 impl：凡现在能读出 key 的，立即登记为正式映射并移出挂起列表。
static bool TryResolvePendingImpls() {
    std::vector<void*> list;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        if (g_implPending.empty()) return false;
        list.swap(g_implPending);
    }
    bool any = false;
    std::vector<void*> keep;
    for (void* p : list) {
        std::wstring k = KeyFromCategoryImpl(p);
        if (!k.empty()) {
            RecordCcImpl(k, p, nullptr, L"pending");
            Log(L"[card] impl resolved from pending key=%ls impl=%p", k.c_str(), p);
            any = true;
        } else {
            keep.push_back(p);
        }
    }
    if (!keep.empty()) {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        for (void* p : keep) {
            if (g_implPending.size() >= 128) g_implPending.erase(g_implPending.begin());
            g_implPending.push_back(p);
        }
    }
    return any;
}
// 根因修复（重开后「打开分类」丢失）：
// 开始菜单关闭/重开后原生会重建并重排分类卡片控件，旧 impl 地址会被复用/改绑到别的分组
// （诊断实测：原 custom:ta 的 impl 地址重开后 DataContext 变成了 cat:13）。
// 因此不能信任缓存的 key->impl；按每个已知 impl 当前真实的 DataContext 整体重建映射。
static bool RefreshCcImplMap() {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    std::map<std::wstring, void*> rebuilt;
    std::vector<void*> cands;
    for (auto const& kv : g_ccImplByKey) if (kv.second) cands.push_back(kv.second);
    for (auto const& kv : g_implByInner) if (kv.second) cands.push_back(kv.second);
    for (void* p : cands) {
        std::wstring k = KeyFromCategoryImpl(p);
        if (!k.empty()) rebuilt[k] = p;
    }
    bool changed = (rebuilt.size() != g_ccImplByKey.size());
    if (!changed) {
        for (auto const& kv : rebuilt) {
            auto it = g_ccImplByKey.find(kv.first);
            if (it == g_ccImplByKey.end() || it->second != kv.second) { changed = true; break; }
        }
    }
    if (changed) {
        g_ccImplByKey.swap(rebuilt);
        Log(L"[card] impl map rebuilt entries=%d", (int)g_ccImplByKey.size());
    }
    return changed;
}
// 失败诊断：描述 impl 当前指向的 inner / DataContext 状态（仅用于日志）
static std::wstring DescribeImpl(void* impl) {
    if (!impl) return L"impl=null";
    wchar_t buf[320] = {};
    if (!MemReadable((const BYTE*)impl + 8, sizeof(void*))) {
        swprintf(buf, 320, L"impl=%p unreadable", impl);
        return buf;
    }
    void* inner = *(void**)((const BYTE*)impl + 8);
    std::wstring mod = L"-", cls = L"-", mapkey = L"-";
    void* dcAbi = nullptr;
    if (inner && MemReadable(inner, sizeof(void*))) {
        void* vt = *(void**)inner;
        HMODULE m = nullptr;
        if (vt && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)vt, &m) && m) {
            wchar_t path[MAX_PATH] = {};
            if (GetModuleFileNameW(m, path, MAX_PATH)) { wchar_t* base = wcsrchr(path, L'\\'); mod = base ? base + 1 : path; }
        }
        try {
            auto fe = Borrow<wux::FrameworkElement>(inner);
            if (fe) {
                auto dc = fe.DataContext();
                if (dc) { dcAbi = winrt::get_abi(dc); cls = ClassOfObj(dc); mapkey = KeyFromGroupVmAbi(dcAbi); }
            }
        } catch (...) { cls = L"<throw>"; }
    }
    swprintf(buf, 320, L"impl=%p inner=%p mod=%ls dcClass=%ls dcAbi=%p mapKey=%ls", impl, inner, mod.c_str(), cls.c_str(), dcAbi, mapkey.c_str());
    return buf;
}
// 「打开分类」菜单项是否可用：已记录该分类卡片的 CategoryControl 实现对象且校验通过
static bool CanExpandCategory(std::wstring const& key) {
    if (Spike3cArmed()) {
        bool exists = false, isChild = false;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            exists = PanelCategoryExists(g_cfg, key);
            if (exists && g_nav.active && ParentKeyOf(g_cfg, key) == PanelNavCurrent(g_nav)) isChild = true;
        }
        if (!exists) return false;
        if (isChild) return true; // 当前面板内的子分类卡片：由本 DLL 接管，无需原生 CategoryControl impl
    }
    if (!g_onCategoryOpened) return false;
    void* impl = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        auto it = g_ccImplByKey.find(key);
        if (it != g_ccImplByKey.end()) impl = it->second;
    }
    if (!impl) {
        // 首次映射可能缺失（模板应用时 DataContext 未就绪，且旧 impl 失效）：先整体重建映射，再解析挂起 impl
        RefreshCcImplMap();
        TryResolvePendingImpls();
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            auto it = g_ccImplByKey.find(key);
            if (it != g_ccImplByKey.end()) impl = it->second;
        }
        if (!impl) {
            Log(L"[card] canExpand fail key=%ls reason=no-impl pending=%d", key.c_str(), (int)g_implPending.size());
            return false;
        }
    }
    if (KeyFromCategoryImpl(impl) == key) return true;
    // impl 可能已被原生改绑到别的分类（重开开始菜单后控件重排）：整体重建映射后再取一次
    if (RefreshCcImplMap()) {
        void* implR = nullptr;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            auto it = g_ccImplByKey.find(key);
            if (it != g_ccImplByKey.end()) implR = it->second;
        }
        if (implR && KeyFromCategoryImpl(implR) == key) return true;
        if (implR) impl = implR;
    }
    // 开始菜单重开（卡片/组对象重建）后，CategoryControl 的 inner 指针可能已换绑：
    // 先按当前 inner 刷新映射再校验一次，避免误丢弃仍然有效的 impl（否则「打开分类」会消失）。
    RecordCcImpl(key, impl, nullptr, L"refresh");
    if (KeyFromCategoryImpl(impl) == key) {
        Log(L"[card] impl refreshed key=%ls impl=%p", key.c_str(), impl);
        return true;
    }
    // 旧 impl 已彻底失效（对象被重建）：改用挂起列表里能解析出该 key 的新 impl
    if (TryResolvePendingImpls()) {
        void* impl2 = nullptr;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            auto it = g_ccImplByKey.find(key);
            if (it != g_ccImplByKey.end()) impl2 = it->second;
        }
        if (impl2 && impl2 != impl && KeyFromCategoryImpl(impl2) == key) return true;
    }
    Log(L"[card] canExpand fail key=%ls %ls", key.c_str(), DescribeImpl(impl).c_str());
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    auto it = g_ccImplByKey.find(key);
    if (it != g_ccImplByKey.end() && it->second == impl) g_ccImplByKey.erase(it);
    return false;
}
static void PanelLayerRequestRefresh();
// 统一的导航启动入口：菜单「打开分类」与所有原生展开入口（卡片「更多」FolderPlate、键盘 SeeAllButtonClicked 等）
// 最终都走这里，进入同一套 PanelNav 状态（不另建第二套导航状态）。
static void NavStartForOpen(std::wstring const& key, wchar_t const* src) {
    if (key.empty()) { Log(L"[nav] start skipped (%ls): empty key", src); return; }
    if (g_e3p.nativeMode) E3pResetDrill();   // [E3P] 新面板展开 => 弹层下钻栈归零
    if (Spike3cArmed()) { Fix3cOpenRoot(key, src); return; }
    bool ok = false, same = false;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        if (g_nav.active && g_nav.rootKey == key && g_nav.stack.size() == 1) same = true;
        else ok = PanelNavStart(g_nav, g_cfg, key);
    }
    if (ok) Log(L"[nav] start root=%ls depth=1 (%ls)", key.c_str(), src);
    else if (!same) Log(L"[nav] start rejected (%ls) key=%ls", src, key.c_str());
    PanelLayerRequestRefresh();
}
// CategoryControl::OnCategoryOpened（RVA 0x11DC6C）Hook：
// 原生展开分类的所有入口最终都调用它（菜单路径由 ExpandCategoryByKey 直接走 trampoline，不经过本 Hook，
// 由 NavStartForOpen(key, L"menu") 启动导航；其它原生入口经本 Hook 启动）。原函数先执行，行为不变。
static void __cdecl OnCategoryOpened_Hook(void* self) {
    HookCallScope scope;
    if (!scope.running || !g_onCategoryOpenedOrig) {
        if (g_onCategoryOpenedOrig) g_onCategoryOpenedOrig(self);
        return;
    }
    w11perf::Add("hook.onCategoryOpened.calls", 1);
    g_onCategoryOpenedOrig(self);
    std::wstring key = KeyFromCategoryImpl(self);
    if (!key.empty()) NavStartForOpen(key, L"native");
    else Log(L"[nav] native-open key unresolved impl=%p", self);
}
static void ExpandCategoryByKey(std::wstring const& key) {
    if (Spike3cArmed()) {
        bool isCur = false, isChild = false;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            if (g_nav.active) {
                std::wstring c = PanelNavCurrent(g_nav);
                isCur = (c == key);
                isChild = (ParentKeyOf(g_cfg, key) == c);
            }
        }
        if (isCur) { Fix3cOpenRoot(key, L"menu"); return; }
        if (isChild) { Fix3cEnterChild(key, L"menu"); return; }
        // 根级分类：用已记录的原生 CategoryControl impl 让原生面板展开，再由导航统一接管
        void* impl = nullptr;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            auto it = g_ccImplByKey.find(key);
            if (it != g_ccImplByKey.end()) impl = it->second;
        }
        if (!impl || KeyFromCategoryImpl(impl) != key) {
            // 开始菜单重开/Explorer 重启后卡片控件重建：先按当前 DataContext 重建映射，再解析挂起 impl
            RefreshCcImplMap();
            TryResolvePendingImpls();
            {
                std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                auto it = g_ccImplByKey.find(key);
                impl = (it != g_ccImplByKey.end()) ? it->second : nullptr;
            }
        }
        if (!impl || KeyFromCategoryImpl(impl) != key) { Log(L"[fix.navigate] menu open rejected: no valid native impl key=%ls", key.c_str()); return; }
        try { g_onCategoryOpened(impl); } catch (...) { LogUnknownException(__LINE__); return; }
        Fix3cOpenRoot(key, L"menu");
        return;
    }
    if (!g_onCategoryOpened) { Log(L"[expand] OnCategoryOpened unavailable, key=%ls", key.c_str()); return; }
    void* impl = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        auto it = g_ccImplByKey.find(key);
        if (it != g_ccImplByKey.end()) impl = it->second;
    }
    if (!impl) { Log(L"[expand] no CategoryControl impl for key=%ls", key.c_str()); return; }
    std::wstring check = KeyFromCategoryImpl(impl);
    if (check != key) {
        Log(L"[expand] impl stale (key=%ls, impl now='%ls'), dropped", key.c_str(), check.c_str());
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        auto it = g_ccImplByKey.find(key);
        if (it != g_ccImplByKey.end() && it->second == impl) g_ccImplByKey.erase(it);
        return;
    }
    Log(L"[expand] OnCategoryOpened key=%ls impl=%p", key.c_str(), impl);
    try { g_onCategoryOpened(impl); } catch (hresult_error const& e) { Log(L"[expand] hresult 0x%08X", (unsigned)e.code().value); return; } catch (...) { LogUnknownException(__LINE__); return; }
    NavStartForOpen(key, L"menu");
}

// 向菜单集合追加「分类管理」相关项（本 DLL 自己的菜单与原生菜单追加的二级菜单共用）
// includeMoveSub: 是否把「将「app」移动到 ▸」作为嵌套子菜单放在这里（我们的菜单用）；
// 原生菜单里该子菜单是顶层单独一项（平铺分类），这里传 false。
// 依据菜单打开时记录的上下文解析「新建子分类…」的父级：
//  navBound：目标就是当前面板显示的分类 → 校验导航未变化且仍为该分类，按导航当前节点创建；
//  否则：目标为菜单自身携带的明确分类 key（根卡片/嵌套卡片）→ 校验存在。
//  过期/无效一律拒绝（绝不静默回退根级）。
static bool ResolveCreateSubParent(std::wstring const& key, bool navBound, unsigned long long gen, std::wstring& outParent) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    if (navBound) {
        if (!g_nav.active || g_nav.gen != gen || PanelNavCurrent(g_nav) != key) return false;
        return PanelNavParentForCreate(g_nav, g_cfg, outParent);
    }
    return PanelNavParentForCard(g_cfg, key, outParent);
}

static void AppendCategoryActions(wfc::IVector<wuxc::MenuFlyoutItemBase> const& items, std::wstring const& key, std::wstring const& appName, bool withHeader, bool includeMoveSub) {
    std::wstring curName = CurrentDisplayNameFor(key);
    bool isCustom = IsCustomKey(key);
    // 菜单打开时绑定「当前面板导航上下文」；回调执行时校验（防延迟回调落到错误层级）。
    PanelMenuCtx mctx;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        mctx = PanelNavCaptureMenu(g_nav);
    }
    bool navBound = mctx.valid && mctx.key == key;
    unsigned long long navGen = mctx.gen;
    if (withHeader) {
        items.Append(MakeMenuItem(L"分类：" + curName, L"", nullptr, false));
        items.Append(wuxc::MenuFlyoutSeparator());
        if (CanExpandCategory(key)) {
            auto ek = key;
            items.Append(MakeMenuItem(L"打开分类", L"\uE8A7", [ek]() { ExpandCategoryByKey(ek); }));
        }
    }
    if (!appName.empty()) {
        if (includeMoveSub) {
            wuxc::MenuFlyoutSubItem sub;
            sub.Text(L"将「" + appName + L"」移动到");
            AppendMoveTargetItems(sub.Items(), key, appName);
            items.Append(sub);
        }
        {
            auto appCopy = appName;
            auto keyCopy = key;
            items.Append(MakeMenuItem(L"将「" + appName + L"」从此分类移除", L"\uE738", [appCopy, keyCopy]() {
                {
                    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                    RemoveAppFromCategory(appCopy, keyCopy);
                }
                CommitChange();
            }));
        }
        items.Append(wuxc::MenuFlyoutSeparator());
    }
    {
        auto k = key;
        items.Append(MakeMenuItem(L"重命名分类…", L"\uE8AC", [k]() { ShowRenameDialog(k); }));
    }
    {
        auto k = key;
        items.Append(MakeMenuItem(L"自定义图标…", L"\uE91B", [k]() { ShowIconDialog(k); }));
    }
    {
        auto k = key;
        items.Append(MakeMenuItem(L"添加应用…", L"\uE710", [k]() { ShowAddAppsDialog(k); }));
    }
    {
        auto k = key;
        items.Append(MakeMenuItem(L"移除应用…", L"\uE738", [k]() { ShowRemoveAppsDialog(k); }));
    }
    if (isCustom) {
        auto k = key;
        items.Append(MakeMenuItem(L"删除分类…", L"\uE74D", [k]() { ShowDeleteDialog(k); }));
        // 移动到：目标列表带完整路径（多层同名的分类不会混淆），不含自身及其子树
        std::vector<std::pair<std::wstring, std::wstring>> natives;
        for (auto const& kv : g_nativeNames) natives.emplace_back(KeyForCat(kv.first), kv.second);
        std::vector<CategoryTarget> targets;
        std::wstring curParent;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            targets = ListCategoryTargets(g_cfg, natives, key);
            curParent = ParentKeyOf(g_cfg, key);
        }
        wuxc::MenuFlyoutSubItem moveSub;
        moveSub.Text(L"移动到");
        if (!curParent.empty()) {
            auto k2 = key;
            moveSub.Items().Append(MakeMenuItem(L"根目录（顶级分类）", L"", [k2]() {
                MoveCustomCategory(k2, L"");
                CommitChange();
            }));
        }
        for (auto const& t : targets) {
            if (t.key == curParent) continue;
            auto k2 = key;
            auto tk = t.key;
            moveSub.Items().Append(MakeMenuItem(t.label, L"", [k2, tk]() {
                MoveCustomCategory(k2, tk);
                CommitChange();
            }));
        }
        if (moveSub.Items().Size() > 0) items.Append(moveSub);
    }
    items.Append(wuxc::MenuFlyoutSeparator());
    {
        auto k = key;
        items.Append(MakeMenuItem(L"新建子分类…", L"\uE710", [k, navBound, navGen]() {
            std::wstring parent;
            if (!ResolveCreateSubParent(k, navBound, navGen, parent)) {
                Log(L"[menu] create-subcategory rejected: stale/invalid context key=%ls navBound=%d", k.c_str(), navBound ? 1 : 0);
                return;
            }
            ShowNewCategoryDialog(parent);
        }));
    }
    items.Append(MakeMenuItem(L"新建分类…", L"\uE710", []() { ShowNewCategoryDialog(L""); }));
    // 空子树子分类（无任何可预览应用）无法用原生空 Suite 渲染为卡片（模板高度为 0），
    // 这里提供可发现/可进入的菜单入口，保证分类不因无预览图标而“找不到”。
    if (isCustom) {
        std::vector<std::pair<std::wstring, std::wstring>> emptyKids;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            for (auto const& ck : ChildKeysOf(g_cfg, key)) {
                if (!Fix3cSubtreeHasPreviewLocked(ck, 0)) emptyKids.emplace_back(ck, DisplayNameForGroup(g_cfg, ck, ck));
            }
        }
        if (!emptyKids.empty()) {
            wuxc::MenuFlyoutSubItem sub;
            sub.Text(L"子分类（无应用预览）");
            for (auto const& kv : emptyKids) {
                auto ek = kv.first;
                sub.Items().Append(MakeMenuItem(kv.second, L"", [ek]() {
                    if (Spike3cArmed()) Fix3cOpenFromMenu(ek);
                    else ExpandCategoryByKey(ek);
                }));
            }
            items.Append(sub);
        }
    }
}

// 用现代 ShowAt(target, FlyoutShowOptions) 弹出菜单（与原生 StartMenu 的调用方式一致）。
// 旧的 ShowAt(element, point) 在本宿主中存在兼容问题：菜单能显示但拿不到交互焦点，
// 菜单项点击无反应（实测 PointerEntered/PointerReleased 能收到、PointerPressed/Click 收不到）。
static void ShowMenuAt(wuxc::MenuFlyout const& menu, wux::FrameworkElement const& anchor, wf::Point const& pt) {
    try {
        wuxp::FlyoutShowOptions opts;
        try {
            auto ref = wf::PropertyValue::CreatePoint(pt).try_as<wf::IReference<wf::Point>>();
            if (ref) opts.Position(ref);
        } catch (...) { LogUnknownException(__LINE__); }
        opts.Placement(wuxp::FlyoutPlacementMode::BottomEdgeAlignedLeft);
        opts.ShowMode(wuxp::FlyoutShowMode::Standard);
        menu.ShowAt(anchor, opts);
        return;
    } catch (hresult_error const& e) {
        Log(L"[menu] ShowAt(options) failed 0x%08X %ls", (unsigned)e.code().value, e.message().c_str());
    } catch (...) { LogUnknownException(__LINE__); }
    try {
        menu.ShowAt(anchor, pt);
    } catch (hresult_error const& e) {
        Log(L"[menu] ShowAt(pt) failed 0x%08X %ls", (unsigned)e.code().value, e.message().c_str());
    }
}

static void ShowCardMenu(wux::FrameworkElement anchor, wf::Point const& pt, std::wstring const& key, std::wstring const& appName) {
    wuxc::MenuFlyout menu;
    try { AppendCategoryActions(menu.Items(), key, appName, true, true); } catch (hresult_error const& e) { Log(L"[menu] build failed 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
    g_activeMenu = menu;
    ShowMenuAt(menu, anchor, pt);
}

// 把 UI 操作推迟到当前输入事件处理结束之后执行。
// 原生菜单是异步构建后再 ShowAt；若在 ContextRequested 处理器里同步 ShowAt，
// 菜单弹出手感正常却拿不到交互焦点，因此统一走 Dispatcher 排队。
static void PostUi(std::function<void()> fn) {
    if ((DllState)g_state.load(std::memory_order_acquire) != DllState::Running) {
        Log(L"[post] DLL is not running; UI task rejected");
        return;
    }
    try {
        auto disp = wux::Window::Current().Dispatcher();
        if (disp) {
            disp.RunAsync(wuc::CoreDispatcherPriority::Normal, wuc::DispatchedHandler([fn]() {
                try { fn(); } catch (hresult_error const& e) { Log(L"[post] hresult 0x%08X", (unsigned)e.code().value); } catch (...) { Log(L"[post] task failed (unknown exception)"); }
            }));
            return;
        }
    } catch (hresult_error const& e) {
        Log(L"[post] dispatcher failed 0x%08X", (unsigned)e.code().value);
    } catch (...) {
        Log(L"[post] dispatcher failed (unknown exception)");
    }
    // Never execute UI work directly on an unknown thread (avoids cross-thread XAML crashes).
    Log(L"[post] UI dispatcher unavailable; task dropped");
}

// 「全部 / 类别」网格空白处（含卡片间隙与标题栏）右键：弹出「新建分类…」
static void ShowBlankAreaMenu(wux::FrameworkElement anchor, wf::Point const& pt) {
    wuxc::MenuFlyout menu;
    menu.Items().Append(MakeMenuItem(L"新建分类…", L"\uE710", []() { ShowNewCategoryDialog(L""); }));
    g_activeMenu = menu;
    ShowMenuAt(menu, anchor, pt);
}


// ============================================================ 面板内嵌套分类层（阶段 7.2-C3/C4）
// 稳定边界：不改 Hook/RVA/ABI；不把自定义组对象写入原生 Apps 集合（已验证失败）；
// 只做可逆的视觉层注入（子分类卡片行 + 返回按钮）与 ItemsSource 临时切换（root -> 子分类隐藏组 Apps）。
static const double kCardRowH = 152.0;
static void PanelLayerEnter(std::wstring const& childKey);
static void PanelLayerBack();
static void PanelLayerApply();

struct PanelLayerInfo {
    bool found = false;
    wuxc::GridView grid{nullptr};
    wux::FrameworkElement host{nullptr};
    wuxc::TextBlock title{nullptr};
};

struct PanelLayerState {
    bool attached = false;
    bool refreshPending = false;
    wuxc::GridView grid{nullptr};
    wux::FrameworkElement host{nullptr};
    wuxc::Grid hostGrid{nullptr};
    wuxc::TextBlock title{nullptr};
    bool titleSaved = false;
    std::wstring origTitle;
    wux::Thickness origMargin{0, 0, 0, 0};
    bool marginSaved = false;
    wuxc::StackPanel layer{nullptr};
    wuxc::Button backBtn{nullptr};
    wuxc::StackPanel cards{nullptr};
    wf::IInspectable savedSource{nullptr};
    bool swapped = false;
    std::wstring renderedKey;
};
static PanelLayerState g_pl;

struct PanelCardData {
    std::wstring key;
    std::wstring name;
    std::vector<std::wstring> glyphs;
};

static bool PanelDcMatchesKey(wux::DependencyObject const& node, std::wstring const& key) {
    try {
        auto fe = node.try_as<wux::FrameworkElement>();
        if (!fe) return false;
        auto dc = fe.DataContext();
        if (!dc) return false;
        if (ClassOfObj(dc) != L"StartMenu.AllAppsGroupViewModel") return false;
        return KeyFromGroupVmAbi(winrt::get_abi(dc)) == key;
    } catch (...) { return false; }
}

// 从开始菜单视觉树定位"展开面板"锚点：UniversalTileContainer 子树内、DataContext 匹配 key 的 GridView。
static PanelLayerInfo FindPanelLayerInfo(std::wstring const& key) {
    PanelLayerInfo out;
    if (key.empty()) return out;
    wux::DependencyObject root{nullptr};
    try {
        auto content = wux::Window::Current().Content();
        if (content) root = content.try_as<wux::DependencyObject>();
    } catch (...) { return out; }
    if (!root) return out;
    std::string wantTitle = W2U8(CurrentDisplayNameFor(key));
    struct F { wux::DependencyObject n; int d; };
    std::vector<F> st;
    st.push_back({root, 0});
    int visited = 0;
    while (!st.empty() && visited < 2600) {
        F f = st.back();
        st.pop_back();
        visited++;
        std::wstring cls = ClassOfObj(f.n);
        if (cls == L"StartMenu.UniversalTileContainer") {
            std::vector<std::pair<wux::DependencyObject, int>> q;
            q.push_back({f.n, 0});
            size_t qi = 0;
            int lim = 0;
            bool keyOk = false;
            wuxc::GridView gv{nullptr};
            wuxc::TextBlock tb{nullptr};
            while (qi < q.size() && lim < 420) {
                auto node = q[qi].first;
                int d = q[qi].second;
                qi++;
                lim++;
                if (!keyOk && PanelDcMatchesKey(node, key)) keyOk = true;
                if (!gv) {
                    try {
                        auto g = node.try_as<wuxc::GridView>();
                        if (g && g.ItemsSource()) gv = g;
                    } catch (...) {}
                }
                if (!tb) {
                    try {
                        auto t = node.try_as<wuxc::TextBlock>();
                        if (t && !wantTitle.empty() && W2U8(std::wstring(t.Text())) == wantTitle) tb = t;
                    } catch (...) {}
                }
                if (d < 12) {
                    int n = 0;
                    try { n = wuxm::VisualTreeHelper::GetChildrenCount(node); } catch (...) { n = 0; }
                    for (int i = 0; i < n; i++) {
                        try { auto ch = wuxm::VisualTreeHelper::GetChild(node, i); if (ch) q.push_back({ch, d + 1}); } catch (...) {}
                    }
                }
            }
            if (keyOk && gv) {
                wux::DependencyObject par{nullptr};
                try { par = wuxm::VisualTreeHelper::GetParent(gv); } catch (...) {}
                auto host = par ? par.try_as<wux::FrameworkElement>() : nullptr;
                if (host && host.try_as<wuxc::Grid>()) {
                    out.found = true;
                    out.grid = gv;
                    out.host = host;
                    out.title = tb;
                    Log(L"[nav] panel anchors found key=%ls host=%p grid=%p title=%d", key.c_str(), winrt::get_abi(host), winrt::get_abi(gv), tb ? 1 : 0);
                    return out;
                }
            }
            continue;
        }
        if (f.d < 14) {
            int n = 0;
            try { n = wuxm::VisualTreeHelper::GetChildrenCount(f.n); } catch (...) { n = 0; }
            for (int i = n - 1; i >= 0; i--) {
                try {
                    auto ch = wuxm::VisualTreeHelper::GetChild(f.n, i);
                    if (ch) st.push_back({ch, f.d + 1});
                } catch (...) {}
            }
        }
    }
    return out;
}

static wux::FrameworkElement MakeSubCategoryCard(std::wstring const& childKey, std::wstring const& name, std::vector<std::wstring> const& glyphs) {
    wuxc::StackPanel outer;
    outer.Spacing(4);
    wuxc::Border card;
    card.Width(120);
    card.Height(120);
    card.CornerRadius(wux::CornerRadius{10, 10, 10, 10});
    card.Background(wuxm::SolidColorBrush(wui::ColorHelper::FromArgb(255, 255, 255, 255)));
    card.BorderBrush(wuxm::SolidColorBrush(wui::ColorHelper::FromArgb(36, 0, 0, 0)));
    card.BorderThickness(wux::Thickness{1, 1, 1, 1});

    wuxc::Grid g;
    for (int c = 0; c < 2; c++) {
        wuxc::ColumnDefinition cd;
        cd.Width(wux::GridLength(1, wux::GridUnitType::Star));
        g.ColumnDefinitions().Append(cd);
        wuxc::RowDefinition rd;
        rd.Height(wux::GridLength(1, wux::GridUnitType::Star));
        g.RowDefinitions().Append(rd);
    }
    for (int i = 0; i < 4; i++) {
        wuxc::Border slot;
        slot.Margin(wux::Thickness{6, 6, 6, 6});
        slot.CornerRadius(wux::CornerRadius{6, 6, 6, 6});
        slot.Background(wuxm::SolidColorBrush(wui::ColorHelper::FromArgb(255, 238, 238, 240)));
        wuxc::TextBlock tb;
        tb.FontSize(15);
        tb.HorizontalAlignment(wux::HorizontalAlignment::Center);
        tb.VerticalAlignment(wux::VerticalAlignment::Center);
        tb.Foreground(wuxm::SolidColorBrush(wui::ColorHelper::FromArgb(255, 70, 70, 70)));
        tb.Text(i < (int)glyphs.size() ? glyphs[i] : L"");
        slot.Child(tb);
        wuxc::Grid::SetRow(slot, i / 2);
        wuxc::Grid::SetColumn(slot, i % 2);
        g.Children().Append(slot);
    }
    card.Child(g);

    wuxc::TextBlock label;
    label.Text(name);
    label.FontSize(13);
    label.HorizontalAlignment(wux::HorizontalAlignment::Center);
    label.TextTrimming(wux::TextTrimming::CharacterEllipsis);
    label.MaxWidth(120);

    outer.Children().Append(card);
    outer.Children().Append(label);

    try {
        card.Tapped([childKey](wf::IInspectable const&, wuxi::TappedRoutedEventArgs const&) {
            PanelLayerEnter(childKey);
        });
        card.ContextRequested([childKey](wux::UIElement const& sender, wuxi::ContextRequestedEventArgs const& args) {
            try {
                args.Handled(true);
                auto fe = sender.try_as<wux::FrameworkElement>();
                if (!fe) return;
                wf::Point pt{0, 0};
                try { args.TryGetPosition(fe, pt); } catch (...) {}
                auto k = childKey;
                PostUi([fe, pt, k]() { ShowCardMenu(fe, pt, k, L""); });
            } catch (...) { LogUnknownException(__LINE__); }
        });
    } catch (...) { LogUnknownException(__LINE__); }
    return outer;
}


// ================= [SPIKE2] 单格四宫格卡片：网格单元注入实验（仅构建副本，不入生产分支） =================
struct Spike2State {
    bool infoLogged = false;
    wux::DependencyObject wrap{nullptr};
    std::vector<wux::UIElement> injected;
    double cellW = 0, cellH = 0;
};
static Spike2State g_s2;
static const wchar_t* kSpikeIconDir = L"F://w11cat-7.2c-artifacts//spike2-icons//";

static wux::DependencyObject SpikeFindWrap(wux::DependencyObject root) {
    if (!root) return nullptr;
    std::vector<wux::DependencyObject> st{root};
    int guard = 0;
    while (!st.empty() && guard < 900) {
        auto n = st.back(); st.pop_back(); guard++;
        if (ClassOfObj(n) == L"Windows.UI.Xaml.Controls.ItemsWrapGrid") return n;
        int c = 0; try { c = wuxm::VisualTreeHelper::GetChildrenCount(n); } catch (...) { c = 0; }
        for (int i = c - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(n, i); if (ch) st.push_back(ch); } catch (...) {} }
    }
    return nullptr;
}
static bool SpikeIconExists(std::wstring const& name) {
    std::wstring path = std::wstring(kSpikeIconDir) + name + L".png";
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}
static wux::FrameworkElement MakeSpikeCell(std::wstring const& childKey, std::wstring const& name, std::vector<std::wstring> const& icons, double W, double H, double gap) {
    wuxc::Grid outer;
    outer.Width(W); outer.Height(H);
    wuxc::RowDefinition r0; r0.Height(wux::GridLength(1, wux::GridUnitType::Star)); outer.RowDefinitions().Append(r0);
    wuxc::RowDefinition r1; r1.Height(wux::GridLength(1, wux::GridUnitType::Auto)); outer.RowDefinitions().Append(r1);

    double side = (W > gap * 3) ? (W - gap * 2) : W - 4;
    wuxc::Border card;
    card.Width(side); card.Height(side);
    card.HorizontalAlignment(wux::HorizontalAlignment::Center);
    card.VerticalAlignment(wux::VerticalAlignment::Center);
    card.CornerRadius(wux::CornerRadius{10, 10, 10, 10});
    card.Background(wuxm::SolidColorBrush(wui::ColorHelper::FromArgb(255, 255, 255, 255)));
    card.BorderBrush(wuxm::SolidColorBrush(wui::ColorHelper::FromArgb(28, 0, 0, 0)));
    card.BorderThickness(wux::Thickness{1, 1, 1, 1});

    wuxc::Grid g;
    for (int c = 0; c < 2; c++) { wuxc::ColumnDefinition cd; cd.Width(wux::GridLength(1, wux::GridUnitType::Star)); g.ColumnDefinitions().Append(cd); }
    for (int r = 0; r < 2; r++) { wuxc::RowDefinition rd; rd.Height(wux::GridLength(1, wux::GridUnitType::Star)); g.RowDefinitions().Append(rd); }
    double pad = gap * 0.6;
    for (int i = 0; i < 4; i++) {
        wuxc::Border slot;
        slot.Margin(wux::Thickness{pad, pad, pad, pad});
        slot.CornerRadius(wux::CornerRadius{6, 6, 6, 6});
        slot.Background(wuxm::SolidColorBrush(wui::ColorHelper::FromArgb(0, 0, 0, 0)));
        if (i < (int)icons.size() && SpikeIconExists(icons[i])) {
            std::wstring path = std::wstring(kSpikeIconDir) + icons[i] + L".png";
            auto src = GetImageSource(path);
            if (src) {
                wuxc::Image img;
                img.Source(src);
                img.Stretch(wuxm::Stretch::Uniform);
                img.HorizontalAlignment(wux::HorizontalAlignment::Center);
                img.VerticalAlignment(wux::VerticalAlignment::Center);
                slot.Child(img);
            }
        } else if (i < (int)icons.size()) {
            wuxc::TextBlock tb;
            tb.Text(icons[i].substr(0, 1));
            tb.FontSize(14);
            tb.HorizontalAlignment(wux::HorizontalAlignment::Center);
            tb.VerticalAlignment(wux::VerticalAlignment::Center);
            tb.Foreground(wuxm::SolidColorBrush(wui::ColorHelper::FromArgb(255, 90, 90, 90)));
            slot.Child(tb);
        }
        wuxc::Grid::SetRow(slot, i / 2);
        wuxc::Grid::SetColumn(slot, i % 2);
        g.Children().Append(slot);
    }
    card.Child(g);
    wuxc::Grid::SetRow(card, 0);
    outer.Children().Append(card);

    wuxc::TextBlock label;
    label.Text(name);
    label.FontSize(12);
    label.HorizontalAlignment(wux::HorizontalAlignment::Center);
    label.TextAlignment(wux::TextAlignment::Center);
    label.TextTrimming(wux::TextTrimming::CharacterEllipsis);
    label.MaxWidth(W);
    label.Margin(wux::Thickness{0, 4, 0, 0});
    wuxc::Grid::SetRow(label, 1);
    outer.Children().Append(label);

    try {
        outer.Tapped([childKey](wf::IInspectable const&, wuxi::TappedRoutedEventArgs const&) { PanelLayerEnter(childKey); });
        outer.ContextRequested([childKey](wux::UIElement const& sender, wuxi::ContextRequestedEventArgs const& args) {
            try {
                args.Handled(true);
                auto fe = sender.try_as<wux::FrameworkElement>();
                if (!fe) return;
                wf::Point pt{0, 0};
                try { args.TryGetPosition(fe, pt); } catch (...) {}
                auto k = childKey;
                PostUi([fe, pt, k]() { ShowCardMenu(fe, pt, k, L""); });
            } catch (...) { LogUnknownException(__LINE__); }
        });
    } catch (...) { LogUnknownException(__LINE__); }
    return outer;
}
static void SpikeClearCells() {
    if (g_s2.wrap) {
        try {
            auto panel = g_s2.wrap.try_as<wuxc::Panel>();
            if (panel) {
                auto kids = panel.Children();
                for (auto const& el : g_s2.injected) {
                    void* want = winrt::get_abi(el);
                    for (uint32_t i = kids.Size(); i > 0; i--) {
                        auto k = kids.GetAt(i - 1);
                        if (k && winrt::get_abi(k) == want) kids.RemoveAt(i - 1);
                    }
                }
            }
        } catch (...) { LogUnknownException(__LINE__); }
    }
    g_s2.injected.clear();
}

// ================= [SPIKE3] 接口/工厂/集合 探测（仅构建副本） =================
typedef HRESULT(__stdcall* Sp3GetIidsFn)(void*, ULONG*, IID**);
typedef HRESULT(__stdcall* Sp3GetClsFn)(void*, HSTRING*);
static std::wstring GuidStr(IID const& g) {
    wchar_t b[64] = {};
    swprintf(b, 64, L"{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
        (unsigned)g.Data1, (unsigned)g.Data2, (unsigned)g.Data3,
        g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return b;
}
static std::wstring ObjIids(void* abi) {
    if (!abi) return L"-";
    auto vt = *(void***)abi;
    if (!vt) return L"-";
    ULONG n = 0; IID* iids = nullptr;
    HRESULT hr = ((Sp3GetIidsFn)vt[3])(abi, &n, &iids);
    if (hr != 0 || !iids) return L"<GetIids fail>";
    std::wstring out;
    for (ULONG i = 0; i < n && i < 8; i++) { if (!out.empty()) out += L","; out += GuidStr(iids[i]); }
    CoTaskMemFree(iids);
    return out;
}
static void Spike3ProbeFactories() {
    static bool done = false;
    if (done) return;
    done = true;
    HMODULE mod = GetModuleHandleW(L"StartMenu.dll");
    using DgafFn = HRESULT(__stdcall*)(HSTRING, void**);
    auto dgaf = mod ? (DgafFn)GetProcAddress(mod, "DllGetActivationFactory") : nullptr;
    if (!dgaf) { Log(L"[spike3] no DllGetActivationFactory"); return; }
    const wchar_t* names[] = { L"StartMenu.AllAppsSuiteViewModel", L"StartMenu.AllAppsSuiteTileViewModel", L"StartMenu.AllAppsTileViewModel", L"StartMenu.AllAppsGroupViewModel" };
    for (auto nm : names) {
        HSTRING hs = nullptr;
        WindowsCreateString(nm, (UINT32)wcslen(nm), &hs);
        void* f = nullptr;
        HRESULT hr = dgaf(hs, &f);
        WindowsDeleteString(hs);
        Log(L"[spike3] factory %ls hr=0x%08X f=%p", nm, (unsigned)hr, f);
        if (hr == 0 && f) {
            void** vt = nullptr;
            if (MemReadable((BYTE*)f + 8, sizeof(void*))) vt = *(void***)((BYTE*)f + 8);
            if (vt && MemReadable(vt, sizeof(void*) * 12)) {
                std::wstring vs;
                for (int i = 0; i < 12; i++) {
                    wchar_t b[32];
                    long long rva = (long long)((BYTE*)vt[i] - (BYTE*)g_base);
                    swprintf(b, 32, L" [%d]=0x%llX", i, (unsigned long long)rva);
                    vs += b;
                }
                Log(L"[spike3] factory vt%ls", vs.c_str());
            }
        }
    }
}
static void Spike3TrySuiteCreate() {
    HMODULE mod = GetModuleHandleW(L"StartMenu.dll");
    using DgafFn = HRESULT(__stdcall*)(HSTRING, void**);
    auto dgaf = mod ? (DgafFn)GetProcAddress(mod, "DllGetActivationFactory") : nullptr;
    if (!dgaf) return;
    const wchar_t* nm = L"StartMenu.AllAppsSuiteViewModel";
    HSTRING cls = nullptr;
    WindowsCreateString(nm, (UINT32)wcslen(nm), &cls);
    void* factory = nullptr;
    HRESULT hr = dgaf(cls, &factory);
    WindowsDeleteString(cls);
    if (hr != 0 || !factory) { Log(L"[spike3] suite factory unavailable hr=0x%08X", (unsigned)hr); return; }
    void** vt = nullptr;
    if (MemReadable((BYTE*)factory + 8, sizeof(void*))) vt = *(void***)((BYTE*)factory + 8);
    if (!vt || !MemReadable(vt, sizeof(void*) * 12)) return;
    void* resolver = ReadGlobalPtr(RVA_GLOBAL_RESOLVER);
    if (!resolver) { Log(L"[spike3] suite create: no resolver"); return; }
    const wchar_t* sname = L"spike3suite";
    HSTRING hn = nullptr;
    WindowsCreateString(sname, (UINT32)wcslen(sname), &hn);
    void* out = nullptr;
    Log(L"[spike3] suite try vt[6] as CreateInstance(self=%p,hname,resolver=%p,&out)", (BYTE*)factory + 8, resolver);
    int32_t hr2 = ((CreateInstFn)vt[6])((BYTE*)factory + 8, hn, resolver, &out);
    WindowsDeleteString(hn);
    Log(L"[spike3] suite vt[6] -> hr=0x%08X out=%p", (unsigned)hr2, out);
    if (hr2 == 0 && out) {
        { wf::IInspectable oi{nullptr}; winrt::attach_abi(oi, out); Log(L"[spike3] suite created class=%ls iids=%ls", ClassOfObj(oi).c_str(), ObjIids(out).c_str()); }
        static void* hold = nullptr; hold = out;
    }
}
static void Spike3DumpSourceItems() {
    if (!g_pl.grid) return;
    try {
        auto src = g_pl.grid.ItemsSource();
        if (!src) { Log(L"[spike3] ItemsSource null"); return; }
        void* sabi = winrt::get_abi(src);
        Log(L"[spike3] source class=%ls iids=%ls", ClassOfObj(src).c_str(), ObjIids(sabi).c_str());
        auto v = src.try_as<wfc::IVector<wf::IInspectable>>();
        uint32_t n = v ? v.Size() : 0;
        for (uint32_t i = 0; i < n && i < 8; i++) {
            auto it = v.GetAt(i);
            if (!it) continue;
            void* iabi = winrt::get_abi(it);
            Log(L"[spike3] src[%u] class=%ls iids=%ls", i, ClassOfObj(it).c_str(), ObjIids(iabi).c_str());
        }
    } catch (...) { LogUnknownException(__LINE__); }
}
static void Spike3ScanGroupsForSuites() {
    try {
        void* allApps = ReadGlobalPtr(RVA_GLOBAL_ALLAPPS);
        if (!allApps || !g_getCatGroups) return;
        void* vecRaw = nullptr;
        if (g_getCatGroups(allApps, &vecRaw) != 0 || !vecRaw) return;
        wf::IInspectable vecInsp{nullptr}; winrt::attach_abi(vecInsp, vecRaw);
        auto vec = vecInsp.try_as<wfc::IVector<wf::IInspectable>>();
        if (!vec) return;
        uint32_t n = vec.Size();
        for (uint32_t gi = 0; gi < n; gi++) {
            auto grp = vec.GetAt(gi);
            if (!grp) continue;
            std::wstring gcls = ClassOfObj(grp);
            if (gcls != L"StartMenu.AllAppsGroupViewModel") continue;
            void* appsRaw = nullptr;
            if (!g_getApps || g_getApps(winrt::get_abi(grp), &appsRaw) != 0 || !appsRaw) continue;
            wf::IInspectable appsInsp{nullptr}; winrt::attach_abi(appsInsp, appsRaw);
            auto apps = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
            if (!apps) continue;
            uint32_t m = apps.Size();
            for (uint32_t k = 0; k < m && k < 12; k++) {
                auto item = apps.GetAt(k);
                if (!item) continue;
                std::wstring icls = ClassOfObj(item);
                if (icls == L"StartMenu.AllAppsTileViewModel") continue;
                Log(L"[spike3] grp[%u] item[%u] class=%ls iids=%ls", gi, k, icls.c_str(), ObjIids(winrt::get_abi(item)).c_str());
            }
        }
    } catch (...) { LogUnknownException(__LINE__); }
}
static void Spike3ExperimentA(std::wstring const& cur) {
    static bool doneA = false, doneB = false;
    if (cur == L"custom:s1") {
        if (doneB) return;
        doneB = true;
        Log(L"[spike3B] begin suite research cur=%ls", cur.c_str());
        Spike3ProbeFactories();
        Spike3TrySuiteCreate();
        return;
    }
    if (doneA) return;
    if (cur != L"custom:p") return;
    doneA = true;
    Log(L"[spike3A] begin new outer vector test cur=%ls", cur.c_str());
    Spike3ProbeFactories();
    Spike3ScanGroupsForSuites();
    // 用原生应用 VM 新建一个 ObservableVector（经原生工厂创建的隐藏组 VM 的 Apps 向量），替换网格 ItemsSource
    std::vector<AppId> ids;
    const wchar_t* want[] = { L"ChatGPT", L"WorkBuddy", L"网易云音乐", L"UU远程" };
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        for (auto nm : want) {
            auto const* e = g_appRegistry.FindByNameFirst(nm);
            if (e && e->present) ids.push_back(e->id);
        }
        Log(L"[spike3A] app ids=%d", (int)ids.size());
    }
    wf::IInspectable grp = CreateGroup(L"spikeA-outer", ids);
    if (!grp) { Log(L"[spike3A] CreateGroup failed"); return; }
    void* appsRaw = nullptr;
    if (!g_getApps || g_getApps(winrt::get_abi(grp), &appsRaw) != 0 || !appsRaw) { Log(L"[spike3A] get Apps failed"); return; }
    wf::IInspectable appsInsp{nullptr}; winrt::attach_abi(appsInsp, appsRaw);
    Log(L"[spike3A] new vector class=%ls iids=%ls", ClassOfObj(appsInsp).c_str(), ObjIids(appsRaw).c_str());
    auto v = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
    Log(L"[spike3A] new vector size=%u", v ? v.Size() : 0);
    static wf::IInspectable holdGrp{nullptr}; holdGrp = grp;
    try {
        g_pl.savedSource = g_pl.grid.ItemsSource();
        g_pl.swapped = true;
        g_pl.grid.ItemsSource(appsInsp);
        Log(L"[spike3A] ItemsSource replaced with new vector");
    } catch (hresult_error const& e) { Log(L"[spike3A] ItemsSource set hresult 0x%08X", (unsigned)e.code().value); }
}

// ================= [SPIKE3C] 原生 Suite 构造/渲染/交互实验（仅构建副本，不入生产分支） =================
// 控制目录：F:\w11cat-7.2c-artifacts\spike3c\runtime\
//   arm.txt  ：存在即启用命令轮询（并让 PanelLayer 仅记录 grid、不创建旧卡片层）
//   cmd.txt  ：第 1 行 "seq:<n>"，其后每行一条命令（UTF-8，空格分隔）
static const wchar_t* kS3cRuntimeDir = L"F:\\w11cat-7.2c-artifacts\\stage72e\\runtime\\";

static bool S3cFileExistsRel(wchar_t const* rel) {
    std::wstring p = std::wstring(kS3cRuntimeDir) + rel;
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}
static bool S3cReadFileRel(wchar_t const* rel, std::string& out) {
    out.clear();
    std::wstring p = std::wstring(kS3cRuntimeDir) + rel;
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[8192]; DWORD n = 0;
    while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0) {
        out.append(buf, n);
        if (out.size() > 512 * 1024) break;
    }
    CloseHandle(h);
    return true;
}
static std::vector<std::string> S3cSplitLines(std::string const& s) {
    std::vector<std::string> out; std::string cur;
    for (char c : s) {
        if (c == '\r') continue;
        if (c == '\n') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
        else cur.push_back(c);
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}
static std::vector<std::string> S3cTokenize(std::string const& line) {
    std::vector<std::string> out; std::string cur;
    for (char c : line) {
        if (c == ' ' || c == '\t') { if (!cur.empty()) { out.push_back(cur); cur.clear(); } }
        else cur.push_back(c);
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static std::atomic<bool> g_s3cArmed{false};
static std::atomic<uint64_t> g_s3cArmCheckMs{0};
static bool Spike3cArmed() {
    uint64_t now = GetTickCount64();
    uint64_t prev = g_s3cArmCheckMs.load(std::memory_order_relaxed);
    if (now - prev >= 400 && g_s3cArmCheckMs.compare_exchange_strong(prev, now)) {
        bool a = S3cFileExistsRel(L"arm.txt");
        g_s3cArmed.store(a, std::memory_order_relaxed);
    }
    return g_s3cArmed.load(std::memory_order_relaxed);
}

static GUID S3cGuid(wchar_t const* s) { GUID g{}; CLSIDFromString(s, &g); return g; }
static const wchar_t* kS3cIidSuite = L"{008B570B-0FB9-5143-B4F0-627139B3A554}";
static const wchar_t* kS3cIidNpc = L"{CF75D69C-F2F4-486B-B302-BB4C09BAEBFA}";
static const wchar_t* kS3cIidItem = L"{7FEF8332-2ECE-5C76-8E6C-F062E99EFD0B}";
static const wchar_t* kS3cIidExpandable = L"{36A9A984-A98B-5A2B-9252-C9DDC492C232}";
static const wchar_t* kS3cIidSuiteFactory = L"{7D59E224-4577-590A-8F24-FD6C810B4F8D}";
static const wchar_t* kS3cIidSuiteTileFactory = L"{67B0288D-E0C3-534F-A393-F5E0747533C9}";
static const wchar_t* kS3cIidGroup = L"{D12BFB00-37F7-5324-9648-6FB733549DB9}";
static const wchar_t* kS3cIidLaunchable = L"{D751D837-8C0E-55B5-91DF-1209C7C43836}";
static const wchar_t* kS3cIidTileDefault = L"{2758E274-DADC-542D-BFD9-F4CD6FAADCAB}";
static const wchar_t* kS3cIidInspectable = L"{AF86E2E0-B12D-4C6A-9C5A-D7AA65101E90}";
static const wchar_t* kS3cIidUnknown = L"{00000000-0000-0000-C000-000000000046}";

static std::wstring S3cHStr(HSTRING h) {
    if (!h) return L"<null>";
    UINT32 len = 0; PCWSTR p = WindowsGetStringRawBuffer(h, &len);
    std::wstring s(p ? p : L"", p ? len : 0);
    WindowsDeleteString(h);
    return s;
}
static int32_t S3cQiRaw(void* obj, GUID const& iid, void** out) {
    if (out) *out = nullptr;
    if (!obj) return (int32_t)0x80004003;
    void** vt = *(void***)obj;
    if (!vt || !vt[0]) return (int32_t)0x80004003;
    typedef int32_t(__stdcall* QIFn)(void*, GUID const&, void**);
    return ((QIFn)vt[0])(obj, iid, out);
}
static void* S3cQi(void* obj, wchar_t const* iidStr) {
    GUID g = S3cGuid(iidStr); void* out = nullptr;
    if (S3cQiRaw(obj, g, &out) != 0) return nullptr;
    return out;
}
static void S3cRel(void* p) {
    if (!p) return;
    void** vt = *(void***)p;
    if (vt && vt[2]) { typedef uint32_t(__stdcall* RelFn)(void*); ((RelFn)vt[2])(p); }
}
static wf::IInspectable S3cCopyFromAbi(void* abi) {
    if (!abi) return nullptr;
    void* q = S3cQi(abi, kS3cIidInspectable);
    if (!q) q = S3cQi(abi, kS3cIidUnknown);
    if (!q) return nullptr;
    wf::IInspectable oi{nullptr};
    winrt::attach_abi(oi, q);
    return oi;
}
static std::wstring S3cClassOfAbi(void* abi) {
    if (!abi) return L"<null>";
    try { auto oi = S3cCopyFromAbi(abi); return oi ? ClassOfObj(oi) : L"<qi-fail>"; } catch (...) { return L"<exc>"; }
}
// NOTE: g_getApps returns IObservableVector<IAllAppsItemViewModel>; in this build that
// interface subobject vtable only contains add/remove_VectorChanged after IInspectable.
// IVector<T> methods live on the QI'd IVector<IAllAppsItemViewModel> interface
// {06C00E56-8E0C-53F5-B22F-7A165A169BE4}; always QI first.
static const wchar_t* kS3cIidIVectorItem = L"{06C00E56-8E0C-53F5-B22F-7A165A169BE4}";
static void* S3cVecAsIVector(void* vec) { return vec ? S3cQi(vec, kS3cIidIVectorItem) : nullptr; }
static int32_t S3cVecSize(void* vec, uint32_t* n) {
    void* iv = S3cVecAsIVector(vec);
    if (!iv) return (int32_t)0x80004002;
    void** vt = *(void***)iv;
    typedef int32_t(__stdcall* Fn)(void*, uint32_t*);
    int32_t hr = ((Fn)vt[7])(iv, n);
    S3cRel(iv);
    return hr;
}
static int32_t S3cVecGetAt(void* vec, uint32_t i, void** out) {
    void* iv = S3cVecAsIVector(vec);
    if (!iv) return (int32_t)0x80004002;
    void** vt = *(void***)iv;
    typedef int32_t(__stdcall* Fn)(void*, uint32_t, void**);
    int32_t hr = ((Fn)vt[6])(iv, i, out);
    S3cRel(iv);
    return hr;
}
static int32_t S3cVecAppend(void* vec, void* item) {
    void* iv = S3cVecAsIVector(vec);
    if (!iv) return (int32_t)0x80004002;
    void** vt = *(void***)iv;
    typedef int32_t(__stdcall* Fn)(void*, void*);
    int32_t hr = ((Fn)vt[13])(iv, item);
    S3cRel(iv);
    return hr;
}
static int32_t S3cVecInsertAt(void* vec, uint32_t idx, void* item) {
    void* iv = S3cVecAsIVector(vec);
    if (!iv) return (int32_t)0x80004002;
    void** vt = *(void***)iv;
    typedef int32_t(__stdcall* Fn)(void*, uint32_t, void*);
    int32_t hr = ((Fn)vt[11])(iv, idx, item);
    S3cRel(iv);
    return hr;
}
static uint32_t S3cFnRva(void* fn) {
    if (!fn || !g_base) return 0xFFFFFFFFu;
    uintptr_t d = (uintptr_t)fn - (uintptr_t)g_base;
    if (d > 0xFFFFFFFFull) return 0xFFFFFFFEu;
    return (uint32_t)d;
}
static void* S3cGetActFactory(wchar_t const* cls, wchar_t const* iidStr, uint32_t expectSlot6Rva, std::wstring& dump) {
    HMODULE mod = GetModuleHandleW(L"StartMenu.dll");
    using DgafFn = HRESULT(__stdcall*)(HSTRING, void**);
    auto dgaf = mod ? (DgafFn)GetProcAddress(mod, "DllGetActivationFactory") : nullptr;
    if (!dgaf) { dump += L" no-dgaf"; return nullptr; }
    HSTRING h = nullptr;
    WindowsCreateString(cls, (UINT32)wcslen(cls), &h);
    void* f = nullptr;
    HRESULT hr = dgaf(h, &f);
    WindowsDeleteString(h);
    dump += L" dgafHr=0x" + std::to_wstring((unsigned)hr) + L" f=" + std::to_wstring((unsigned long long)(uintptr_t)f);
    if (FAILED(hr) || !f) return nullptr;
    dump += L" fClass=" + S3cClassOfAbi(f) + L" fIids=" + ObjIids(f);
    void* fac = S3cQi(f, iidStr);
    if (!fac) { S3cRel(f); dump += L" qiFactory=FAIL"; return nullptr; }
    void** vtf = *(void***)fac;
    uint32_t rva6 = (vtf && vtf[6]) ? S3cFnRva((void*)vtf[6]) : 0xFFFFFFFFu;
    dump += L" fac=" + std::to_wstring((unsigned long long)(uintptr_t)fac) + L" vt=" + std::to_wstring((unsigned long long)(uintptr_t)vtf) +
            L" slot6Rva=0x" + std::to_wstring((unsigned)rva6) + L" expect=0x" + std::to_wstring((unsigned)expectSlot6Rva);
    S3cRel(f); // release activation factory ref; fac holds its own ref
    if (rva6 != expectSlot6Rva) {
        dump += L" RVA_MISMATCH";
        S3cRel(fac);
        return nullptr;
    }
    return fac;
}

typedef int32_t(__stdcall* S3cCreateSuiteFn)(void* self, HSTRING displayName, void* resolver, HSTRING sortName, void* themeManager, void** result);
typedef int32_t(__stdcall* S3cCreateSuiteTileFn)(void* self, void* tile, void** result);

struct S3cAppItem {
    wf::IInspectable keep;   // owns one ref; abi = element interface pointer (IAllAppsItemViewModel)
    void* itemAbi = nullptr; // == winrt::get_abi(keep)
    void* tileDefault = nullptr; // QI({2758E274...}) default interface ptr (owned) if tile
    std::wstring name;
    std::wstring cls;
};
struct S3cState {
    uint64_t lastSeq = 0;
    std::map<std::wstring, wf::IInspectable> suites;
    std::vector<S3cAppItem> apps;
    wf::IInspectable appGroup;
    std::map<std::wstring, wf::IInspectable> outerVecs;
    std::map<std::wstring, wf::IInspectable> outerGroups;
    wuxc::GridView grid{nullptr};
    wf::IInspectable origSource;
    bool swapped = false;
    int outerSeq = 0;
    uint64_t snapDueMs = 0;
    std::wstring snapTag;
    uint64_t cycleOk = 0, cycleFail = 0;
    // async lifecycle cycles: create -> keep alive for delayMs (lets queued InitializeComponent run) -> release
    bool asyncCycles = false;
    int asyncTotal = 0, asyncDone = 0, asyncFail = 0;
    uint64_t asyncDelayMs = 800;
    uint64_t asyncNextMs = 0;
    wf::IInspectable asyncHold{nullptr};
    int asyncPhase = 0; // 0 create next, 1 waiting to release
};
static S3cState g_s3c;

static void S3cProbeItem(void* itemAbi, wchar_t const* label, bool detail = true) {
    if (!itemAbi) { Log(L"[s3c] %ls item=null", label); return; }
    void** vt = *(void***)itemAbi;
    Log(L"[s3c] %ls probe begin abi=%p vt=%p", label, itemAbi, (void*)vt);
    std::wstring cls = S3cClassOfAbi(itemAbi);
    Log(L"[s3c] %ls probe class=%ls", label, cls.c_str());
    std::wstring iids = ObjIids(itemAbi);
    Log(L"[s3c] %ls probe iids=%ls", label, iids.c_str());
    // IAllAppsItemViewModel vtable (verified): 6 DisplayName, 7 AccessibleDisplayName, 8 SortName,
    // 9 Logo, 10 Rank, 11 AllAppsListItemHeight, 12 AllAppsGridItemHeight
    HSTRING dn = nullptr, sn = nullptr, an = nullptr;
    Log(L"[s3c] %ls probe call DisplayName vt[6]=%p", label, (void*)vt[6]);
    int32_t hrDn = vt[6] ? ((int32_t(__stdcall*)(void*, HSTRING*))vt[6])(itemAbi, &dn) : -1;
    Log(L"[s3c] %ls probe DisplayName hr=0x%08X", label, (unsigned)hrDn);
    Log(L"[s3c] %ls probe call Accessible vt[7]=%p", label, (void*)vt[7]);
    int32_t hrAn = vt[7] ? ((int32_t(__stdcall*)(void*, HSTRING*))vt[7])(itemAbi, &an) : -1;
    Log(L"[s3c] %ls probe Accessible hr=0x%08X", label, (unsigned)hrAn);
    Log(L"[s3c] %ls probe call SortName vt[8]=%p", label, (void*)vt[8]);
    int32_t hrSn = vt[8] ? ((int32_t(__stdcall*)(void*, HSTRING*))vt[8])(itemAbi, &sn) : -1;
    Log(L"[s3c] %ls probe SortName hr=0x%08X", label, (unsigned)hrSn);
    void* logo = nullptr;
    Log(L"[s3c] %ls probe call Logo vt[9]=%p", label, (void*)vt[9]);
    int32_t hrLogo = vt[9] ? ((int32_t(__stdcall*)(void*, void**))vt[9])(itemAbi, &logo) : -1;
    Log(L"[s3c] %ls probe Logo hr=0x%08X ptr=%p", label, (unsigned)hrLogo, logo);
    uint32_t rank = 0;
    Log(L"[s3c] %ls probe call Rank vt[10]=%p", label, (void*)vt[10]);
    int32_t hrRank = vt[10] ? ((int32_t(__stdcall*)(void*, uint32_t*))vt[10])(itemAbi, &rank) : -1;
    Log(L"[s3c] %ls probe Rank hr=0x%08X val=%u", label, (unsigned)hrRank, (unsigned)rank);
    Log(L"[s3c] %ls class=%ls iids=%ls", label, cls.c_str(), iids.c_str());
    Log(L"[s3c] %ls DisplayName=%ls(hr=0x%08X) SortName=%ls(hr=0x%08X) Rank=%u(hr=0x%08X) LogoHr=0x%08X LogoPtr=%p LogoClass=%ls Accessible=%ls(hr=0x%08X)",
        label, S3cHStr(dn).c_str(), (unsigned)hrDn, S3cHStr(sn).c_str(), (unsigned)hrSn, (unsigned)rank, (unsigned)hrRank,
        (unsigned)hrLogo, logo, logo ? S3cClassOfAbi(logo).c_str() : L"-", S3cHStr(an).c_str(), (unsigned)hrAn);
    if (logo) { auto lo = S3cCopyFromAbi(logo); S3cRel(logo); }
    (void)detail;
}

static void S3cProbeSuiteRaw(void* anyAbi, wchar_t const* tag) {
    if (!anyAbi) { Log(L"[s3c] probe %ls null", tag); return; }
    void* suiteAbi = S3cQi(anyAbi, kS3cIidSuite);
    if (!suiteAbi) { Log(L"[s3c] probe %ls: input %p is not IAllAppsSuiteViewModel (class=%ls)", tag, anyAbi, S3cClassOfAbi(anyAbi).c_str()); return; }
    Log(L"[s3c] probe %ls class=%ls defaultIids=%ls", tag, S3cClassOfAbi(suiteAbi).c_str(), ObjIids(suiteAbi).c_str());
    struct { wchar_t const* nm; wchar_t const* iid; } qis[] = {
        {L"Suite", kS3cIidSuite}, {L"NPC", kS3cIidNpc}, {L"Item", kS3cIidItem}, {L"Expandable", kS3cIidExpandable},
        {L"Group(neg)", kS3cIidGroup}, {L"Launchable(neg)", kS3cIidLaunchable}, {L"Inspectable", kS3cIidInspectable}, {L"Unknown", kS3cIidUnknown}
    };
    for (auto const& q : qis) {
        void* p = S3cQi(suiteAbi, q.iid);
        Log(L"[s3c] QI %ls %ls -> %ls ptr=%p", tag, q.nm, p ? L"OK" : L"FAIL", p);
        if (p) S3cRel(p);
    }
    void* item = S3cQi(suiteAbi, kS3cIidItem);
    if (item) { S3cProbeItem(item, tag); S3cRel(item); }
    void* exp = S3cQi(suiteAbi, kS3cIidExpandable);
    if (exp) {
        void** vt = *(void***)exp;
        uint8_t isExp = 0xAA, isCol = 0xAA;
        int32_t h1 = vt[6] ? ((int32_t(__stdcall*)(void*, uint8_t*))vt[6])(exp, &isExp) : -1;
        int32_t h2 = vt[8] ? ((int32_t(__stdcall*)(void*, uint8_t*))vt[8])(exp, &isCol) : -1;
        Log(L"[s3c] %ls IsExpanded=%u(hr=0x%08X) IsCollapsed=%u(hr=0x%08X)", tag, (unsigned)isExp, (unsigned)h1, (unsigned)isCol, (unsigned)h2);
        S3cRel(exp);
    }
    void** vt = *(void***)suiteAbi;
    void* apps = nullptr;
    int32_t hrApps = vt[6] ? ((int32_t(__stdcall*)(void*, void**))vt[6])(suiteAbi, &apps) : -1;
    uint32_t nApps = 0;
    if (hrApps == 0 && apps) {
        S3cVecSize(apps, &nApps);
        Log(L"[s3c] %ls get_Apps hr=0x%08X ptr=%p class=%ls size=%u", tag, (unsigned)hrApps, apps, S3cClassOfAbi(apps).c_str(), (unsigned)nApps);
        for (uint32_t i = 0; i < nApps && i < 8; i++) {
            void* it = nullptr; int32_t hg = S3cVecGetAt(apps, i, &it);
            if (hg == 0 && it) {
                std::wstring lbl = std::wstring(tag) + L".app[" + std::to_wstring(i) + L"]";
                S3cProbeItem(it, lbl.c_str());
                S3cRel(it);
            }
        }
        S3cRel(apps);
    } else {
        Log(L"[s3c] %ls get_Apps FAIL hr=0x%08X ptr=%p", tag, (unsigned)hrApps, apps);
    }
    void* ff = nullptr;
    int32_t hrFf = vt[7] ? ((int32_t(__stdcall*)(void*, void**))vt[7])(suiteAbi, &ff) : -1;
    if (hrFf == 0 && ff) {
        uint32_t n = 0; S3cVecSize(ff, &n);
        Log(L"[s3c] %ls get_FirstFourApps hr=0x%08X ptr=%p class=%ls size=%u", tag, (unsigned)hrFf, ff, S3cClassOfAbi(ff).c_str(), (unsigned)n);
        for (uint32_t i = 0; i < n && i < 8; i++) {
            void* it = nullptr; int32_t hg = S3cVecGetAt(ff, i, &it);
            if (hg == 0 && it) {
                std::wstring lbl = std::wstring(tag) + L".first[" + std::to_wstring(i) + L"]";
                S3cProbeItem(it, lbl.c_str());
                S3cRel(it);
            }
        }
        S3cRel(ff);
    } else {
        Log(L"[s3c] %ls get_FirstFourApps FAIL hr=0x%08X ptr=%p", tag, (unsigned)hrFf, ff);
    }
    S3cRel(suiteAbi);
}

static void S3cEnvDump() {
    void* allApps = ReadGlobalPtr(RVA_GLOBAL_ALLAPPS);
    Log(L"[s3c] env g_base=%p size=0x%X allApps=%p", g_base, (unsigned)g_startMenuSize, allApps);
    if (allApps && MemReadable((const BYTE*)allApps - 0x10, 0x80)) {
        void* gres = ReadGlobalPtr(RVA_GLOBAL_RESOLVER);
        Log(L"[s3c] env globalResolver=%p", gres);
        for (int off = 0x20; off <= 0x58; off += 8) {
            void* p = nullptr;
            if (MemReadable((const BYTE*)allApps + off, sizeof(void*))) p = *(void**)((const BYTE*)allApps + off);
            Log(L"[s3c] env allAppsIf+0x%02X=%p class=%ls", (unsigned)off, p, p ? S3cClassOfAbi(p).c_str() : L"-");
        }
        void* resolver = *(void**)((const BYTE*)allApps + 0x38);
        void* theme = *(void**)((const BYTE*)allApps + 0x30);
        Log(L"[s3c] env corrected resolver(allAppsIf+0x38)=%p class=%ls iids=%ls", resolver, S3cClassOfAbi(resolver).c_str(), resolver ? ObjIids(resolver).c_str() : L"-");
        Log(L"[s3c] env corrected theme(allAppsIf+0x30)=%p class=%ls iids=%ls", theme, S3cClassOfAbi(theme).c_str(), theme ? ObjIids(theme).c_str() : L"-");
    } else Log(L"[s3c] env allApps not readable");
    std::wstring dump;
    void* fac = S3cGetActFactory(L"StartMenu.AllAppsSuiteViewModel", kS3cIidSuiteFactory, 0x0FDA80u, dump);
    Log(L"[s3c] env suiteFactory %ls third=%ls", dump.c_str(), fac ? ObjIids(fac).c_str() : L"-");
    if (fac) S3cRel(fac);
    std::wstring dump2;
    void* fac2 = S3cGetActFactory(L"StartMenu.AllAppsSuiteTileViewModel", kS3cIidSuiteTileFactory, 0x0FC1A0u, dump2);
    Log(L"[s3c] env suiteTileFactory %ls third=%ls", dump2.c_str(), fac2 ? ObjIids(fac2).c_str() : L"-");
    if (fac2) S3cRel(fac2);
}

static wf::IInspectable S3cCreateSuiteImpl(wchar_t const* display, wchar_t const* sort, int32_t* hrOut) {
    if (hrOut) *hrOut = -1;
    void* allApps = ReadGlobalPtr(RVA_GLOBAL_ALLAPPS);
    if (!allApps || !MemReadable((const BYTE*)allApps - 0x10, 0x80)) { Log(L"[s3c] create: allApps unreadable"); return nullptr; }
    // allAppsIf = objbase+0x10; native FindSuiteForTile/InitializeTileList use this(objbase)+0x48 resolver, +0x40 theme
    void* resolver = *(void**)((const BYTE*)allApps + 0x38);
    void* theme = *(void**)((const BYTE*)allApps + 0x30);
    if (!resolver || !theme || !MemReadable(resolver, 8) || !MemReadable(theme, 8)) { Log(L"[s3c] create: resolver=%p theme=%p invalid", resolver, theme); return nullptr; }
    std::wstring dump;
    void* fac = S3cGetActFactory(L"StartMenu.AllAppsSuiteViewModel", kS3cIidSuiteFactory, 0x0FDA80u, dump);
    if (!fac) { Log(L"[s3c] create: no valid factory: %ls", dump.c_str()); return nullptr; }
    HSTRING hd = nullptr, hs = nullptr;
    WindowsCreateString(display, (UINT32)wcslen(display), &hd);
    WindowsCreateString(sort, (UINT32)wcslen(sort), &hs);
    void** vt = *(void***)fac;
    void* out = nullptr;
    int32_t hr = ((S3cCreateSuiteFn)vt[6])(fac, hd, resolver, hs, theme, &out);
    WindowsDeleteString(hd); WindowsDeleteString(hs);
    S3cRel(fac);
    Log(L"[s3c] CreateInstance display='%ls' sort='%ls' resolver=%p theme=%p -> hr=0x%08X out=%p", display, sort, resolver, theme, (unsigned)hr, out);
    if (hrOut) *hrOut = hr;
    if (hr != 0 || !out) return nullptr;
    wf::IInspectable oi{nullptr};
    winrt::attach_abi(oi, out);
    return oi;
}

static void S3cPrepareApps(int want) {
    if (want < 0) want = 0;
    if (want > 12) want = 12;
    g_s3c.apps.clear();
    void* allApps = ReadGlobalPtr(RVA_GLOBAL_ALLAPPS);
    if (!allApps || !g_getCatGroups) { Log(L"[s3c] prepareApps: no allApps/getCatGroups"); return; }
    void* gvecRaw = nullptr;
    if (g_getCatGroups(allApps, &gvecRaw) != 0 || !gvecRaw) { Log(L"[s3c] prepareApps: getCatGroups failed"); return; }
    wf::IInspectable gvecInsp{nullptr}; winrt::attach_abi(gvecInsp, gvecRaw);
    auto gvec = gvecInsp.try_as<wfc::IVector<wf::IInspectable>>();
    if (!gvec) { Log(L"[s3c] prepareApps: group vec cast failed"); return; }
    struct Cand { wf::IInspectable keep; void* itemAbi; std::wstring name; std::wstring cls; };
    std::vector<Cand> cands;
    std::set<std::wstring> seenNames;
    uint32_t gn = gvec.Size();
    for (uint32_t gi = 0; gi < gn; gi++) {
        auto grp = gvec.GetAt(gi); if (!grp) continue;
        if (ClassOfObj(grp) != L"StartMenu.AllAppsGroupViewModel") continue;
        void* appsRaw = nullptr;
        if (!g_getApps || g_getApps(winrt::get_abi(grp), &appsRaw) != 0 || !appsRaw) continue;
        wf::IInspectable appsInsp{nullptr}; winrt::attach_abi(appsInsp, appsRaw);
        auto apps = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
        if (!apps) continue;
        uint32_t m = apps.Size();
        for (uint32_t k = 0; k < m; k++) {
            auto item = apps.GetAt(k); if (!item) continue;
            std::wstring cls = ClassOfObj(item);
            if (cls != L"StartMenu.AllAppsTileViewModel") continue; // only native app tiles, skip suites
            void* itemAbi = winrt::get_abi(item);
            HSTRING h = nullptr; std::wstring nm;
            void** vt = *(void***)itemAbi;
            if (vt[6] && ((int32_t(__stdcall*)(void*, HSTRING*))vt[6])(itemAbi, &h) == 0) nm = S3cHStr(h);
            if (nm.empty() || seenNames.count(nm)) continue;
            seenNames.insert(nm);
            Cand c; c.keep = item; c.itemAbi = itemAbi; c.name = nm; c.cls = cls;
            cands.push_back(std::move(c));
        }
    }
    Log(L"[s3c] prepareApps scanned native tiles unique=%d", (int)cands.size());
    // pick fixed preferred order first, then others
    const wchar_t* fixed[] = { L"ChatGPT", L"WorkBuddy", L"网易云音乐", L"UU远程" };
    std::vector<Cand> picked;
    std::set<std::wstring> pickedNames;
    for (int i = 0; i < 4 && want > 0; i++) {
        for (auto& c : cands) {
            if (c.name == fixed[i] && !pickedNames.count(c.name)) { picked.push_back(c); pickedNames.insert(c.name); break; }
        }
    }
    if (want > 4 || (int)picked.size() < want) {
        for (auto& c : cands) {
            if ((int)picked.size() >= want) break;
            if (pickedNames.count(c.name)) continue;
            picked.push_back(c); pickedNames.insert(c.name);
        }
    }
    for (size_t i = 0; i < picked.size() && (int)i < want; i++) {
        S3cAppItem ai;
        ai.keep = picked[i].keep;
        ai.itemAbi = picked[i].itemAbi;
        ai.tileDefault = S3cQi(ai.itemAbi, kS3cIidTileDefault);
        ai.cls = picked[i].cls;
        ai.name = picked[i].name;
        Log(L"[s3c] pick[%u] '%ls' abi=%p tileDefault=%p class=%ls", (unsigned)i, ai.name.c_str(), ai.itemAbi, ai.tileDefault, ai.cls.c_str());
        {
            std::wstring lbl = L"app[" + std::to_wstring(i) + L"]";
            S3cProbeItem(ai.itemAbi, lbl.c_str());
        }
        g_s3c.apps.push_back(std::move(ai));
    }
    Log(L"[s3c] prepareApps selected=%d want=%d", (int)g_s3c.apps.size(), want);
}

static int S3cBuildSuite(wchar_t const* tag, wchar_t const* display, wchar_t const* sort, int count) {
    if (count < 0) count = 0;
    if (count > (int)g_s3c.apps.size()) { Log(L"[s3c] build %ls: need %d apps but only %d cached", tag, count, (int)g_s3c.apps.size()); return -1; }
    int32_t hr = -1;
    wf::IInspectable suite = S3cCreateSuiteImpl(display, sort, &hr);
    if (!suite) { Log(L"[s3c] build %ls: create failed hr=0x%08X", tag, (unsigned)hr); return -1; }
    void* suiteAbi = winrt::get_abi(suite);
    // get Apps vector
    void** svt = *(void***)suiteAbi;
    void* appsVec = nullptr;
    int32_t hrA = svt[6] ? ((int32_t(__stdcall*)(void*, void**))svt[6])(suiteAbi, &appsVec) : -1;
    if (hrA != 0 || !appsVec) { Log(L"[s3c] build %ls: get_Apps failed hr=0x%08X", tag, (unsigned)hrA); return -1; }
    for (int i = 0; i < count; i++) {
        S3cAppItem& ai = g_s3c.apps[i];
        if (!ai.tileDefault) { Log(L"[s3c] build %ls: app[%d] has no tile default iface", tag, i); continue; }
        std::wstring dump;
        void* tfac = S3cGetActFactory(L"StartMenu.AllAppsSuiteTileViewModel", kS3cIidSuiteTileFactory, 0x0FC1A0u, dump);
        if (!tfac) { Log(L"[s3c] build %ls: no suiteTile factory: %ls", tag, dump.c_str()); break; }
        void** tvt = *(void***)tfac;
        void* wrap = nullptr;
        int32_t hrW = ((S3cCreateSuiteTileFn)tvt[6])(tfac, ai.tileDefault, &wrap);
        S3cRel(tfac);
        Log(L"[s3c] build %ls app[%d] '%ls' -> SuiteTile factory hr=0x%08X wrap=%p class=%ls", tag, i, ai.name.c_str(), (unsigned)hrW, wrap, wrap ? S3cClassOfAbi(wrap).c_str() : L"-");
        if (hrW != 0 || !wrap) continue;
        void* item = S3cQi(wrap, kS3cIidItem);
        Log(L"[s3c] build %ls app[%d] QI(Item) %ls iids=%ls", tag, i, item ? L"OK" : L"FAIL", item ? ObjIids(item).c_str() : L"-");
        if (item) {
            int32_t hrApp = S3cVecAppend(appsVec, item);
            Log(L"[s3c] build %ls app[%d] Apps.Append hr=0x%08X", tag, i, (unsigned)hrApp);
            S3cRel(item);
        }
        S3cRel(wrap);
    }
    S3cRel(appsVec);
    g_s3c.suites[tag] = suite;
    Log(L"[s3c] build %ls done suite=%p display='%ls' sort='%ls' count=%d", tag, suiteAbi, display, sort, count);
    return 0;
}

static void S3cReleaseSuite(std::wstring const& tag) {
    auto it = g_s3c.suites.find(tag);
    if (it == g_s3c.suites.end()) { Log(L"[s3c] release %ls: not found", tag.c_str()); return; }
    void* abi = winrt::get_abi(it->second);
    Log(L"[s3c] release %ls abi=%p", tag.c_str(), abi);
    g_s3c.suites.erase(it);
    Log(L"[s3c] release %ls done", tag.c_str());
}

static wuxc::GridView S3cFindGrid() {
    // Prefer grid recorded by armed panel attach (inner category GridView)
    if (g_pl.grid) {
        try {
            auto s = g_pl.grid.ItemsSource();
            if (s) {
                std::wstring sc = ClassOfObj(s);
                if (sc.find(L"ObservableVector") != std::wstring::npos) { g_s3c.grid = g_pl.grid; return g_s3c.grid; }
            }
        } catch (...) {}
    }
    if (g_s3c.grid) { try { if (g_s3c.grid.ItemsSource()) return g_s3c.grid; } catch (...) {} g_s3c.grid = nullptr; }
    try {
        auto content = wux::Window::Current().Content();
        if (!content) return nullptr;
        wux::DependencyObject root = content.try_as<wux::DependencyObject>();
        if (!root) return nullptr;
        struct F { wux::DependencyObject n; int d; };
        std::vector<F> st; st.push_back({root, 0});
        int visited = 0; wuxc::GridView best{nullptr}; int bestScore = -1;
        while (!st.empty() && visited < 3500) {
            F f = st.back(); st.pop_back(); visited++;
            try {
                auto gv = f.n.try_as<wuxc::GridView>();
                if (gv && gv.ItemsSource()) {
                    std::wstring cls = ClassOfObj(gv);
                    uint32_t n = 0; std::wstring srcCls = L"-", firstItemCls = L"-";
                    bool selPresent = false, tplPresent = false;
                    try { selPresent = gv.ItemTemplateSelector() != nullptr; } catch (...) {}
                    try { tplPresent = gv.ItemTemplate() != nullptr; } catch (...) {}
                    try {
                        auto s = gv.ItemsSource(); srcCls = ClassOfObj(s);
                        if (srcCls.find(L"ObservableVector") != std::wstring::npos) {
                            void* iv = S3cVecAsIVector(winrt::get_abi(s));
                            if (iv) { void** vt = *(void***)iv; ((int32_t(__stdcall*)(void*, uint32_t*))vt[7])(iv, &n);
                                if (n > 0) { void* it = nullptr; if (((int32_t(__stdcall*)(void*, uint32_t, void**))vt[6])(iv, 0, &it) == 0 && it) { firstItemCls = S3cClassOfAbi(it); S3cRel(it); } }
                                S3cRel(iv); }
                        }
                    } catch (...) {}
                    Log(L"[s3c] grid candidate ptr=%p class=%ls srcClass=%ls srcN=%u firstItem=%ls selector=%d itemTpl=%d visited=%d",
                        winrt::get_abi(gv), cls.c_str(), srcCls.c_str(), (unsigned)n, firstItemCls.c_str(), selPresent ? 1 : 0, tplPresent ? 1 : 0, visited);
                    bool isObservable = srcCls.find(L"ObservableVector") != std::wstring::npos;
                    bool isCollectionView = srcCls.find(L"ICollectionView") != std::wstring::npos;
                    if (isCollectionView) continue; // never touch the grouped categories overview grid (crash root cause r7)
                    int score = (isObservable ? 30 : 0) + (n > 0 ? 5 : 0) + (firstItemCls.find(L"AllAppsTileViewModel") != std::wstring::npos ? 20 : 0) + (selPresent && !tplPresent ? 2 : 0);
                    if (score > bestScore) { bestScore = score; best = gv; }
                }
            } catch (...) {}
            if (f.d < 16) {
                int n = 0; try { n = wuxm::VisualTreeHelper::GetChildrenCount(f.n); } catch (...) { n = 0; }
                for (int i = n - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(f.n, i); if (ch) st.push_back({ch, f.d + 1}); } catch (...) {} }
            }
        }
        if (best) { g_s3c.grid = best; Log(L"[s3c] grid selected ptr=%p class=%ls", winrt::get_abi(best), ClassOfObj(best).c_str()); }
        else Log(L"[s3c] grid NOT found");
        return best;
    } catch (...) { LogUnknownException(__LINE__); return nullptr; }
}

static int S3cShow(std::vector<std::wstring> const& suiteTags, int nApps) {
    wuxc::GridView grid = S3cFindGrid();
    if (!grid) { Log(L"[s3c] show: no grid"); return -1; }
    try {
        std::wstring sc = ClassOfObj(grid.ItemsSource());
        if (sc.find(L"ICollectionView") != std::wstring::npos) { Log(L"[s3c] show: REFUSE grid with ICollectionView source (%ls)", sc.c_str()); return -1; }
    } catch (...) {}
    if (nApps < 0) nApps = 0;
    if (nApps > (int)g_s3c.apps.size()) nApps = (int)g_s3c.apps.size();
    std::vector<AppId> ids; // empty: we append native app items ourselves (no dependency on global registry / user config)
    std::wstring gname = L"s3c-outer-" + std::to_wstring(++g_s3c.outerSeq);
    wf::IInspectable outer = CreateGroup(gname, ids);
    if (!outer) { Log(L"[s3c] show: CreateGroup failed"); return -1; }
    void* vecRaw = nullptr;
    if (!g_getApps || g_getApps(winrt::get_abi(outer), &vecRaw) != 0 || !vecRaw) { Log(L"[s3c] show: g_getApps failed"); return -1; }
    wf::IInspectable vecInsp{nullptr};
    winrt::attach_abi(vecInsp, vecRaw);
    void* vecAbi = winrt::get_abi(vecInsp);
    // insert suites at front in order
    for (size_t k = 0; k < suiteTags.size(); k++) {
        auto it = g_s3c.suites.find(suiteTags[k]);
        if (it == g_s3c.suites.end()) { Log(L"[s3c] show: suite '%ls' missing", suiteTags[k].c_str()); continue; }
        void* item = S3cQi(winrt::get_abi(it->second), kS3cIidItem);
        if (!item) { Log(L"[s3c] show: QI Item fail for '%ls'", suiteTags[k].c_str()); continue; }
        int32_t hr = S3cVecInsertAt(vecAbi, (uint32_t)k, item);
        Log(L"[s3c] show: outer.InsertAt(%u, suite '%ls' item=%p) hr=0x%08X", (unsigned)k, suiteTags[k].c_str(), item, (unsigned)hr);
        S3cRel(item);
    }
    for (int i = 0; i < nApps; i++) {
        int32_t hr = S3cVecAppend(vecAbi, g_s3c.apps[i].itemAbi);
        Log(L"[s3c] show: outer.Append(app[%d] '%ls' abi=%p) hr=0x%08X", i, g_s3c.apps[i].name.c_str(), g_s3c.apps[i].itemAbi, (unsigned)hr);
    }
    uint32_t n = 0; S3cVecSize(vecAbi, &n);
    Log(L"[s3c] show: vector class=%ls size=%u iids=%ls", S3cClassOfAbi(vecAbi).c_str(), (unsigned)n, ObjIids(vecAbi).c_str());
    for (uint32_t i = 0; i < n && i < 16; i++) {
        void* it = nullptr;
        if (S3cVecGetAt(vecAbi, i, &it) == 0 && it) {
            Log(L"[s3c] show: outer[%u] class=%ls ptr=%p", (unsigned)i, S3cClassOfAbi(it).c_str(), it);
            S3cRel(it);
        }
    }
    if (!g_s3c.swapped) {
        g_s3c.origSource = grid.ItemsSource();
        bool hasOrig = g_s3c.origSource != nullptr;
        Log(L"[s3c] show: saved origSource=%p valid=%d", winrt::get_abi(g_s3c.origSource), hasOrig ? 1 : 0);
        g_s3c.swapped = true;
    }
    try {
        grid.ItemsSource(vecInsp);
        Log(L"[s3c] show: grid.ItemsSource set to %p", vecAbi);
    } catch (hresult_error const& e) {
        Log(L"[s3c] show: grid.ItemsSource hresult 0x%08X", (unsigned)e.code().value);
        return -1;
    } catch (...) { LogUnknownException(__LINE__); return -1; }
    g_s3c.outerVecs[gname] = vecInsp;
    g_s3c.outerGroups[gname] = outer;
    g_s3c.snapTag = gname;
    g_s3c.snapDueMs = GetTickCount64() + 1500;
    return 0;
}

static void S3cDumpGridVisual(wchar_t const* tag) {
    wuxc::GridView grid = S3cFindGrid();
    if (!grid) { Log(L"[s3c] snap %ls: no grid", tag); return; }
    double gw = 0, gh = 0; try { auto fe = grid.try_as<wux::FrameworkElement>(); if (fe) { gw = fe.ActualWidth(); gh = fe.ActualHeight(); } } catch (...) {}
    uint32_t srcN = 0; std::wstring srcCls = L"-";
    try { auto s = grid.ItemsSource(); if (s) { srcCls = ClassOfObj(s); auto v = s.try_as<wfc::IVector<wf::IInspectable>>(); if (v) srcN = v.Size(); } } catch (...) {}
    bool selPresent = false, tplPresent = false;
    try { selPresent = grid.ItemTemplateSelector() != nullptr; } catch (...) {}
    try { tplPresent = grid.ItemTemplate() != nullptr; } catch (...) {}
    Log(L"[s3c] snap %ls grid=%p size=%.0fx%.0f srcClass=%ls srcN=%u selector=%d itemTemplate=%d swapped=%d", tag, winrt::get_abi(grid), gw, gh, srcCls.c_str(), (unsigned)srcN, selPresent ? 1 : 0, tplPresent ? 1 : 0, g_s3c.swapped ? 1 : 0);
    // find ItemsWrapGrid
    wux::DependencyObject wrap{nullptr};
    {
        std::vector<wux::DependencyObject> st; st.push_back(grid.try_as<wux::DependencyObject>());
        int guard = 0;
        while (!st.empty() && guard++ < 900) {
            auto nd = st.back(); st.pop_back();
            if (!nd) continue;
            if (ClassOfObj(nd) == L"Windows.UI.Xaml.Controls.ItemsWrapGrid") { wrap = nd; break; }
            int c = 0; try { c = wuxm::VisualTreeHelper::GetChildrenCount(nd); } catch (...) {}
            for (int i = c - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(nd, i); if (ch) st.push_back(ch); } catch (...) {} }
        }
    }
    if (!wrap) { Log(L"[s3c] snap %ls: ItemsWrapGrid NOT found", tag); return; }
    auto panel = wrap.try_as<wuxc::Panel>();
    uint32_t kids = 0;
    if (panel) { try { kids = panel.Children().Size(); } catch (...) {} }
    double iw = -1, ih = -1;
    try { auto wg = wrap.try_as<wuxc::ItemsWrapGrid>(); if (wg) { iw = wg.ItemWidth(); ih = wg.ItemHeight(); } } catch (...) {}
    Log(L"[s3c] snap %ls wrap class=%ls children=%u ItemWidth=%.1f ItemHeight=%.1f", tag, ClassOfObj(wrap).c_str(), (unsigned)kids, iw, ih);
    if (!panel) return;
    for (uint32_t i = 0; i < kids && i < 12; i++) {
        wux::UIElement ch{nullptr};
        try { ch = panel.Children().GetAt(i); } catch (...) { continue; }
        if (!ch) continue;
        double w = 0, h = 0;
        try { auto fe = ch.try_as<wux::FrameworkElement>(); if (fe) { w = fe.ActualWidth(); h = fe.ActualHeight(); } } catch (...) {}
        std::wstring dcCls = L"-";
        try { auto dc = ch.try_as<wux::FrameworkElement>(); if (dc) { auto dcv = dc.DataContext(); if (dcv) dcCls = ClassOfObj(dcv); } } catch (...) {}
        // collect subtree stats: images, textblocks texts, classes
        int imgTotal = 0, imgWithSource = 0, tbCount = 0, nodes = 0;
        std::wstring texts, classes;
        std::vector<wux::DependencyObject> q; q.push_back(ch.try_as<wux::DependencyObject>());
        for (size_t qi = 0; qi < q.size() && nodes < 220; qi++) {
            auto nd = q[qi]; if (!nd) continue; nodes++;
            std::wstring c = ClassOfObj(nd);
            if (classes.size() < 220) { if (!classes.empty()) classes += L","; classes += c; }
            if (auto tb = nd.try_as<wuxc::TextBlock>()) {
                tbCount++;
                try { std::wstring t = std::wstring(tb.Text().c_str()); if (!t.empty()) { if (texts.size() < 220) { if (!texts.empty()) texts += L"|"; texts += t; } } } catch (...) {}
            }
            if (auto im = nd.try_as<wuxc::Image>()) {
                imgTotal++;
                try { bool has = im.Source() != nullptr; if (has) imgWithSource++; } catch (...) {}
            }
            int c2 = 0; try { c2 = wuxm::VisualTreeHelper::GetChildrenCount(nd); } catch (...) {}
            for (int k = 0; k < c2; k++) { try { auto cch = wuxm::VisualTreeHelper::GetChild(nd, k); if (cch) q.push_back(cch); } catch (...) {} }
        }
        Log(L"[s3c] snap %ls child[%u] class=%ls size=%.0fx%.0f dc=%ls nodes=%d imgs=%d imgsWithSource=%d tb=%d texts='%ls' sub='%ls'",
            tag, (unsigned)i, ClassOfObj(ch).c_str(), w, h, dcCls.c_str(), nodes, imgTotal, imgWithSource, tbCount, texts.c_str(), classes.c_str());
    }
}

static void S3cFindClass(wchar_t const* tag, std::wstring const& sub) {
    try {
        auto content = wux::Window::Current().Content();
        if (!content) { Log(L"[s3c] find %ls: no content", tag); return; }
        wux::DependencyObject root = content.try_as<wux::DependencyObject>();
        std::vector<wux::DependencyObject> st; st.push_back(root);
        int visited = 0, hits = 0;
        while (!st.empty() && visited < 6000) {
            auto nd = st.back(); st.pop_back(); visited++;
            if (!nd) continue;
            std::wstring cls = ClassOfObj(nd);
            if (cls.find(sub) != std::wstring::npos) {
                hits++;
                if (hits <= 12) {
                    double w = 0, h = 0; std::wstring texts;
                    try { auto fe = nd.try_as<wux::FrameworkElement>(); if (fe) { w = fe.ActualWidth(); h = fe.ActualHeight(); } } catch (...) {}
                    Log(L"[s3c] find %ls hit[%d] class=%ls size=%.0fx%.0f", tag, hits, cls.c_str(), w, h);
                }
            }
            int c = 0; try { c = wuxm::VisualTreeHelper::GetChildrenCount(nd); } catch (...) {}
            for (int i = c - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(nd, i); if (ch) st.push_back(ch); } catch (...) {} }
        }
        // popups too
        try {
            auto wins = wux::Window::Current();
            auto popups = wuxm::VisualTreeHelper::GetOpenPopups(wins);
            for (auto const& p : popups) {
                auto ch = p.Child();
                if (!ch) continue;
                std::wstring cls = ClassOfObj(ch);
                if (cls.find(sub) != std::wstring::npos) { hits++; Log(L"[s3c] find %ls popup-child class=%ls", tag, cls.c_str()); }
            }
            Log(L"[s3c] find %ls popups=%u", tag, (unsigned)popups.Size());
        } catch (...) {}
        Log(L"[s3c] find %ls sub='%ls' visited=%d hits=%d", tag, sub.c_str(), visited, hits);
    } catch (...) { LogUnknownException(__LINE__); }
}

static void S3cScanNativeSuites() {
    try {
        void* allApps = ReadGlobalPtr(RVA_GLOBAL_ALLAPPS);
        if (!allApps || !g_getCatGroups) { Log(L"[s3c] scan_native: no allApps/getCatGroups"); return; }
        void* vecRaw = nullptr;
        if (g_getCatGroups(allApps, &vecRaw) != 0 || !vecRaw) { Log(L"[s3c] scan_native: getCatGroups fail"); return; }
        wf::IInspectable vecInsp{nullptr}; winrt::attach_abi(vecInsp, vecRaw);
        auto vec = vecInsp.try_as<wfc::IVector<wf::IInspectable>>();
        if (!vec) { Log(L"[s3c] scan_native: vec cast fail"); return; }
        uint32_t n = vec.Size(); int found = 0;
        for (uint32_t gi = 0; gi < n; gi++) {
            auto grp = vec.GetAt(gi); if (!grp) continue;
            if (ClassOfObj(grp) != L"StartMenu.AllAppsGroupViewModel") continue;
            void* appsRaw = nullptr;
            if (!g_getApps || g_getApps(winrt::get_abi(grp), &appsRaw) != 0 || !appsRaw) continue;
            wf::IInspectable appsInsp{nullptr}; winrt::attach_abi(appsInsp, appsRaw);
            auto apps = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
            if (!apps) continue;
            uint32_t m = apps.Size();
            for (uint32_t k = 0; k < m && k < 14; k++) {
                auto item = apps.GetAt(k); if (!item) continue;
                if (ClassOfObj(item) != L"StartMenu.AllAppsSuiteViewModel") continue;
                found++;
                wchar_t tagbuf[64]; swprintf(tagbuf, 64, L"native[%u.%u]", (unsigned)gi, (unsigned)k);
                Log(L"[s3c] scan_native %ls ptr=%p", tagbuf, winrt::get_abi(item));
                if (found <= 2) S3cProbeSuiteRaw(winrt::get_abi(item), tagbuf);
            }
        }
        Log(L"[s3c] scan_native totalSuites=%d", found);
    } catch (...) { LogUnknownException(__LINE__); }
}

static void S3cSuiteInfo(std::wstring const& tag) {
    auto it = g_s3c.suites.find(tag);
    if (it == g_s3c.suites.end()) { Log(L"[s3c] suiteinfo %ls: missing", tag.c_str()); return; }
    void* abi = winrt::get_abi(it->second);
    void* item = S3cQi(abi, kS3cIidItem);
    if (item) {
        void** vt = *(void***)item;
        double gh = -1.0, lh = -1.0;
        int32_t hrG = vt[12] ? ((int32_t(__stdcall*)(void*, double*))vt[12])(item, &gh) : -1;
        int32_t hrL = vt[11] ? ((int32_t(__stdcall*)(void*, double*))vt[11])(item, &lh) : -1;
        HSTRING dn = nullptr, sn = nullptr, an = nullptr;
        if (vt[6]) ((int32_t(__stdcall*)(void*, HSTRING*))vt[6])(item, &dn);
        if (vt[8]) ((int32_t(__stdcall*)(void*, HSTRING*))vt[8])(item, &sn);
        if (vt[7]) ((int32_t(__stdcall*)(void*, HSTRING*))vt[7])(item, &an);
        void* logo = nullptr;
        if (vt[9]) ((int32_t(__stdcall*)(void*, void**))vt[9])(item, &logo);
        if (logo) { S3cRel(logo); }
        Log(L"[s3c] suiteinfo %ls class=%ls item=%p unk=%p GridH=%.2f(hr=0x%08X) ListH=%.2f(hr=0x%08X) DisplayName='%ls' SortName='%ls' Accessible='%ls' Logo=%p",
            tag.c_str(), S3cClassOfAbi(abi).c_str(), item, Fix3cCanonicalUnk(item), gh, (unsigned)hrG, lh, (unsigned)hrL,
            S3cHStr(dn).c_str(), S3cHStr(sn).c_str(), S3cHStr(an).c_str(), logo);
        S3cRel(item);
    } else Log(L"[s3c] suiteinfo %ls: QI Item FAIL", tag.c_str());
    void* exp = S3cQi(abi, kS3cIidExpandable);
    if (exp) {
        void** evt = *(void***)exp;
        uint8_t e = 0xAA, c = 0xAA;
        int32_t h1 = evt[6] ? ((int32_t(__stdcall*)(void*, uint8_t*))evt[6])(exp, &e) : -1;
        int32_t h2 = evt[8] ? ((int32_t(__stdcall*)(void*, uint8_t*))evt[8])(exp, &c) : -1;
        Log(L"[s3c] suiteinfo %ls IsExpanded=%u(hr=0x%08X) IsCollapsed=%u(hr=0x%08X)", tag.c_str(), (unsigned)e, (unsigned)h1, (unsigned)c, (unsigned)h2);
        S3cRel(exp);
    } else Log(L"[s3c] suiteinfo %ls: QI Expandable FAIL", tag.c_str());
    void** svt = *(void***)abi;
    void* apps = nullptr;
    int32_t hrA = svt[6] ? ((int32_t(__stdcall*)(void*, void**))svt[6])(abi, &apps) : -1;
    uint32_t nApps = 0;
    if (hrA == 0 && apps) { S3cVecSize(apps, &nApps); S3cRel(apps); }
    void* ff = nullptr;
    int32_t hrF = svt[7] ? ((int32_t(__stdcall*)(void*, void**))svt[7])(abi, &ff) : -1;
    uint32_t nFf = 0;
    if (hrF == 0 && ff) { S3cVecSize(ff, &nFf); S3cRel(ff); }
    Log(L"[s3c] suiteinfo %ls Apps=%u FirstFourApps=%u", tag.c_str(), (unsigned)nApps, (unsigned)nFf);
}

static void S3cSetExpanded(std::wstring const& tag, int val) {
    auto it = g_s3c.suites.find(tag);
    if (it == g_s3c.suites.end()) { Log(L"[s3c] setexp %ls: missing", tag.c_str()); return; }
    void* abi = winrt::get_abi(it->second);
    void* exp = S3cQi(abi, kS3cIidExpandable);
    if (!exp) { Log(L"[s3c] setexp %ls: QI Expandable FAIL", tag.c_str()); return; }
    void** evt = *(void***)exp;
    int32_t hr = -1;
    if (evt[7]) hr = ((int32_t(__stdcall*)(void*, uint8_t))evt[7])(exp, (uint8_t)(val ? 1 : 0));
    Log(L"[s3c] setexp %ls val=%d hr=0x%08X", tag.c_str(), val, (unsigned)hr);
    S3cRel(exp);
}

static int S3cBuildNestedSuite(std::wstring const& tag, std::wstring const& display, std::wstring const& sort, std::wstring const& innerTag) {
    auto it = g_s3c.suites.find(innerTag);
    if (it == g_s3c.suites.end()) { Log(L"[s3c] buildnest %ls: inner '%ls' missing", tag.c_str(), innerTag.c_str()); return -1; }
    int32_t hr = -1;
    wf::IInspectable suite = S3cCreateSuiteImpl(display.c_str(), sort.c_str(), &hr);
    if (!suite) { Log(L"[s3c] buildnest %ls: create failed hr=0x%08X", tag.c_str(), (unsigned)hr); return -1; }
    void* suiteAbi = winrt::get_abi(suite);
    void** svt = *(void***)suiteAbi;
    void* appsVec = nullptr;
    int32_t hrA = svt[6] ? ((int32_t(__stdcall*)(void*, void**))svt[6])(suiteAbi, &appsVec) : -1;
    if (hrA != 0 || !appsVec) { Log(L"[s3c] buildnest %ls: get_Apps failed hr=0x%08X", tag.c_str(), (unsigned)hrA); return -1; }
    void* innerItem = S3cQi(winrt::get_abi(it->second), kS3cIidItem);
    int32_t hrApp = innerItem ? S3cVecAppend(appsVec, innerItem) : -1;
    Log(L"[s3c] buildnest %ls: append inner '%ls' item=%p hr=0x%08X", tag.c_str(), innerTag.c_str(), innerItem, (unsigned)hrApp);
    if (innerItem) S3cRel(innerItem);
    S3cRel(appsVec);
    if (hrApp != 0) { Log(L"[s3c] buildnest %ls: append failed -> discard", tag.c_str()); return -1; }
    g_s3c.suites[tag] = suite;
    Log(L"[s3c] buildnest %ls done suite=%p display='%ls' sort='%ls' inner='%ls'", tag.c_str(), suiteAbi, display.c_str(), sort.c_str(), innerTag.c_str());
    return 0;
}

static void S3cTestGroupAsItem() {
    wf::IInspectable grp = CreateGroup(L"s3c-probe-group", std::vector<AppId>{});
    if (!grp) { Log(L"[s3c] groupitem: CreateGroup failed"); return; }
    void* abi = winrt::get_abi(grp);
    Log(L"[s3c] groupitem group class=%ls iids=%ls", S3cClassOfAbi(abi).c_str(), ObjIids(abi).c_str());
    void* item = S3cQi(abi, kS3cIidItem);
    Log(L"[s3c] groupitem QI(IAllAppsItemViewModel) -> %ls", item ? L"OK" : L"FAIL");
    if (item) S3cRel(item);
    void* sf = S3cQi(abi, kS3cIidSuite);
    Log(L"[s3c] groupitem QI(IAllAppsSuiteViewModel) -> %ls", sf ? L"OK" : L"FAIL");
    if (sf) S3cRel(sf);
    // try appending group into a fresh suite's Apps (typed IObservableVector<IAllAppsItemViewModel>)
    int32_t hr0 = -1;
    wf::IInspectable hold = S3cCreateSuiteImpl(L"s3c-probe-holder", L"s3c_probe_holder", &hr0);
    if (hold) {
        void* habi = winrt::get_abi(hold);
        void** svt = *(void***)habi;
        void* appsVec = nullptr;
        if (svt[6] && ((int32_t(__stdcall*)(void*, void**))svt[6])(habi, &appsVec) == 0 && appsVec) {
            int32_t hr = S3cVecAppend(appsVec, abi);
            Log(L"[s3c] groupitem append group into suite.Apps -> hr=0x%08X", (unsigned)hr);
            S3cRel(appsVec);
        }
        g_s3c.suites[L"grouphold"] = hold;
    } else Log(L"[s3c] groupitem create holder failed hr=0x%08X", (unsigned)hr0);
}

static void S3cExecCommand(std::vector<std::string> const& tk) {
    if (tk.empty()) return;
    std::string cmd = tk[0];
    bool armed = Spike3cArmed();
    if (cmd == "env") { S3cEnvDump(); return; }
    if (cmd == "scan_native") { S3cScanNativeSuites(); return; }
    if (cmd == "apps") { int n = tk.size() > 1 ? atoi(tk[1].c_str()) : 4; S3cPrepareApps(n); return; }
    if (cmd == "create") {
        if (tk.size() < 2) { Log(L"[s3c] create: need tag"); return; }
        std::wstring tag = U82W(tk[1]);
        int32_t hr = -1;
        wf::IInspectable suite = S3cCreateSuiteImpl(L"w11cat Spike 3C Empty Suite", L"w11cat_s3c_empty", &hr);
        if (suite) { g_s3c.suites[tag] = suite; Log(L"[s3c] create %ls OK ptr=%p", tag.c_str(), winrt::get_abi(suite)); }
        else Log(L"[s3c] create %ls FAIL hr=0x%08X", tag.c_str(), (unsigned)hr);
        return;
    }
    if (cmd == "build") {
        if (tk.size() < 5) { Log(L"[s3c] build: <tag> <display> <sort> <count>"); return; }
        std::wstring tag = U82W(tk[1]), disp = U82W(tk[2]), sort = U82W(tk[3]);
        int count = atoi(tk[4].c_str());
        S3cBuildSuite(tag.c_str(), disp.c_str(), sort.c_str(), count);
        return;
    }
    if (cmd == "probe") {
        if (tk.size() < 2) { Log(L"[s3c] probe: need tag"); return; }
        std::wstring tag = U82W(tk[1]);
        auto it = g_s3c.suites.find(tag);
        if (it == g_s3c.suites.end()) { Log(L"[s3c] probe %ls: missing", tag.c_str()); return; }
        S3cProbeSuiteRaw(winrt::get_abi(it->second), tag.c_str());
        return;
    }
    if (cmd == "release") {
        if (tk.size() < 2) return;
        S3cReleaseSuite(U82W(tk[1]));
        return;
    }
    if (cmd == "cycles") {
        int n = tk.size() > 1 ? atoi(tk[1].c_str()) : 10;
        if (n > 500) n = 500;
        g_s3c.cycleOk = 0; g_s3c.cycleFail = 0;
        for (int i = 0; i < n; i++) {
            int32_t hr = -1;
            wf::IInspectable s = S3cCreateSuiteImpl(L"w11cat Spike 3C Cycle Suite", L"w11cat_s3c_cycle", &hr);
            if (!s) { g_s3c.cycleFail++; Log(L"[s3c] cycle %d/%d FAIL hr=0x%08X", i + 1, n, (unsigned)hr); continue; }
            void* abi = winrt::get_abi(s);
            std::wstring cls = S3cClassOfAbi(abi);
            void* qiItem = S3cQi(abi, kS3cIidItem); if (qiItem) S3cRel(qiItem);
            void* qiExp = S3cQi(abi, kS3cIidExpandable); if (qiExp) S3cRel(qiExp);
            void** vt = *(void***)abi; void* apps = nullptr; uint32_t sz = 0;
            if (vt[6] && ((int32_t(__stdcall*)(void*, void**))vt[6])(abi, &apps) == 0 && apps) { S3cVecSize(apps, &sz); S3cRel(apps); }
            g_s3c.cycleOk++;
            Log(L"[s3c] cycle %d/%d OK ptr=%p class=%ls appsSize=%u qiItem=%d qiExp=%d", i + 1, n, abi, cls.c_str(), (unsigned)sz, qiItem ? 1 : 0, qiExp ? 1 : 0);
        }
        Log(L"[s3c] cycles done n=%d ok=%llu fail=%llu", n, (unsigned long long)g_s3c.cycleOk, (unsigned long long)g_s3c.cycleFail);
        return;
    }
    if (cmd == "cycles_async") {
        int n = tk.size() > 1 ? atoi(tk[1].c_str()) : 10;
        int delay = tk.size() > 2 ? atoi(tk[2].c_str()) : 800;
        if (n < 1) n = 1; if (n > 200) n = 200;
        if (delay < 400) delay = 400; if (delay > 5000) delay = 5000;
        g_s3c.asyncCycles = true;
        g_s3c.asyncTotal = n; g_s3c.asyncDone = 0; g_s3c.asyncFail = 0;
        g_s3c.asyncDelayMs = (uint64_t)delay; g_s3c.asyncPhase = 0;
        g_s3c.asyncNextMs = GetTickCount64() + 100;
        g_s3c.asyncHold = nullptr;
        Log(L"[s3c] cycles_async scheduled n=%d holdMs=%d", n, delay);
        return;
    }
    if (cmd == "suiteinfo") {
        if (tk.size() < 2) return;
        S3cSuiteInfo(U82W(tk[1]));
        return;
    }
    if (cmd == "setexp") {
        if (tk.size() < 3) return;
        S3cSetExpanded(U82W(tk[1]), atoi(tk[2].c_str()));
        return;
    }
    if (cmd == "buildnest") {
        if (tk.size() < 5) { Log(L"[s3c] buildnest: <tag> <display> <sort> <innerTag>"); return; }
        S3cBuildNestedSuite(U82W(tk[1]), U82W(tk[2]), U82W(tk[3]), U82W(tk[4]));
        return;
    }
    if (cmd == "groupitem") { S3cTestGroupAsItem(); return; }
    if (cmd == "opencat") {
        if (tk.size() < 2) { Log(L"[fix.cmd] opencat: need key"); return; }
        std::wstring k = U82W(tk[1]);
        Log(L"[fix.cmd] opencat key=%ls (same code path as menu 打开分类 -> ExpandCategoryByKey)", k.c_str());
        ExpandCategoryByKey(k);
        return;
    }
    if (cmd == "enterkey") {
        if (tk.size() < 2) return;
        std::wstring k = U82W(tk[1]);
        Log(L"[fix.cmd] enterkey key=%ls", k.c_str());
        Fix3cEnterChild(k, L"cmd");
        return;
    }
    if (cmd == "back") { Fix3cBack(); return; }
    if (cmd == "fixstate") { Fix3cDiagState(); return; }
    if (cmd == "treedump") { Fix3cTreeDump(); return; }
    if (cmd == "e1mode") { E1CmdMode(tk.size() > 1 ? (atoi(tk[1].c_str()) != 0) : true); return; }
    if (cmd == "e1probe") { E1CmdProbe(); return; }
    if (cmd == "e1groups") { E1CmdGroups(); return; }
    if (cmd == "e1mix") { E1CmdMix(tk.size() > 1 ? U82W(tk[1]) : L"v1"); return; }
    if (cmd == "e1dump") { E1CmdDump(tk.size() > 1 ? U82W(tk[1]) : L"e1"); return; }
    if (cmd == "e1clear") { E1CmdClear(); return; }
    if (cmd == "e2build") {
        if (tk.size() < 5) { Log(L"[e2] e2build: <tag> <display> <sort> <innerTag|-> [wrapN]"); return; }
        int wrapN = tk.size() > 5 ? atoi(tk[5].c_str()) : 0;
        E2CmdBuild(U82W(tk[1]), U82W(tk[2]), U82W(tk[3]), U82W(tk[4]), wrapN);
        return;
    }
    if (cmd == "e2inject") { E2CmdInject(tk.size() > 1 ? U82W(tk[1]) : L""); return; }
    if (cmd == "e2modal") { E2CmdModal(); return; }
    if (cmd == "wrapapps") { if (tk.size() < 3) { Log(L"[e3] wrapapps: <tag> <name1[,name2...]>"); return; } E3CmdWrapApps(U82W(tk[1]), U82W(tk[2])); return; }
    if (cmd == "suiteappend") { if (tk.size() < 3) { Log(L"[e3] suiteappend: <parentTag> <childTag>"); return; } E3CmdSuiteAppend(U82W(tk[1]), U82W(tk[2])); return; }
    if (cmd == "suitedump") { if (tk.size() < 2) { Log(L"[e3] suitedump: <tag>"); return; } E3CmdSuiteDump(U82W(tk[1])); return; }
    if (cmd == "e3pdiag") { E3pDiag(); return; }
    if (cmd == "e3goto") { if (tk.size() < 2) { Log(L"[e3p] e3goto: <display>"); return; } E3pTestGoto(U82W(tk[1])); return; }
    if (cmd == "e3native") {
        bool on = tk.size() > 1 ? (atoi(tk[1].c_str()) != 0) : true;
        Log(L"[e3p] nativeMode %d -> %d", g_e3p.nativeMode ? 1 : 0, on ? 1 : 0);
        g_e3p.nativeMode = on;
        return;
    }
    if (cmd == "e3psave") {
        SaveConfigLocked();   // [E3P] 持久化验证：把当前内存配置（v4）写盘
        Log(L"[e3p] save done path=%ls", g_cfgPath.c_str());
        return;
    }
    if (cmd == "grid") { S3cFindGrid(); return; }
    if (cmd == "hidelayer") {
        try { if (g_pl.layer) { g_pl.layer.Visibility(wux::Visibility::Collapsed); Log(L"[s3c] hidden layer"); } else Log(L"[s3c] no layer"); } catch (...) {}
        return;
    }
    if (cmd == "show") {
        // show <tag[,tag2...]> <nApps>
        std::vector<std::wstring> tags;
        if (tk.size() > 1 && tk[1] != "-") {
            std::string cur;
            for (char c : tk[1]) { if (c == ',') { if (!cur.empty()) tags.push_back(U82W(cur)); cur.clear(); } else cur.push_back(c); }
            if (!cur.empty()) tags.push_back(U82W(cur));
        }
        int nApps = tk.size() > 2 ? atoi(tk[2].c_str()) : 0;
        S3cShow(tags, nApps);
        return;
    }
    if (cmd == "restore") {
        if (!g_s3c.grid) S3cFindGrid();
        if (g_s3c.grid && g_s3c.origSource) {
            try { g_s3c.grid.ItemsSource(g_s3c.origSource); Log(L"[s3c] restore: grid.ItemsSource restored"); } catch (...) { Log(L"[s3c] restore: exception"); }
        } else Log(L"[s3c] restore: no grid/origSource");
        g_s3c.swapped = false;
        return;
    }
    if (cmd == "snap") {
        std::wstring tag = tk.size() > 1 ? U82W(tk[1]) : L"snap";
        S3cDumpGridVisual(tag.c_str());
        return;
    }
    if (cmd == "snapdelay") {
        std::wstring tag = tk.size() > 1 ? U82W(tk[1]) : L"snap";
        int ms = tk.size() > 2 ? atoi(tk[2].c_str()) : 1200;
        if (ms < 100) ms = 100; if (ms > 15000) ms = 15000;
        g_s3c.snapTag = tag; g_s3c.snapDueMs = GetTickCount64() + (uint64_t)ms;
        Log(L"[s3c] snapdelay %ls %dms", tag.c_str(), ms);
        return;
    }
    if (cmd == "find") {
        std::wstring sub = tk.size() > 1 ? U82W(tk[1]) : L"FolderModal";
        S3cFindClass(L"find", sub);
        return;
    }
    if (cmd == "logstate") {
        Log(L"[s3c] state armed=%d suites=%d apps=%d swapped=%d grid=%p origSource=%p", armed ? 1 : 0, (int)g_s3c.suites.size(), (int)g_s3c.apps.size(), g_s3c.swapped ? 1 : 0, g_s3c.grid ? winrt::get_abi(g_s3c.grid) : nullptr, winrt::get_abi(g_s3c.origSource));
        return;
    }
    Log(L"[s3c] unknown command '%ls'", U82W(cmd).c_str());
}

static void S3cWriteCmdZero() {
    std::wstring p = std::wstring(kS3cRuntimeDir) + L"cmd.txt";
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) { const char* z = "seq:0\n"; DWORD w = 0; WriteFile(h, z, (DWORD)strlen(z), &w, nullptr); CloseHandle(h); }
}
static void S3cAsyncCycleStep(uint64_t now) {
    if (!g_s3c.asyncCycles) return;
    if (now < g_s3c.asyncNextMs) return;
    if (g_s3c.asyncPhase == 1) {
        void* abi = g_s3c.asyncHold ? winrt::get_abi(g_s3c.asyncHold) : nullptr;
        Log(L"[s3c] cycles_async release %d/%d ptr=%p", g_s3c.asyncDone, g_s3c.asyncTotal, abi);
        g_s3c.asyncHold = nullptr;
        g_s3c.asyncPhase = 0;
        g_s3c.asyncDone++;
        if (g_s3c.asyncDone >= g_s3c.asyncTotal) {
            g_s3c.asyncCycles = false;
            Log(L"[s3c] cycles_async done n=%d ok=%d fail=%d", g_s3c.asyncTotal, g_s3c.asyncDone - g_s3c.asyncFail, g_s3c.asyncFail);
            return;
        }
        g_s3c.asyncNextMs = now + g_s3c.asyncDelayMs;
        return;
    }
    if (g_s3c.asyncDone + g_s3c.asyncFail >= g_s3c.asyncTotal) { g_s3c.asyncCycles = false; Log(L"[s3c] cycles_async done n=%d ok=%d fail=%d", g_s3c.asyncTotal, g_s3c.asyncDone, g_s3c.asyncFail); return; }
    int32_t hr = -1;
    wf::IInspectable s = S3cCreateSuiteImpl(L"w11cat Spike 3C Async Suite", L"w11cat_s3c_async", &hr);
    if (!s) { g_s3c.asyncFail++; Log(L"[s3c] cycles_async create %d/%d FAIL hr=0x%08X", g_s3c.asyncDone + g_s3c.asyncFail, g_s3c.asyncTotal, (unsigned)hr); g_s3c.asyncNextMs = now + g_s3c.asyncDelayMs; return; }
    void* abi = winrt::get_abi(s);
    void* qiItem = S3cQi(abi, kS3cIidItem); if (qiItem) S3cRel(qiItem);
    void* qiExp = S3cQi(abi, kS3cIidExpandable); if (qiExp) S3cRel(qiExp);
    Log(L"[s3c] cycles_async create %d/%d OK ptr=%p (hold %llums before release)", g_s3c.asyncDone + 1, g_s3c.asyncTotal, abi, (unsigned long long)g_s3c.asyncDelayMs);
    g_s3c.asyncHold = s;
    g_s3c.asyncPhase = 1;
    g_s3c.asyncNextMs = now + g_s3c.asyncDelayMs;
}
static void Spike3cTick() {
    if (!Spike3cArmed()) return;
    // wait until native AllAppsViewModel global is ready and a short settle delay elapsed after injection
    static uint64_t s_firstArmedMs = 0;
    uint64_t nowMs = GetTickCount64();
    if (!s_firstArmedMs) s_firstArmedMs = nowMs;
    if (nowMs - s_firstArmedMs < 1500) return;
    if (!ReadGlobalPtr(RVA_GLOBAL_ALLAPPS)) return;
    if (g_s3c.asyncCycles) { try { S3cAsyncCycleStep(nowMs); } catch (...) { Log(L"[s3c] cycles_async step exception"); g_s3c.asyncCycles = false; } return; }
    std::string raw;
    if (!S3cReadFileRel(L"cmd.txt", raw)) return;
    auto lines = S3cSplitLines(raw);
    if (lines.empty()) return;
    uint64_t seq = 0;
    size_t start = 0;
    if (lines[0].rfind("seq:", 0) == 0) { seq = _strtoui64(lines[0].c_str() + 4, nullptr, 10); start = 1; }
    if (seq == 0) return;
    if (seq != g_s3c.lastSeq) {
        g_s3c.lastSeq = seq;
        Log(L"[s3c] ==== cmd seq=%llu lines=%d ====", (unsigned long long)seq, (int)(lines.size() - start));
        for (size_t i = start; i < lines.size(); i++) {
            auto tk = S3cTokenize(lines[i]);
            if (tk.empty()) continue;
            std::wstring wline = U82W(lines[i]);
            Log(L"[s3c] >> %ls", wline.c_str());
            try { S3cExecCommand(tk); } catch (hresult_error const& e) { Log(L"[s3c] EXEC hresult 0x%08X line='%ls'", (unsigned)e.code().value, wline.c_str()); }
            catch (...) { Log(L"[s3c] EXEC unknown exception line='%ls'", wline.c_str()); }
        }
        Log(L"[s3c] ==== done seq=%llu ====", (unsigned long long)seq);
        S3cWriteCmdZero();
    }
    if (g_s3c.snapDueMs && GetTickCount64() >= g_s3c.snapDueMs) {
        g_s3c.snapDueMs = 0;
        Log(L"[s3c] snapdue %ls", g_s3c.snapTag.c_str());
        try { S3cDumpGridVisual(g_s3c.snapTag.c_str()); } catch (...) { Log(L"[s3c] snapdue exception"); }
    }
}



// ================= [FIX3C] 集成层：原生 Suite 子分类卡片 + 分层视图 + 对象身份 =================
// 仅存在于隔离构建副本（1.1.0-dev.7.2C-fix-rN），不修改生产分支。
// 设计要点：
//  1) 一个分类 key ↔ 一个 Suite 对象（canonical IUnknown 身份 + generation）；无“默认第一个分类”回退。
//  2) 任意层视图 ItemsSource = [直属子分类 Suite ..., 直属普通应用原生 AllAppsTileViewModel ...]。
//     普通应用绝不包装成 SuiteTile 再显示；只有分类本身才是 Suite（四宫格卡片）。
//  3) Suite.Apps 只承担四宫格预览（SuiteTile 包装的直属/后代应用图标），不承担导航。
//  4) 导航统一走 PanelNav（rootKey/stack/gen）；进入/返回经由 PostUi 延迟改 ItemsSource，避免点击重入。
static std::wstring Fix3cJoin(std::vector<std::wstring> const& v, wchar_t sep = L',') {
    std::wstring s;
    for (size_t i = 0; i < v.size(); i++) { if (i) s += sep; s += v[i]; }
    return s;
}

struct Fix3cSuiteRec {
    std::wstring key;
    uint64_t gen = 0;
    wf::IInspectable suite;   // 持有默认接口（IAllAppsSuiteViewModel）引用
    void* unk = nullptr;      // canonical IUnknown 指针值（仅身份，不持有引用）
    std::wstring display;
    uint32_t preview = 0;
};
struct Fix3cState {
    uint64_t gen = 0;
    std::wstring viewKey;
    bool dirty = true;
    std::map<std::wstring, Fix3cSuiteRec> suites;
    std::map<void*, std::wstring> byUnk;
    std::vector<Fix3cSuiteRec> pendingRelease;
    std::vector<wf::IInspectable> pendingViews;
    uint64_t releaseAtMs = 0;
    wf::IInspectable viewGroup;
    wf::IInspectable viewVec;
    void* viewVecAbi = nullptr;
    int viewSeq = 0;
    wuxc::Panel headerPanel{nullptr};
    wuxc::Button nativeBack{nullptr};
    wuxc::Button backBtn{nullptr};
    bool backInjected = false;
};
static Fix3cState g_fix;

static std::wstring Fix3cKeyByUnkStr(void* unk) {
    if (!unk) return L"";
    auto it = g_fix.byUnk.find(unk);
    return it == g_fix.byUnk.end() ? std::wstring() : it->second;
}

static void Fix3cClearAll() {
    g_fix = Fix3cState{};
}

static void Fix3cTickPendingRelease() {
    if (!g_fix.releaseAtMs) return;
    if (GetTickCount64() < g_fix.releaseAtMs) return;
    g_fix.releaseAtMs = 0;
    size_t ns = g_fix.pendingRelease.size(), nv = g_fix.pendingViews.size();
    if (ns || nv) Log(L"[fix.release] deferred release suites=%d views=%d", (int)ns, (int)nv);
    g_fix.pendingRelease.clear();
    g_fix.pendingViews.clear();
}

// 预览图标来源：该分类直属应用在前，不足 4 个再从后代分类补齐（仅用于四宫格预览，不产生递归 Suite 项目）
static void Fix3cCollectAppsLocked(std::wstring const& key, std::vector<AppId>& out, int depth) {
    if ((int)out.size() >= 4 || depth > 16) return;
    for (AppId id : DesiredAppIdsForLocked(key)) {
        if ((int)out.size() >= 4) return;
        if (std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
    }
    for (auto const& ck : ChildKeysOf(g_cfg, key)) Fix3cCollectAppsLocked(ck, out, depth + 1);
}

// 调用方需持有 g_cfgMu。判定该分类子树内是否存在可预览的真实应用（有存活原生 Tile VM）。
static bool Fix3cSubtreeHasPreviewLocked(std::wstring const& key, int depth) {
    if (depth > 16) return false;
    for (AppId id : DesiredAppIdsForLocked(key)) if (VmForAppIdLocked(id)) return true;
    for (auto const& ck : ChildKeysOf(g_cfg, key)) if (Fix3cSubtreeHasPreviewLocked(ck, depth + 1)) return true;
    return false;
}

static bool Fix3cMakeSuite(std::wstring const& key, uint64_t gen, std::wstring const& display, Fix3cSuiteRec& rec) {
    int32_t hr = -1;
    wf::IInspectable suite = S3cCreateSuiteImpl(display.c_str(), key.c_str(), &hr);
    if (!suite) { Log(L"[fix.identity] create FAIL key=%ls display='%ls' hr=0x%08X", key.c_str(), display.c_str(), (unsigned)hr); return false; }
    void* suiteAbi = winrt::get_abi(suite);
    void* unk = Fix3cCanonicalUnk(suiteAbi);
    std::vector<AppId> papps;
    { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); Fix3cCollectAppsLocked(key, papps, 0); }
    void* appsVec = nullptr;
    void** svt = *(void***)suiteAbi;
    int32_t hrA = svt[6] ? ((int32_t(__stdcall*)(void*, void**))svt[6])(suiteAbi, &appsVec) : -1;
    uint32_t added = 0;
    if (hrA == 0 && appsVec) {
        std::wstring dumpFac;
        void* tfac = S3cGetActFactory(L"StartMenu.AllAppsSuiteTileViewModel", kS3cIidSuiteTileFactory, 0x0FC1A0u, dumpFac);
        for (AppId id : papps) {
            wf::IInspectable vm{nullptr};
            { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); vm = VmForAppIdLocked(id); }
            if (!vm) continue;
            void* tileDef = S3cQi(winrt::get_abi(vm), kS3cIidTileDefault);
            if (!tileDef) continue;
            if (!tfac) { S3cRel(tileDef); break; }
            void** tvt = *(void***)tfac;
            void* wrap = nullptr;
            int32_t hrW = ((S3cCreateSuiteTileFn)tvt[6])(tfac, tileDef, &wrap);
            S3cRel(tileDef);
            if (hrW != 0 || !wrap) { Log(L"[fix.identity] SuiteTile wrap FAIL key=%ls hr=0x%08X", key.c_str(), (unsigned)hrW); continue; }
            void* item = S3cQi(wrap, kS3cIidItem);
            if (item) { int32_t hrAp = S3cVecAppend(appsVec, item); if (hrAp == 0) added++; else Log(L"[fix.identity] suite preview Append FAIL key=%ls hr=0x%08X", key.c_str(), (unsigned)hrAp); S3cRel(item); }
            S3cRel(wrap);
        }
        if (tfac) S3cRel(tfac);
        S3cRel(appsVec);
    }
    rec.key = key; rec.gen = gen; rec.suite = suite; rec.unk = unk; rec.display = display; rec.preview = added;
    Log(L"[fix.identity] key=%ls gen=%llu display='%ls' sort='%ls' suite_default=%p unk=%p apps_vec=%p preview=%u",
        key.c_str(), (unsigned long long)gen, display.c_str(), key.c_str(), suiteAbi, unk, appsVec, (unsigned)added);
    // 节点存在性与预览能力解耦：即使 preview==0 也返回成功，由调用方决定渲染策略，
    // 绝不在创建阶段把分类节点当作不存在（旧实现此处 return false 导致空/无预览子分类整体消失）。
    return true;
}

static void Fix3cBuildView(std::wstring const& cur) {
    uint64_t gen = ++g_fix.gen;
    std::vector<std::pair<std::wstring, std::wstring>> children;
    std::vector<AppId> appIds;
    std::vector<std::wstring> appNames;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        for (auto const& ck : ChildKeysOf(g_cfg, cur)) children.emplace_back(ck, DisplayNameForGroup(g_cfg, ck, ck));
        appIds = DesiredAppIdsForLocked(cur);
        for (AppId id : appIds) { auto const* e = g_appRegistry.FindById(id); appNames.push_back(e ? e->name : L"?"); }
    }
    std::wstring gname = L"w11cat-fixview-" + std::to_wstring(++g_fix.viewSeq) + L"-" + cur;
    wf::IInspectable outer = CreateGroup(gname, std::vector<AppId>{});
    if (!outer) { Log(L"[fix.items] ERROR CreateGroup failed key=%ls", cur.c_str()); return; }
    void* vecRaw = nullptr;
    if (!g_getApps || g_getApps(winrt::get_abi(outer), &vecRaw) != 0 || !vecRaw) {
        Log(L"[fix.items] ERROR get_Apps failed key=%ls", cur.c_str());
        g_fix.pendingViews.push_back(outer);
        g_fix.releaseAtMs = GetTickCount64() + 1500;
        return;
    }
    wf::IInspectable vecInsp{nullptr};
    winrt::attach_abi(vecInsp, vecRaw);
    void* vecAbi = winrt::get_abi(vecInsp);
    std::map<std::wstring, Fix3cSuiteRec> newSuites;
    std::map<void*, std::wstring> newByUnk;
    std::vector<std::wstring> suiteKeys, nativeApps;
    std::vector<std::wstring> emptyKids;
    for (auto const& ch : children) {
        Fix3cSuiteRec rec;
        if (!Fix3cMakeSuite(ch.first, gen, ch.second, rec)) {
            Log(L"[fix.items] ERROR create suite FAIL key=%ls (node kept in CategoryModel)", ch.first.c_str());
            continue;
        }
        if (rec.preview == 0) {
            // 分类节点保留在配置与 CategoryModel 中；但原生 Suite 模板在 Apps 为空时高度为 0
            // （实测 96x2；作为首项会把整个网格行高压到 2px，非首项是空白不可见单元格），
            // 因此不能作为可见卡片注入 ItemsSource；改由父分类右键菜单「子分类」列出并可进入。
            Log(L"[fix.items] child key=%ls display='%ls' preview=0: node kept in model (suite=%p); native empty Suite unrenderable -> not in grid, reachable via parent menu",
                ch.first.c_str(), ch.second.c_str(), winrt::get_abi(rec.suite));
            g_fix.pendingRelease.push_back(rec);
            g_fix.releaseAtMs = GetTickCount64() + 1500;
            emptyKids.push_back(ch.first);
            continue;
        }
        void* item = S3cQi(winrt::get_abi(rec.suite), kS3cIidItem);
        int32_t hr = item ? S3cVecAppend(vecAbi, item) : -1;
        if (item) S3cRel(item);
        if (hr != 0) {
            Log(L"[fix.items] ERROR append suite FAIL key=%ls hr=0x%08X (node kept in CategoryModel)", ch.first.c_str(), (unsigned)hr);
            g_fix.pendingRelease.push_back(rec);
            g_fix.releaseAtMs = GetTickCount64() + 1500;
            continue;
        }
        newByUnk[rec.unk] = ch.first;
        newSuites[ch.first] = rec;
        suiteKeys.push_back(ch.first);
    }
    for (size_t i = 0; i < appIds.size(); i++) {
        wf::IInspectable vm{nullptr};
        { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); vm = VmForAppIdLocked(appIds[i]); }
        if (!vm) { Log(L"[fix.items] WARN app '%ls' has no live VM -> skipped", appNames[i].c_str()); continue; }
        int32_t hr = S3cVecAppend(vecAbi, winrt::get_abi(vm));
        if (hr == 0) nativeApps.push_back(appNames[i]);
        else Log(L"[fix.items] WARN append native tile '%ls' hr=0x%08X", appNames[i].c_str(), (unsigned)hr);
    }
    uint32_t total = 0;
    S3cVecSize(vecAbi, &total);
    // 统一构建入口诊断：所有层级（根 / 子 / 孙 / 空）都经由 Fix3cBuildView -> Fix3cMakeSuite 同一路径构建，
    // 这里输出本次构建的输入（父级、层级深度、直属子分类、直属应用）与输出计数。
    {
        int level = 0;
        std::wstring parentKey;
        { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); parentKey = ParentKeyOf(g_cfg, cur); for (auto k = cur; !k.empty() && level < 64; level++) k = ParentKeyOf(g_cfg, k); }
        Log(L"[fix.build] key=%ls parent=%ls level=%d children=%d direct_apps=%d suite_built=%d native_tiles=%d empty_children=%d",
            cur.c_str(), parentKey.c_str(), level, (int)children.size(), (int)appIds.size(),
            (int)suiteKeys.size(), (int)nativeApps.size(), (int)emptyKids.size());
    }
    Log(L"[fix.items] current_key=%ls gen=%llu item_count=%u suite_count=%d native_tile_count=%d empty_child_count=%d suites=[%ls] native_apps=[%ls] empty_children=[%ls] vec=%p",
        cur.c_str(), (unsigned long long)gen, (unsigned)total, (int)suiteKeys.size(), (int)nativeApps.size(), (int)emptyKids.size(),
        Fix3cJoin(suiteKeys).c_str(), Fix3cJoin(nativeApps).c_str(), Fix3cJoin(emptyKids).c_str(), vecAbi);
    // 旧视图（Suites / 外层向量）延迟释放：Suite 构造后的 InitializeComponent 经 UI 队列异步执行，
    // 必须在释放前至少经历一个 UI tick（Spike-3C L01 根因），这里统一延后 1.5s。
    for (auto& kv : g_fix.suites) g_fix.pendingRelease.push_back(kv.second);
    if (g_fix.viewGroup) g_fix.pendingViews.push_back(g_fix.viewGroup);
    if (g_fix.viewVec) g_fix.pendingViews.push_back(g_fix.viewVec);
    g_fix.releaseAtMs = GetTickCount64() + 1500;
    g_fix.suites.swap(newSuites);
    g_fix.byUnk.swap(newByUnk);
    g_fix.viewGroup = outer;
    g_fix.viewVec = vecInsp;
    g_fix.viewVecAbi = vecAbi;
    g_fix.viewKey = cur;
    g_fix.dirty = false;
}

static bool Fix3cEnsureTitle() {
    if (g_pl.title) return true;
    if (!g_pl.host) return false;
    try {
        // 只在当前面板自己的 UniversalTileContainer 子树内查找标题 TextBlock（避免误抓外层开始菜单标题栏），
        // 定位方式：找到网格外的原生返回 Button，其父 Panel 中的第一个 TextBlock 即标题。
        wux::DependencyObject utc{nullptr};
        try { utc = wuxm::VisualTreeHelper::GetParent(g_pl.host); } catch (...) {}
        for (int i = 0; i < 12 && utc && ClassOfObj(utc) != L"StartMenu.UniversalTileContainer"; i++) {
            try { utc = wuxm::VisualTreeHelper::GetParent(utc); } catch (...) { utc = nullptr; }
        }
        if (!utc) { Log(L"[fix.header] title anchor NOT found: no UniversalTileContainer ancestor"); return false; }
        void* gvUnk = g_pl.grid ? Fix3cCanonicalUnk(winrt::get_abi(g_pl.grid)) : nullptr;
        auto insideGrid = [&](wux::DependencyObject node) -> bool {
            if (!gvUnk) return false;
            wux::DependencyObject c = node;
            for (int k = 0; k < 40 && c; k++) {
                void* u = Fix3cCanonicalUnk(winrt::get_abi(c));
                bool eq = false;
                if (u) { eq = (u == gvUnk); Fix3cRelAbi(u); }
                if (eq) return true;
                try { c = wuxm::VisualTreeHelper::GetParent(c); } catch (...) { c = nullptr; }
            }
            return false;
        };
        struct N { wux::DependencyObject n; int d; };
        std::vector<N> st;
        st.push_back({utc, 0});
        int vis = 0;
        while (!st.empty() && vis < 500) {
            N f = st.back(); st.pop_back(); vis++;
            if (insideGrid(f.n)) continue;
            auto b = f.n.try_as<wuxc::Button>();
            if (b) {
                wux::DependencyObject par{nullptr};
                try { par = wuxm::VisualTreeHelper::GetParent(b); } catch (...) {}
                if (par) {
                    auto pnl = par.try_as<wuxc::Panel>();
                    if (pnl) {
                        auto kids = pnl.Children();
                        for (uint32_t i = 0; i < kids.Size(); i++) {
                            if (auto tb = kids.GetAt(i).try_as<wuxc::TextBlock>()) {
                                g_pl.title = tb;
                                Log(L"[fix.header] title anchor resolved in UTC: headerPanel=%ls children=%u titleIdx=%u", ClassOfObj(par).c_str(), (unsigned)kids.Size(), (unsigned)i);
                                return true;
                            }
                        }
                    }
                }
            }
            if (f.d < 8) {
                int c = 0; try { c = wuxm::VisualTreeHelper::GetChildrenCount(f.n); } catch (...) { c = 0; }
                for (int i = c - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(f.n, i); if (ch) st.push_back({ch, f.d + 1}); } catch (...) {} }
            }
        }
        Log(L"[fix.header] title anchor NOT found inside UTC (visited=%d)", vis);
    } catch (...) { LogUnknownException(__LINE__); }
    return false;
}

static void Fix3cUpdateHeader(bool canBack, std::wstring const& title) {
    if (!g_pl.title) Fix3cEnsureTitle();
    if (g_pl.title) { try { g_pl.title.Text(title); } catch (...) { LogUnknownException(__LINE__); } }
    if (!g_fix.backInjected && g_pl.title) {
        try {
            wux::DependencyObject par{nullptr};
            par = wuxm::VisualTreeHelper::GetParent(g_pl.title);
            wuxc::Panel panel{nullptr};
            for (int lvl = 0; lvl < 3 && par && !panel; lvl++) {
                panel = par.try_as<wuxc::Panel>();
                if (!panel) { try { par = wuxm::VisualTreeHelper::GetParent(par); } catch (...) { par = nullptr; } }
            }
            if (panel) {
                auto kids = panel.Children();
                uint32_t n = kids.Size();
                int titleIdx = -1;
                std::wstring dump;
                for (uint32_t i = 0; i < n; i++) {
                    auto k = kids.GetAt(i);
                    std::wstring c = ClassOfObj(k);
                    if (!dump.empty()) dump += L" | ";
                    dump += c;
                    if (titleIdx < 0) {
                        auto tb = k.try_as<wuxc::TextBlock>();
                        if (tb && winrt::get_abi(tb) == winrt::get_abi(g_pl.title)) titleIdx = (int)i;
                    }
                    if (auto b = k.try_as<wuxc::Button>()) {
                        if (!g_fix.nativeBack) { g_fix.nativeBack = b; dump += L"(nativeBack)"; }
                    }
                }
                Log(L"[fix.header] panel=%ls children=%u [%ls] titleIdx=%d", ClassOfObj(panel).c_str(), (unsigned)n, dump.c_str(), titleIdx);
                if (titleIdx >= 0) {
                    wuxc::Button back;
                    back.Width(28); back.Height(28);
                    back.Padding(wux::Thickness{0, 0, 0, 0});
                    back.BorderThickness(wux::Thickness{0, 0, 0, 0});
                    back.Background(wuxm::SolidColorBrush(wui::ColorHelper::FromArgb(0, 0, 0, 0)));
                    back.VerticalAlignment(wux::VerticalAlignment::Center);
                    back.Margin(wux::Thickness{0, 0, 6, 0});
                    wuxc::FontIcon fi;
                    fi.FontFamily(wuxm::FontFamily(L"Segoe Fluent Icons"));
                    fi.Glyph(L"\uE72B");
                    fi.FontSize(12);
                    back.Content(fi);
                    back.Visibility(wux::Visibility::Collapsed);
                    back.Click([](wf::IInspectable const&, wux::RoutedEventArgs const&) { Fix3cBack(); });
                    kids.InsertAt((uint32_t)titleIdx, back);
                    g_fix.headerPanel = panel;
                    g_fix.backBtn = back;
                    g_fix.backInjected = true;
                    Log(L"[fix.header] injected back button at idx=%d", titleIdx);
                }
            } else {
                Log(L"[fix.header] no Panel ancestor found for title");
            }
        } catch (hresult_error const& e) { Log(L"[fix.header] hresult 0x%08X", (unsigned)e.code().value); }
        catch (...) { LogUnknownException(__LINE__); }
    }
    try { if (g_fix.backBtn) g_fix.backBtn.Visibility(canBack ? wux::Visibility::Visible : wux::Visibility::Collapsed); } catch (...) { LogUnknownException(__LINE__); }
    try { if (g_fix.nativeBack) g_fix.nativeBack.Visibility(canBack ? wux::Visibility::Collapsed : wux::Visibility::Visible); } catch (...) { LogUnknownException(__LINE__); }
}

static void Fix3cResetUi() {
    try {
        if (g_fix.headerPanel && g_fix.backBtn) {
            auto kids = g_fix.headerPanel.Children();
            void* abi = winrt::get_abi(g_fix.backBtn);
            for (uint32_t i = kids.Size(); i > 0; i--) {
                auto k = kids.GetAt(i - 1);
                auto b = k.try_as<wuxc::Button>();
                if (b && winrt::get_abi(b) == abi) { kids.RemoveAt(i - 1); Log(L"[fix.header] back button removed"); break; }
            }
        }
        if (g_fix.nativeBack) g_fix.nativeBack.Visibility(wux::Visibility::Visible);
    } catch (...) { LogUnknownException(__LINE__); }
    for (auto& kv : g_fix.suites) g_fix.pendingRelease.push_back(kv.second);
    if (g_fix.viewGroup) g_fix.pendingViews.push_back(g_fix.viewGroup);
    if (g_fix.viewVec) g_fix.pendingViews.push_back(g_fix.viewVec);
    if (!g_fix.pendingRelease.empty() || !g_fix.pendingViews.empty()) g_fix.releaseAtMs = GetTickCount64() + 1500;
    Log(L"[fix.view] ui reset viewKey=%ls suites=%d pendingRelease=%d pendingViews=%d", g_fix.viewKey.c_str(), (int)g_fix.suites.size(), (int)g_fix.pendingRelease.size(), (int)g_fix.pendingViews.size());
    g_fix.suites.clear();
    g_fix.byUnk.clear();
    g_fix.viewGroup = nullptr;
    g_fix.viewVec = nullptr;
    g_fix.viewVecAbi = nullptr;
    g_fix.viewKey.clear();
    g_fix.dirty = true;
    g_fix.headerPanel = nullptr;
    g_fix.nativeBack = nullptr;
    g_fix.backBtn = nullptr;
    g_fix.backInjected = false;
}

static bool Fix3cPanelAlive() {
    if (!g_pl.grid || !g_pl.host) return false;
    try {
        if (g_pl.host.Visibility() == wux::Visibility::Collapsed) return false;
    } catch (...) {}
    try {
        if (!g_pl.host.IsLoaded()) return false;
    } catch (...) {}
    try {
        auto content = wux::Window::Current().Content();
        if (!content) return true;
        void* rootAbi = nullptr;
        { auto u = content.try_as<wux::UIElement>(); if (u) rootAbi = winrt::get_abi(u); }
        wux::DependencyObject cur{nullptr};
        cur = wuxm::VisualTreeHelper::GetParent(g_pl.grid);
        for (int i = 0; i < 60 && cur; i++) {
            auto u = cur.try_as<wux::UIElement>();
            if (u && rootAbi && winrt::get_abi(u) == rootAbi) return true;
            wux::DependencyObject par{nullptr};
            try { par = wuxm::VisualTreeHelper::GetParent(cur); } catch (...) {}
            if (!par) return false;
            cur = par;
        }
        return cur != nullptr;
    } catch (...) { return true; }
}

static void Fix3cApplyView() {
    if (g_e3p.nativeMode) {
        // [E3P] 正式模式：不接管 ItemsSource、不重建视图；真实父组 Apps 即面板数据源。
        // 仅记录渲染 key 并修正程序化打开后可能滞留的原生面板标题（E1 实测发现）。
        if (g_pl.attached) {
            std::wstring cur;
            { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); cur = PanelNavCurrent(g_nav); }
            g_pl.renderedKey = cur;
            g_pl.refreshPending = false;
            try { if (g_pl.title && !cur.empty()) g_pl.title.Text(CurrentDisplayNameFor(cur)); } catch (...) {}
        }
        return;
    }
    if (g_pl.attached) {
        if (E1Mode()) {
            // [E1] 实验模式：不接管 ItemsSource，也不重建视图，保留原生面板绑定（验证原生集合接纳）
            std::wstring cur;
            { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); cur = PanelNavCurrent(g_nav); }
            g_pl.renderedKey = cur;
            g_pl.refreshPending = false;
            return;
        }
    }
    if (!g_pl.attached || !g_pl.grid) return;
    std::wstring cur;
    bool canBack = false;
    unsigned long long navGen = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        cur = PanelNavCurrent(g_nav);
        canBack = PanelNavCanGoBack(g_nav);
        navGen = g_nav.gen;
    }
    if (cur.empty()) return;
    if (g_pl.refreshPending) g_fix.dirty = true; // 配置/数据变更（新建/删除/移动分类等）后强制重建当前视图
    if (cur != g_fix.viewKey || g_fix.dirty) {
        Log(L"[fix.view] build key=%ls navGen=%llu prev=%ls dirty=%d", cur.c_str(), navGen, g_fix.viewKey.c_str(), g_fix.dirty ? 1 : 0);
        Fix3cBuildView(cur);
    }
    if (!g_fix.viewVec) { Log(L"[fix.view] ERROR no view vector for key=%ls", cur.c_str()); return; }
    std::wstring title = CurrentDisplayNameFor(cur);
    try {
        auto s = g_pl.grid.ItemsSource();
        bool same = s && winrt::get_abi(s) == g_fix.viewVecAbi;
        if (!same) {
            g_pl.grid.ItemsSource(g_fix.viewVec);
            Log(L"[fix.view] ItemsSource set vec=%p key=%ls", g_fix.viewVecAbi, cur.c_str());
        }
    } catch (hresult_error const& e) {
        Log(L"[fix.view] ItemsSource hresult 0x%08X", (unsigned)e.code().value);
        return;
    }
    Fix3cUpdateHeader(canBack, title);
    g_pl.renderedKey = cur;
    g_pl.refreshPending = false;
    Log(L"[fix.navigate] current_key=%ls nav_gen=%llu title='%ls' canBack=%d suites=%d viewVec=%p",
        cur.c_str(), navGen, title.c_str(), canBack ? 1 : 0, (int)g_fix.suites.size(), g_fix.viewVecAbi);
}

static void Fix3cOpenRoot(std::wstring const& key, wchar_t const* src) {
    if (key.empty()) return;
    bool ok = false, same = false, exists = false;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        exists = PanelCategoryExists(g_cfg, key);
        if (exists) {
            if (g_nav.active && g_nav.rootKey == key && g_nav.stack.size() == 1) same = true;
            else ok = PanelNavStart(g_nav, g_cfg, key);
        }
    }
    if (!exists) { Log(L"[fix.navigate] open rejected: unknown key=%ls src=%ls (no fallback)", key.c_str(), src); return; }
    Log(L"[fix.navigate] open root=%ls src=%ls ok=%d same=%d", key.c_str(), src, ok ? 1 : 0, same ? 1 : 0);
    if (g_pl.attached) {
        if (!Fix3cPanelAlive()) {
            // 旧面板已被原生关闭/替换（例如点击面板外/Esc）：解绑，下一 tick 重新定位锚点
            Log(L"[fix.panel] drop dead attachment before re-open");
            PanelLayerDetachUi();
        } else if (!same) {
            // 原生复用同一个面板控件（host/grid/title 元素不变）：保留绑定与标题元素，只重建当前分类视图
            Log(L"[fix.panel] keep live attachment for new root key=%ls (title=%d)", key.c_str(), g_pl.title ? 1 : 0);
            g_fix.dirty = true;
        }
    }
    PanelLayerRequestRefresh();
}

static void Fix3cOpenFromMenu(std::wstring const& key) {
    if (key.empty()) return;
    bool isChild = false;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        if (g_nav.active) isChild = (ParentKeyOf(g_cfg, key) == PanelNavCurrent(g_nav));
    }
    if (isChild) { Fix3cEnterChild(key, L"menu"); return; }
    Fix3cOpenRoot(key, L"menu");
}

static void Fix3cEnterChild(std::wstring const& key, wchar_t const* src) {
    bool ok = false;
    std::wstring cur;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        cur = PanelNavCurrent(g_nav);
        ok = PanelNavPush(g_nav, g_cfg, key);
        if (!ok) Log(L"[fix.click] enter rejected key=%ls current=%ls (must be direct child; no fallback)", key.c_str(), cur.c_str());
    }
    if (!ok) return;
    Log(L"[fix.navigate] enter source=%ls key=%ls parent=%ls", src, key.c_str(), cur.c_str());
    PostUi([]() { if (Spike3cArmed()) PanelLayerApply(); });
}

static void Fix3cBack() {
    bool ok = false;
    std::wstring now;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        ok = PanelNavBack(g_nav, g_cfg);
        now = PanelNavCurrent(g_nav);
    }
    Log(L"[fix.navigate] back source=backbtn ok=%d now=%ls", ok ? 1 : 0, now.c_str());
    if (!ok) return;
    PostUi([]() { if (Spike3cArmed()) PanelLayerApply(); });
}

static void Fix3cDiagState() {
    std::wstring cur, root;
    bool active = false;
    size_t depth = 0;
    unsigned long long ng = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        cur = PanelNavCurrent(g_nav); root = g_nav.rootKey; active = g_nav.active; depth = g_nav.stack.size(); ng = g_nav.gen;
    }
    std::wstring title;
    try { if (g_pl.title) title = g_pl.title.Text().c_str(); } catch (...) {}
    int backVis = -1, nbVis = -1;
    try { if (g_fix.backBtn) backVis = (int)g_fix.backBtn.Visibility(); } catch (...) {}
    try { if (g_fix.nativeBack) nbVis = (int)g_fix.nativeBack.Visibility(); } catch (...) {}
    Log(L"[fix.diag] nav active=%d root=%ls cur=%ls depth=%u gen=%llu | attached=%d renderedKey=%ls viewKey=%ls fixGen=%llu dirty=%d viewVec=%p grid=%p title='%ls' backInjected=%d backVis=%d nativeBackVis=%d",
        active ? 1 : 0, root.c_str(), cur.c_str(), (unsigned)depth, ng, g_pl.attached ? 1 : 0, g_pl.renderedKey.c_str(), g_fix.viewKey.c_str(),
        (unsigned long long)g_fix.gen, g_fix.dirty ? 1 : 0, g_fix.viewVecAbi, g_pl.grid ? winrt::get_abi(g_pl.grid) : nullptr, title.c_str(),
        g_fix.backInjected ? 1 : 0, backVis, nbVis);
    for (auto& kv : g_fix.suites) {
        Log(L"[fix.diag] suite key=%ls gen=%llu default=%p unk=%p preview=%u display='%ls'",
            kv.first.c_str(), (unsigned long long)kv.second.gen, winrt::get_abi(kv.second.suite), kv.second.unk, (unsigned)kv.second.preview, kv.second.display.c_str());
    }
    Log(L"[fix.diag] byUnk=%d pendingRelease=%d pendingViews=%d", (int)g_fix.byUnk.size(), (int)g_fix.pendingRelease.size(), (int)g_fix.pendingViews.size());
}

static void Fix3cTreeDump() {
    try {
        if (g_pl.title) {
            wux::DependencyObject cur = g_pl.title.try_as<wux::DependencyObject>();
            for (int i = 0; i < 5 && cur; i++) {
                Log(L"[fix.tree] title ancestor[%d]=%ls", i, ClassOfObj(cur).c_str());
                try { cur = wuxm::VisualTreeHelper::GetParent(cur); } catch (...) { cur = nullptr; }
            }
        } else Log(L"[fix.tree] no title recorded");
        if (g_pl.host) {
            struct N { wux::DependencyObject n; int d; };
            std::vector<N> st;
            st.push_back({g_pl.host.try_as<wux::DependencyObject>(), 0});
            int cnt = 0;
            while (!st.empty() && cnt < 220) {
                N f = st.back(); st.pop_back(); cnt++;
                std::wstring cls = ClassOfObj(f.n);
                std::wstring extra;
                if (auto tb = f.n.try_as<wuxc::TextBlock>()) { try { std::wstring t = tb.Text().c_str(); if (!t.empty()) extra = L" text='" + t + L"'"; } catch (...) {} }
                if (auto b = f.n.try_as<wuxc::Button>()) { extra += L" Button"; try { extra += L" vis=" + std::to_wstring((int)b.Visibility()); } catch (...) {} }
                if (f.d <= 4) Log(L"[fix.tree] d=%d %ls%ls", f.d, cls.c_str(), extra.c_str());
                if (f.d < 6) {
                    int c = 0;
                    try { c = wuxm::VisualTreeHelper::GetChildrenCount(f.n); } catch (...) {}
                    for (int i = c - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(f.n, i); if (ch) st.push_back({ch, f.d + 1}); } catch (...) {} }
                }
            }
            Log(L"[fix.tree] visited=%d", cnt);
        } else Log(L"[fix.tree] no host recorded");
    } catch (...) { LogUnknownException(__LINE__); }
}

static void SpikeDumpInfo() {
    if (g_s2.infoLogged || !g_pl.grid) return;
    g_s2.infoLogged = true;
    Spike3ProbeFactories();
    Spike3DumpSourceItems();
    Spike3ScanGroupsForSuites();
    try {
        bool hasTpl = false, hasSel = false;
        try { hasTpl = g_pl.grid.ItemTemplate() != nullptr; } catch (...) {}
        try { hasSel = g_pl.grid.ItemTemplateSelector() != nullptr; } catch (...) {}
        std::wstring srcCls = L"-"; uint32_t srcN = 0;
        try {
            auto s = g_pl.grid.ItemsSource();
            if (s) { srcCls = ClassOfObj(s); auto v = s.try_as<wfc::IVector<wf::IInspectable>>(); if (v) srcN = v.Size(); }
        } catch (...) {}
        double gw = 0, gh = 0;
        try { auto gfe = g_pl.grid.try_as<wux::FrameworkElement>(); if (gfe) { gw = gfe.ActualWidth(); gh = gfe.ActualHeight(); } } catch (...) {}
        Log(L"[spike2] grid class=%ls tpl=%d selectorPresent=%d srcClass=%ls srcN=%u gridSize=%.0fx%.0f",
            ClassOfObj(g_pl.grid).c_str(), hasTpl ? 1 : 0, hasSel ? 1 : 0, srcCls.c_str(), srcN, gw, gh);
        wux::DependencyObject wrap = SpikeFindWrap(g_pl.grid.try_as<wux::DependencyObject>());
        g_s2.wrap = wrap;
        if (!wrap) { Log(L"[spike2] ItemsWrapGrid NOT found under panel grid"); return; }
        Log(L"[spike2] wrap class=%ls", ClassOfObj(wrap).c_str());
        auto panel = wrap.try_as<wuxc::Panel>();
        if (panel) {
            auto kids = panel.Children();
            Log(L"[spike2] wrap children=%u", kids.Size());
            for (uint32_t i = 0; i < kids.Size() && i < 4; i++) {
                auto k = kids.GetAt(i);
                if (!k) continue;
                double w = 0, h = 0, ml = 0, mt = 0;
                try { auto fe = k.try_as<wux::FrameworkElement>(); if (fe) { w = fe.ActualWidth(); h = fe.ActualHeight(); auto m = fe.Margin(); ml = m.Left; mt = m.Top; } } catch (...) {}
                Log(L"[spike2] child[%u] class=%ls size=%.0fx%.0f margin=%.0f,%.0f", i, ClassOfObj(k).c_str(), w, h, ml, mt);
                if (i == 0 && w > 40 && h > 40) { g_s2.cellW = w; g_s2.cellH = h; }
            }
        }
        try {
            auto iwg = wrap.try_as<wuxc::ItemsWrapGrid>();
            if (iwg) {
                Log(L"[spike2] ItemsWrapGrid ItemWidth=%.0f ItemHeight=%.0f Orientation=%d",
                    iwg.ItemWidth(), iwg.ItemHeight(), (int)iwg.Orientation());
            }
        } catch (...) {}
        if (g_s2.cellW <= 0) { g_s2.cellW = (gw > 60 && gw < 900) ? 96.0 : 96.0; }
        if (g_s2.cellH <= 0) { g_s2.cellH = 112.0; }
        Log(L"[spike2] chosen cellW=%.0f cellH=%.0f", g_s2.cellW, g_s2.cellH);
    } catch (...) { LogUnknownException(__LINE__); }
}
static void SpikeInjectCells(std::wstring const& cur) {
    if (!g_s2.wrap || cur.empty()) return;
    SpikeClearCells();
    if (!g_s2.wrap) return;
    std::vector<std::tuple<std::wstring, std::wstring, std::vector<std::wstring>>> items;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        for (auto const& ck : ChildKeysOf(g_cfg, cur)) {
            std::wstring nm = CurrentDisplayNameFor(ck);
            std::vector<std::wstring> icons;
            for (AppId id : DesiredAppIdsForLocked(ck)) {
                if (icons.size() >= 4) break;
                auto const* e = g_appRegistry.FindById(id);
                if (e && e->present && !e->name.empty()) icons.push_back(e->name);
            }
            items.emplace_back(ck, nm, icons);
        }
    }
    auto panel = g_s2.wrap.try_as<wuxc::Panel>();
    if (!panel) return;
    auto kids = panel.Children();
    uint32_t before = kids.Size();
    double gap = 8.0;
    for (size_t i = 0; i < items.size(); i++) {
        auto cell = MakeSpikeCell(std::get<0>(items[i]), std::get<1>(items[i]), std::get<2>(items[i]), g_s2.cellW, g_s2.cellH, gap);
        try {
            wuxc::GridViewItem gvi;
            gvi.Content(cell);
            gvi.HorizontalContentAlignment(wux::HorizontalAlignment::Center);
            gvi.VerticalContentAlignment(wux::VerticalAlignment::Center);
            gvi.Width(g_s2.cellW);
            gvi.Height(g_s2.cellH);
            kids.Append(gvi);
            uint32_t lastIdx = kids.Size() - 1;
            if ((uint32_t)i != lastIdx) kids.Move(lastIdx, (uint32_t)i);
            g_s2.injected.push_back(gvi);
        } catch (hresult_error const& e) { Log(L"[spike2] insert hresult 0x%08X idx=%u", (unsigned)e.code().value, (unsigned)i); }
    }
    Log(L"[spike2] injected=%d wrap=%u->%u cur=%ls", (int)items.size(), before, kids.Size(), cur.c_str());
}
static void SpikeDiagOnce() {
    static int n = 0;
    if (n >= 0 && n < 4 && g_s2.wrap) {
        n++;
        if (n == 4) {
            try {
                auto panel = g_s2.wrap.try_as<wuxc::Panel>();
                auto kids = panel.Children();
                Log(L"[spike2] diag children=%u", kids.Size());
                for (uint32_t i = 0; i < kids.Size() && i < 8; i++) {
                    auto k = kids.GetAt(i);
                    if (!k) continue;
                    double w = 0, h = 0; int vis = -1; int op = -1;
                    try { auto fe = k.try_as<wux::FrameworkElement>(); if (fe) { w = fe.ActualWidth(); h = fe.ActualHeight(); vis = (int)fe.Visibility(); } } catch (...) {}
                    Log(L"[spike2] diag[%u] class=%ls actual=%.0fx%.0f vis=%d", i, ClassOfObj(k).c_str(), w, h, vis);
                }
            } catch (...) { LogUnknownException(__LINE__); }
        }
    }
}
static void SpikeEnsureCells() {
    SpikeDiagOnce();
    if (!g_s2.wrap || g_s2.injected.empty()) return;
    auto panel = g_s2.wrap.try_as<wuxc::Panel>();
    if (!panel) return;
    auto kids = panel.Children();
    int present = 0;
    for (uint32_t i = 0; i < kids.Size(); i++) {
        try {
            auto k = kids.GetAt(i);
            if (!k) continue;
            void* ka = winrt::get_abi(k);
            for (auto const& el : g_s2.injected) if (winrt::get_abi(el) == ka) { present++; break; }
        } catch (...) {}
    }
    if (present == (int)g_s2.injected.size()) return;
    std::wstring cur;
    { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); cur = PanelNavCurrent(g_nav); }
    Log(L"[spike2] cells lost present=%d expect=%d -> reinject cur=%ls", present, (int)g_s2.injected.size(), cur.c_str());
    SpikeInjectCells(cur);
}

// ================= [E1] 阶段 7.2-E 实验：真实父分类 AllAppsGroupViewModel.Apps 直接接纳 Suite =================
// 仅存在于隔离构建副本（1.1.0-dev.7.2C-e1-rN），不改生产分支。
// 目的：不切换 GridView.ItemsSource，把真实 AllAppsSuiteViewModel 直接插入真实父分类的 Apps 向量，
//       验证原生网格/模板选择器/点击/刷新是否把它当正式项目处理。
struct E1State {
    bool mode = false;
    std::wstring key;
    wf::IInspectable group;
    void* groupAbi = nullptr;
    wf::IInspectable appsVec;
    void* appsVecAbi = nullptr;
    wf::IInspectable suiteB;
    wf::IInspectable suiteD;
    std::vector<void*> injectedUnks; // 本轮注入到真实父组 Apps 的 Suite canonical 身份（仅值，不持有引用）
    std::vector<wf::IInspectable> deferred;
    uint64_t deferredAt = 0;
    bool injected = false;
};
static E1State g_e1;
static bool E1Mode() { return g_e1.mode; }

static void E1TickDeferred() {
    if (!g_e1.deferredAt) return;
    if (GetTickCount64() < g_e1.deferredAt) return;
    g_e1.deferredAt = 0;
    size_t n = g_e1.deferred.size();
    if (n) Log(L"[e1] deferred release count=%d", (int)n);
    g_e1.deferred.clear();
}

static bool E1SameObj(wf::IInspectable const& a, wf::IInspectable const& b) {
    if (!a || !b) return false;
    void* ua = Fix3cCanonicalUnk(winrt::get_abi(a));
    void* ub = Fix3cCanonicalUnk(winrt::get_abi(b));
    bool eq = ua && ub && ua == ub;
    if (ua) Fix3cRelAbi(ua);
    if (ub) Fix3cRelAbi(ub);
    return eq;
}

static std::wstring E1VecElemDesc(wf::IInspectable const& it) {
    if (!it) return L"<null>";
    std::wstring cls = ClassOfObj(it);
    std::wstring name;
    try { name = GetAppNameByClass(winrt::get_abi(it), cls); } catch (...) {}
    std::wstring extra;
    if (cls == L"StartMenu.AllAppsGroupViewModel") {
        try { extra = L" groupKey=" + KeyFromGroupVmAbi(winrt::get_abi(it)); } catch (...) {}
    }
    wchar_t buf[64];
    swprintf(buf, 64, L"abi=%p", winrt::get_abi(it));
    std::wstring s = buf;
    s += L" class=" + cls;
    if (!name.empty()) s += L" name='" + name + L"'";
    s += extra;
    return s;
}

static void E1DumpVector(wchar_t const* tag, wf::IInspectable const& appsInsp) {
    if (!appsInsp) { Log(L"[e1] vec %ls: null", tag); return; }
    void* abi = winrt::get_abi(appsInsp);
    auto v = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
    uint32_t n = 0;
    if (v) { try { n = v.Size(); } catch (...) {} }
    Log(L"[e1] vec %ls abi=%p class=%ls iids=%ls size=%u qi_IVectorInspectable=%d", tag, abi,
        ClassOfObj(appsInsp).c_str(), ObjIids(abi).c_str(), (unsigned)n, v ? 1 : 0);
    if (!v) return;
    for (uint32_t i = 0; i < n && i < 32; i++) {
        wf::IInspectable it{nullptr};
        try { it = v.GetAt(i); } catch (...) { break; }
        std::wstring d = E1VecElemDesc(it);
        if (it && ClassOfObj(it) == L"StartMenu.AllAppsSuiteViewModel") {
            void* unk = Fix3cCanonicalUnk(winrt::get_abi(it));
            std::wstring k = unk ? Fix3cKeyByUnkStr(unk) : L"";
            if (unk) Fix3cRelAbi(unk);
            if (!k.empty()) d += L" fixKey=" + k;
        }
        Log(L"[e1] vec %ls [%u] %ls", tag, (unsigned)i, d.c_str());
    }
}

// 在面板子树内按分类 key 找 DataContext 的 AllAppsGroupViewModel（即真实父分类对象）
static bool E1FindGroupInPanel(std::wstring const& key, wf::IInspectable& out, void*& outAbi) {
    out = nullptr; outAbi = nullptr;
    wux::DependencyObject start{nullptr};
    if (g_pl.host) start = g_pl.host.try_as<wux::DependencyObject>();
    if (!start) {
        try { auto c = wux::Window::Current().Content(); if (c) start = c.try_as<wux::DependencyObject>(); } catch (...) {}
    }
    if (!start) return false;
    struct N { wux::DependencyObject n; int d; };
    std::vector<N> st{{start, 0}};
    int vis = 0;
    while (!st.empty() && vis < 4000) {
        N f = st.back(); st.pop_back(); vis++;
        try {
            auto fe = f.n.try_as<wux::FrameworkElement>();
            if (fe) {
                auto dc = fe.DataContext();
                if (dc && ClassOfObj(dc) == L"StartMenu.AllAppsGroupViewModel") {
                    std::wstring k = KeyFromGroupVmAbi(winrt::get_abi(dc));
                    if (k == key) { out = dc; outAbi = winrt::get_abi(dc); return true; }
                }
            }
        } catch (...) {}
        if (f.d < 14) {
            int c = 0; try { c = wuxm::VisualTreeHelper::GetChildrenCount(f.n); } catch (...) {}
            for (int i = c - 1; i >= 0; i--) {
                try { auto ch = wuxm::VisualTreeHelper::GetChild(f.n, i); if (ch) st.push_back({ch, f.d + 1}); } catch (...) {}
            }
        }
    }
    return false;
}

static wf::IInspectable E1LookupGroupByKey(std::wstring const& key, void** abiOut) {
    if (abiOut) *abiOut = nullptr;
    if (key.empty()) return nullptr;
    if (IsCustomKey(key)) {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        auto it = g_customGroups.find(key);
        if (it != g_customGroups.end() && it->second) {
            if (abiOut) *abiOut = winrt::get_abi(it->second);
            return it->second;
        }
        return nullptr;
    }
    int catId = CatIdFromKey(key);
    if (catId < 0 || !g_getCatGroups || !g_getCategoryId) return nullptr;
    void* allApps = ReadGlobalPtr(RVA_GLOBAL_ALLAPPS);
    if (!allApps) return nullptr;
    void* vecRaw = nullptr;
    if (g_getCatGroups(allApps, &vecRaw) != 0 || !vecRaw) return nullptr;
    wf::IInspectable vecInsp{nullptr}; winrt::attach_abi(vecInsp, vecRaw);
    auto vec = vecInsp.try_as<wfc::IVector<wf::IInspectable>>();
    if (!vec) return nullptr;
    uint32_t n = vec.Size();
    for (uint32_t i = 0; i < n; i++) {
        wf::IInspectable g = vec.GetAt(i);
        if (!g) continue;
        int32_t cat = -1;
        if (g_getCategoryId(winrt::get_abi(g), &cat) != 0) continue;
        if (cat == catId) {
            if (abiOut) *abiOut = winrt::get_abi(g);
            return g;
        }
    }
    return nullptr;
}

static void E1CmdMode(bool on) {
    g_e1.mode = on;
    Log(L"[e1] mode=%d", on ? 1 : 0);
}

static void E1CmdProbe() {
    std::wstring cur;
    { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); cur = PanelNavCurrent(g_nav); }
    wuxc::GridView grid = g_pl.grid ? g_pl.grid : S3cFindGrid();
    Log(L"[e1] probe mode=%d key=%ls attached=%d grid=%p", g_e1.mode ? 1 : 0, cur.c_str(), g_pl.attached ? 1 : 0, grid ? winrt::get_abi(grid) : nullptr);
    if (!grid) { Log(L"[e1] probe: no grid"); return; }
    wf::IInspectable src{nullptr};
    try { src = grid.ItemsSource(); } catch (...) {}
    Log(L"[e1] grid.ItemsSource abi=%p class=%ls iids=%ls", src ? winrt::get_abi(src) : nullptr, src ? ClassOfObj(src).c_str() : L"<null>", src ? ObjIids(winrt::get_abi(src)).c_str() : L"-");
    wf::IInspectable group{nullptr}; void* gAbi = nullptr;
    bool fromPanel = E1FindGroupInPanel(cur, group, gAbi);
    Log(L"[e1] panel DataContext group found=%d abi=%p", fromPanel ? 1 : 0, gAbi);
    void* lookupAbi = nullptr;
    wf::IInspectable lookup = E1LookupGroupByKey(cur, &lookupAbi);
    Log(L"[e1] lookup group abi=%p customKey=%d", lookupAbi, IsCustomKey(cur) ? 1 : 0);
    {
        void* u1 = group ? Fix3cCanonicalUnk(gAbi) : nullptr;
        void* u2 = lookup ? Fix3cCanonicalUnk(lookupAbi) : nullptr;
        bool eq = (u1 && u2 && u1 == u2);
        if (u1) Fix3cRelAbi(u1);
        if (u2) Fix3cRelAbi(u2);
        Log(L"[e1] group identity panel==lookup=%d", eq ? 1 : 0);
    }
    if (!group) { group = lookup; gAbi = lookupAbi; }
    if (!group) { Log(L"[e1] probe: no group for key=%ls", cur.c_str()); return; }
    Log(L"[e1] group abi=%p class=%ls iids=%ls name='%ls'", gAbi, ClassOfObj(group).c_str(), ObjIids(gAbi).c_str(), GetGroupNativeName(gAbi).c_str());
    {
        void* gqi = S3cQi(gAbi, kS3cIidGroup);
        Log(L"[e1] group QI(IAllAppsGroupViewModel{%ls})=%s", kS3cIidGroup, gqi ? L"OK" : L"FAIL");
        if (gqi) S3cRel(gqi);
    }
    if (!g_getApps) { Log(L"[e1] probe: g_getApps null"); return; }
    void* appsRaw = nullptr;
    int32_t hr = g_getApps(gAbi, &appsRaw);
    Log(L"[e1] group.get_Apps hr=0x%08X raw=%p", (unsigned)hr, appsRaw);
    if (hr != 0 || !appsRaw) return;
    wf::IInspectable apps{nullptr}; winrt::attach_abi(apps, appsRaw);
    E1DumpVector(L"groupApps", apps);
    {
        void* ua = Fix3cCanonicalUnk(appsRaw);
        void* us = src ? Fix3cCanonicalUnk(winrt::get_abi(src)) : nullptr;
        bool eq = (ua && us && ua == us);
        Log(L"[e1] grid.ItemsSource==group.Apps canonical_eq=%d", eq ? 1 : 0);
        if (ua) Fix3cRelAbi(ua);
        if (us) Fix3cRelAbi(us);
    }
    g_e1.group = group;
    g_e1.groupAbi = gAbi;
    g_e1.appsVec = apps;
    g_e1.appsVecAbi = appsRaw;
    g_e1.key = cur;
}

static void E1CmdGroups() {
    void* allApps = ReadGlobalPtr(RVA_GLOBAL_ALLAPPS);
    if (!allApps || !g_getCatGroups) { Log(L"[e1] groups: no allApps/getCatGroups"); return; }
    void* vecRaw = nullptr;
    if (g_getCatGroups(allApps, &vecRaw) != 0 || !vecRaw) { Log(L"[e1] groups: getCatGroups failed"); return; }
    wf::IInspectable vecInsp{nullptr}; winrt::attach_abi(vecInsp, vecRaw);
    auto vec = vecInsp.try_as<wfc::IVector<wf::IInspectable>>();
    if (!vec) { Log(L"[e1] groups: cast failed"); return; }
    uint32_t n = vec.Size();
    Log(L"[e1] groups: CategorizedGroups size=%u", (unsigned)n);
    for (uint32_t gi = 0; gi < n && gi < 32; gi++) {
        wf::IInspectable g = vec.GetAt(gi);
        if (!g) continue;
        void* gAbi = winrt::get_abi(g);
        std::wstring gkey = KeyFromGroupVmAbi(gAbi);
        Log(L"[e1] groups [%u] abi=%p class=%ls key=%ls name='%ls' iids=%ls", (unsigned)gi, gAbi, ClassOfObj(g).c_str(), gkey.c_str(), GetGroupNativeName(gAbi).c_str(), ObjIids(gAbi).c_str());
        if (!g_getApps) continue;
        void* appsRaw = nullptr;
        if (g_getApps(gAbi, &appsRaw) != 0 || !appsRaw) { Log(L"[e1] groups [%u] get_Apps FAIL", (unsigned)gi); continue; }
        wf::IInspectable apps{nullptr}; winrt::attach_abi(apps, appsRaw);
        auto av = apps.try_as<wfc::IVector<wf::IInspectable>>();
        uint32_t an = 0;
        if (av) { try { an = av.Size(); } catch (...) {} }
        std::map<std::wstring, int> clsCount;
        std::wstring firstDesc;
        for (uint32_t i = 0; i < an && i < 64; i++) {
            wf::IInspectable it{nullptr};
            try { it = av.GetAt(i); } catch (...) { break; }
            if (!it) continue;
            std::wstring c = ClassOfObj(it);
            clsCount[c]++;
            if (i == 0) firstDesc = E1VecElemDesc(it);
        }
        std::wstring counts;
        for (auto const& kv : clsCount) { if (!counts.empty()) counts += L";"; counts += kv.first + L"=" + std::to_wstring(kv.second); }
        Log(L"[e1] groups [%u] apps vec=%p class=%ls iids=%ls size=%u classes=[%ls] first={%ls}", (unsigned)gi, appsRaw, ClassOfObj(apps).c_str(), ObjIids(appsRaw).c_str(), (unsigned)an, counts.c_str(), firstDesc.c_str());
    }
}

static bool E1BuildSuiteFor(std::wstring const& display, std::wstring const& sort, wf::IInspectable const& previewTile, wf::IInspectable& outSuite) {
    int32_t hr = -1;
    wf::IInspectable suite = S3cCreateSuiteImpl(display.c_str(), sort.c_str(), &hr);
    if (!suite) { Log(L"[e1] suite create FAIL display='%ls' hr=0x%08X", display.c_str(), (unsigned)hr); return false; }
    void* suiteAbi = winrt::get_abi(suite);
    void** svt = *(void***)suiteAbi;
    void* appsVec = nullptr;
    int32_t hrA = (svt[6]) ? ((int32_t(__stdcall*)(void*, void**))svt[6])(suiteAbi, &appsVec) : -1;
    uint32_t added = 0;
    if (hrA == 0 && appsVec) {
        std::wstring dump;
        void* tfac = S3cGetActFactory(L"StartMenu.AllAppsSuiteTileViewModel", kS3cIidSuiteTileFactory, 0x0FC1A0u, dump);
        if (tfac && previewTile) {
            void* tileDef = S3cQi(winrt::get_abi(previewTile), kS3cIidTileDefault);
            if (tileDef) {
                void** tvt = *(void***)tfac;
                void* wrap = nullptr;
                int32_t hrW = ((S3cCreateSuiteTileFn)tvt[6])(tfac, tileDef, &wrap);
                S3cRel(tileDef);
                if (hrW == 0 && wrap) {
                    void* item = S3cQi(wrap, kS3cIidItem);
                    if (item) {
                        int32_t hrAp = S3cVecAppend(appsVec, item);
                        if (hrAp == 0) added++;
                        else Log(L"[e1] suite preview Append FAIL hr=0x%08X", (unsigned)hrAp);
                        S3cRel(item);
                    }
                    S3cRel(wrap);
                } else Log(L"[e1] suite preview wrap FAIL hr=0x%08X wrap=%p", (unsigned)hrW, wrap);
            }
        }
        if (tfac) S3cRel(tfac);
        S3cRel(appsVec);
    } else {
        Log(L"[e1] suite get_Apps FAIL hr=0x%08X appsVec=%p", (unsigned)hrA, appsVec);
    }
    Log(L"[e1] suite built display='%ls' sort='%ls' abi=%p preview=%u", display.c_str(), sort.c_str(), suiteAbi, (unsigned)added);
    outSuite = suite;
    return true;
}

static int E1RemoveInjectedSuites(wfc::IVector<wf::IInspectable> const& vec) {
    if (!vec) return 0;
    int removed = 0;
    for (uint32_t i = vec.Size(); i > 0; i--) {
        wf::IInspectable it{nullptr};
        try { it = vec.GetAt(i - 1); } catch (...) { continue; }
        if (!it) continue;
        if (ClassOfObj(it) != L"StartMenu.AllAppsSuiteViewModel") continue;
        bool mine = (g_e1.suiteB && E1SameObj(it, g_e1.suiteB)) || (g_e1.suiteD && E1SameObj(it, g_e1.suiteD));
        if (!mine) {
            void* u = Fix3cCanonicalUnk(winrt::get_abi(it));
            if (u) {
                mine = std::find(g_e1.injectedUnks.begin(), g_e1.injectedUnks.end(), u) != g_e1.injectedUnks.end();
                Fix3cRelAbi(u);
            }
        }
        if (!mine) continue;
        try { vec.RemoveAt(i - 1); removed++; } catch (...) { LogUnknownException(__LINE__); }
    }
    return removed;
}

static void E1CmdMix(std::wstring const& variant) {
    E1CmdProbe();
    if (!g_e1.appsVec || !g_e1.group) { Log(L"[e1] mix: no bound group/apps"); return; }
    auto vec = g_e1.appsVec.try_as<wfc::IVector<wf::IInspectable>>();
    if (!vec) { Log(L"[e1] mix: group Apps not IVector<IInspectable>"); return; }
    int oldRemoved = E1RemoveInjectedSuites(vec);
    Log(L"[e1] mix: variant=%ls removed_prev_suites=%d size_before=%u", variant.c_str(), oldRemoved, (unsigned)vec.Size());
    E1DumpVector(L"mix.before", g_e1.appsVec);
    wf::IInspectable t0{nullptr}, t1{nullptr};
    int i0 = -1, i1 = -1;
    for (uint32_t i = 0; i < vec.Size(); i++) {
        wf::IInspectable it{nullptr};
        try { it = vec.GetAt(i); } catch (...) { break; }
        if (it && ClassOfObj(it) == L"StartMenu.AllAppsTileViewModel") {
            if (!t0) { t0 = it; i0 = (int)i; }
            else if (!t1) { t1 = it; i1 = (int)i; break; }
        }
    }
    Log(L"[e1] mix: real_tiles i0=%d i1=%d total=%u", i0, i1, (unsigned)vec.Size());
    if (!t0 || !t1) { Log(L"[e1] mix ABORT: need >=2 real AllAppsTileViewModel items"); return; }
    wf::IInspectable suiteB{nullptr}, suiteD{nullptr};
    if (!E1BuildSuiteFor(L"子分类B", L"e1_suite_b", t0, suiteB)) return;
    if (!E1BuildSuiteFor(L"子分类D", L"e1_suite_d", t1, suiteD)) return;
    wf::IInspectable bInsp = S3cCopyFromAbi(winrt::get_abi(suiteB));
    wf::IInspectable dInsp = S3cCopyFromAbi(winrt::get_abi(suiteD));
    if (!bInsp || !dInsp) { Log(L"[e1] mix ABORT: suite QI(IInspectable) failed b=%d d=%d", bInsp ? 1 : 0, dInsp ? 1 : 0); return; }
    // 交错顺序：t0, SuiteB, t1, SuiteD, 其余原项不变（只在 t1 前插 B，再在 t1 后插 D；集合从不为空）
    int32_t hr1 = -1, hr2 = -1;
    try { vec.InsertAt((uint32_t)i1, bInsp); hr1 = 0; } catch (hresult_error const& e) { hr1 = e.code().value; } catch (...) { hr1 = -2; }
    Log(L"[e1] mix: InsertAt(%d, SuiteB=%p) hr=0x%08X size=%u", i1, winrt::get_abi(suiteB), (unsigned)hr1, (unsigned)vec.Size());
    if (hr1 == 0) {
        uint32_t idxD = (uint32_t)(i1 + 2);
        if (idxD > vec.Size()) idxD = vec.Size();
        try { vec.InsertAt(idxD, dInsp); hr2 = 0; } catch (hresult_error const& e) { hr2 = e.code().value; } catch (...) { hr2 = -2; }
        Log(L"[e1] mix: InsertAt(%u, SuiteD=%p) hr=0x%08X size=%u", (unsigned)idxD, winrt::get_abi(suiteD), (unsigned)hr2, (unsigned)vec.Size());
    }
    g_e1.suiteB = suiteB;
    g_e1.suiteD = suiteD;
    {
        void* ub = Fix3cCanonicalUnk(winrt::get_abi(suiteB));
        if (ub) { g_e1.injectedUnks.push_back(ub); Fix3cRelAbi(ub); }
        void* ud = Fix3cCanonicalUnk(winrt::get_abi(suiteD));
        if (ud) { g_e1.injectedUnks.push_back(ud); Fix3cRelAbi(ud); }
    }
    g_e1.injected = true;
    Log(L"[e1] mix: done injected=%d hr1=0x%08X hr2=0x%08X", g_e1.injected ? 1 : 0, (unsigned)hr1, (unsigned)hr2);
    E1DumpVector(L"mix.after", g_e1.appsVec);
}

static void E1CmdDump(std::wstring const& tag) {
    if (g_e1.appsVec) E1DumpVector((L"dump." + tag).c_str(), g_e1.appsVec);
    else Log(L"[e1] dump %ls: no bound apps", tag.c_str());
    S3cDumpGridVisual(tag.c_str());
}

static void E1CmdClear() {
    if (!g_e1.appsVec) { Log(L"[e1] clear: no bound apps"); return; }
    auto vec = g_e1.appsVec.try_as<wfc::IVector<wf::IInspectable>>();
    if (!vec) { Log(L"[e1] clear: not IVector<IInspectable>"); return; }
    int removed = E1RemoveInjectedSuites(vec);
    Log(L"[e1] clear: removed_suites=%d size_now=%u", removed, (unsigned)vec.Size());
    if (g_e1.suiteB) g_e1.deferred.push_back(g_e1.suiteB);
    if (g_e1.suiteD) g_e1.deferred.push_back(g_e1.suiteD);
    g_e1.suiteB = nullptr;
    g_e1.suiteD = nullptr;
    g_e1.injected = false;
    g_e1.injectedUnks.clear();
    g_e1.deferredAt = GetTickCount64() + 1500;
    E1DumpVector(L"clear.after", g_e1.appsVec);
}

// ================= [E2] 五层递归原生嵌套实验（仅隔离构建副本，不入生产分支） =================
// 验证：Suite.Apps 内包含子 Suite 时——
//   H1 父 Suite 卡片仍按原生模板渲染（预览图标来源 = Apps 元素 Logo）；
//   H2 点击父 Suite 打开原生 FolderModal；
//   H3 FolderModal 网格把子 Suite 渲染为原生 Suite 卡片；
//   H4 点击 FolderModal 内子 Suite 打开第二级原生 FolderModal。
static void E2CmdBuild(std::wstring const& tag, std::wstring const& display, std::wstring const& sort, std::wstring const& innerTag, int wrapN) {
    if (wrapN < 0) wrapN = 0;
    if (wrapN > 4) wrapN = 4;
    int32_t hr = -1;
    wf::IInspectable suite = S3cCreateSuiteImpl(display.c_str(), sort.c_str(), &hr);
    if (!suite) { Log(L"[e2] build %ls create FAIL hr=0x%08X", tag.c_str(), (unsigned)hr); return; }
    void* suiteAbi = winrt::get_abi(suite);
    void** svt = *(void***)suiteAbi;
    void* appsVec = nullptr;
    int32_t hrA = (svt[6]) ? ((int32_t(__stdcall*)(void*, void**))svt[6])(suiteAbi, &appsVec) : -1;
    if (hrA != 0 || !appsVec) { Log(L"[e2] build %ls get_Apps FAIL hr=0x%08X", tag.c_str(), (unsigned)hrA); return; }
    uint32_t innerAdded = 0, tilesAdded = 0;
    if (innerTag != L"-") {
        auto it = g_s3c.suites.find(innerTag);
        if (it == g_s3c.suites.end()) Log(L"[e2] build %ls inner '%ls' missing", tag.c_str(), innerTag.c_str());
        else {
            void* item = S3cQi(winrt::get_abi(it->second), kS3cIidItem);
            if (item) {
                int32_t hrAp = S3cVecAppend(appsVec, item);
                Log(L"[e2] build %ls append inner suite '%ls' item=%p hr=0x%08X", tag.c_str(), innerTag.c_str(), item, (unsigned)hrAp);
                if (hrAp == 0) innerAdded++;
                S3cRel(item);
            } else Log(L"[e2] build %ls inner QI(Item) FAIL", tag.c_str());
        }
    }
    if (wrapN > 0) {
        std::wstring dump;
        void* tfac = S3cGetActFactory(L"StartMenu.AllAppsSuiteTileViewModel", kS3cIidSuiteTileFactory, 0x0FC1A0u, dump);
        for (int i = 0; i < wrapN && i < (int)g_s3c.apps.size(); i++) {
            S3cAppItem& ai = g_s3c.apps[i];
            if (!ai.tileDefault || !tfac) break;
            void** tvt = *(void***)tfac;
            void* wrap = nullptr;
            int32_t hrW = ((S3cCreateSuiteTileFn)tvt[6])(tfac, ai.tileDefault, &wrap);
            if (hrW != 0 || !wrap) { Log(L"[e2] build %ls wrap app[%d] FAIL hr=0x%08X", tag.c_str(), i, (unsigned)hrW); continue; }
            void* item = S3cQi(wrap, kS3cIidItem);
            if (item) { int32_t hrAp = S3cVecAppend(appsVec, item); if (hrAp == 0) tilesAdded++; S3cRel(item); }
            S3cRel(wrap);
            Log(L"[e2] build %ls wrapped app[%d] '%ls'", tag.c_str(), i, ai.name.c_str());
        }
        if (tfac) S3cRel(tfac);
    }
    S3cRel(appsVec);
    g_s3c.suites[tag] = suite;
    Log(L"[e2] build %ls done suite=%p display='%ls' sort='%ls' innerSuites=%u wrappedTiles=%u", tag.c_str(), suiteAbi, display.c_str(), sort.c_str(), (unsigned)innerAdded, (unsigned)tilesAdded);
}

static void E2CmdInject(std::wstring const& tag) {
    E1CmdProbe();
    if (!g_e1.appsVec || !g_e1.group) { Log(L"[e2] inject: no bound group/apps"); return; }
    auto vec = g_e1.appsVec.try_as<wfc::IVector<wf::IInspectable>>();
    if (!vec) { Log(L"[e2] inject: not IVector<IInspectable>"); return; }
    auto it = g_s3c.suites.find(tag);
    if (it == g_s3c.suites.end()) { Log(L"[e2] inject: suite '%ls' missing", tag.c_str()); return; }
    int oldRemoved = E1RemoveInjectedSuites(vec);
    E1DumpVector(L"e2.before", g_e1.appsVec);
    wf::IInspectable insp = S3cCopyFromAbi(winrt::get_abi(it->second));
    if (!insp) { Log(L"[e2] inject: QI(IInspectable) FAIL"); return; }
    uint32_t idx = 1;
    if (idx > vec.Size()) idx = vec.Size();
    int32_t hr = -1;
    try { vec.InsertAt(idx, insp); hr = 0; } catch (hresult_error const& e) { hr = e.code().value; } catch (...) { hr = -2; }
    {
        void* u = Fix3cCanonicalUnk(winrt::get_abi(it->second));
        if (u) { g_e1.injectedUnks.push_back(u); Fix3cRelAbi(u); }
    }
    Log(L"[e2] inject %ls InsertAt(%u) hr=0x%08X prevRemoved=%d size=%u", tag.c_str(), (unsigned)idx, (unsigned)hr, oldRemoved, (unsigned)vec.Size());
    E1DumpVector(L"e2.after", g_e1.appsVec);
}

static void E2CmdModal() {
    try {
        auto content = wux::Window::Current().Content();
        wux::DependencyObject root = content ? content.try_as<wux::DependencyObject>() : nullptr;
        if (!root) { Log(L"[e2] modal: no content"); return; }
        wux::DependencyObject modal{nullptr};
        std::vector<wux::DependencyObject> st{root};
        int vis = 0;
        while (!st.empty() && vis < 3500) {
            auto n = st.back(); st.pop_back(); vis++;
            if (!n) continue;
            if (ClassOfObj(n) == L"StartMenu.FolderModal") { modal = n; break; }
            int c = 0; try { c = wuxm::VisualTreeHelper::GetChildrenCount(n); } catch (...) {}
            for (int i = c - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(n, i); if (ch) st.push_back(ch); } catch (...) {} }
        }
        if (!modal) { Log(L"[e2] modal: FolderModal NOT found (visited=%d)", vis); return; }
        Log(L"[e2] modal found abi=%p visited=%d", winrt::get_abi(modal), vis);
        {
            // 弹层标题等文本（前 3 个非空 TextBlock），用于确认重绑定后的标题变化
            std::wstring t[3];
            int cnt = 0;
            std::vector<wux::DependencyObject> q; q.push_back(modal);
            for (size_t qi = 0; qi < q.size() && qi < 500 && cnt < 3; qi++) {
                auto nd = q[qi];
                if (auto tb = nd.try_as<wuxc::TextBlock>()) {
                    try { std::wstring s = std::wstring(tb.Text().c_str()); if (!s.empty() && cnt < 3) t[cnt++] = s; } catch (...) {}
                }
                int c = 0; try { c = wuxm::VisualTreeHelper::GetChildrenCount(nd); } catch (...) {}
                for (int k = 0; k < c; k++) { try { auto cch = wuxm::VisualTreeHelper::GetChild(nd, k); if (cch) q.push_back(cch); } catch (...) {} }
            }
            Log(L"[e2] modal texts='%ls'|'%ls'|'%ls'", t[0].c_str(), t[1].c_str(), t[2].c_str());
        }
        // FolderModal 子树内可能存在多个 GridView（例如外层面板被复用进弹层）：全部枚举并逐一转储
        std::vector<wuxc::GridView> grids;
        st.clear(); st.push_back(modal);
        vis = 0;
        while (!st.empty() && vis < 2500) {
            auto n = st.back(); st.pop_back(); vis++;
            if (!n) continue;
            try { auto gv = n.try_as<wuxc::GridView>(); if (gv && gv.ItemsSource()) grids.push_back(gv); } catch (...) {}
            int c = 0; try { c = wuxm::VisualTreeHelper::GetChildrenCount(n); } catch (...) {}
            for (int i = c - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(n, i); if (ch) st.push_back(ch); } catch (...) {} }
        }
        Log(L"[e2] modal gridviews=%d visited=%d", (int)grids.size(), vis);
        int dumped = 0;
        for (auto const& grid : grids) {
            if (dumped >= 3) break;
            dumped++;
            double gw = 0, gh = 0;
            try { auto fe = grid.try_as<wux::FrameworkElement>(); if (fe) { gw = fe.ActualWidth(); gh = fe.ActualHeight(); } } catch (...) {}
            uint32_t srcN = 0; std::wstring srcCls = L"-";
            try { auto s = grid.ItemsSource(); if (s) { srcCls = ClassOfObj(s); auto v = s.try_as<wfc::IVector<wf::IInspectable>>(); if (v) srcN = v.Size(); } } catch (...) {}
            Log(L"[e2] modal grid[%d]=%p size=%.0fx%.0f srcClass=%ls srcN=%u", dumped - 1, winrt::get_abi(grid), gw, gh, srcCls.c_str(), (unsigned)srcN);
            try { E1DumpVector((L"modalSrc" + std::to_wstring(dumped - 1)).c_str(), grid.ItemsSource()); } catch (...) {}
        wux::DependencyObject wrap{nullptr};
        st.clear(); st.push_back(grid.try_as<wux::DependencyObject>());
        int guard = 0;
        while (!st.empty() && guard++ < 900) {
            auto nd = st.back(); st.pop_back();
            if (!nd) continue;
            if (ClassOfObj(nd) == L"Windows.UI.Xaml.Controls.ItemsWrapGrid") { wrap = nd; break; }
            int c = 0; try { c = wuxm::VisualTreeHelper::GetChildrenCount(nd); } catch (...) {}
            for (int i = c - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(nd, i); if (ch) st.push_back(ch); } catch (...) {} }
        }
        if (!wrap) { Log(L"[e2] modal: ItemsWrapGrid NOT found"); return; }
        auto panel = wrap.try_as<wuxc::Panel>();
        uint32_t kids = 0;
        if (panel) { try { kids = panel.Children().Size(); } catch (...) {} }
        Log(L"[e2] modal wrap children=%u", (unsigned)kids);
        if (!panel) return;
        for (uint32_t i = 0; i < kids && i < 12; i++) {
            wux::UIElement ch{nullptr};
            try { ch = panel.Children().GetAt(i); } catch (...) { continue; }
            if (!ch) continue;
            double w = 0, h = 0;
            try { auto fe = ch.try_as<wux::FrameworkElement>(); if (fe) { w = fe.ActualWidth(); h = fe.ActualHeight(); } } catch (...) {}
            std::wstring dcCls = L"-";
            try { auto fe = ch.try_as<wux::FrameworkElement>(); if (fe) { auto dcv = fe.DataContext(); if (dcv) dcCls = ClassOfObj(dcv); } } catch (...) {}
            int imgTotal = 0, imgWithSource = 0, tbCount = 0, nodes = 0;
            std::wstring texts;
            std::vector<wux::DependencyObject> q; q.push_back(ch.try_as<wux::DependencyObject>());
            for (size_t qi = 0; qi < q.size() && nodes < 220; qi++) {
                auto nd = q[qi]; if (!nd) continue; nodes++;
                if (auto tb = nd.try_as<wuxc::TextBlock>()) {
                    tbCount++;
                    try { std::wstring t = std::wstring(tb.Text().c_str()); if (!t.empty()) { if (texts.size() < 220) { if (!texts.empty()) texts += L"|"; texts += t; } } } catch (...) {}
                }
                if (auto im = nd.try_as<wuxc::Image>()) {
                    imgTotal++;
                    try { if (im.Source()) imgWithSource++; } catch (...) {}
                }
                int c2 = 0; try { c2 = wuxm::VisualTreeHelper::GetChildrenCount(nd); } catch (...) {}
                for (int k = 0; k < c2; k++) { try { auto cch = wuxm::VisualTreeHelper::GetChild(nd, k); if (cch) q.push_back(cch); } catch (...) {} }
            }
            Log(L"[e2] modal child[%u] class=%ls size=%.0fx%.0f dc=%ls nodes=%d imgs=%d imgsWithSource=%d tb=%d texts='%ls'",
                (unsigned)i, ClassOfObj(ch).c_str(), w, h, dcCls.c_str(), nodes, imgTotal, imgWithSource, tbCount, texts.c_str());
        }
        }
    } catch (hresult_error const& e) { Log(L"[e2] modal hresult 0x%08X", (unsigned)e.code().value); }
    catch (...) { LogUnknownException(__LINE__); }
}

// ================= [E2-R3] 五层递归链路命令（仅隔离构建副本，不入生产分支） =================
// 目标（任务书 §四）：Suite(Level N).Apps = [直属子分类 Suite 项, 直属普通应用包装磁贴]，
// 每个应用只包装一次（按显示名全量去重，重名歧义直接拒绝），成员身份以 ABI 为准。
static std::set<std::wstring> g_e3WrappedNames; // 本轮已包装过的真实应用显示名（防重复归属）

static wf::IInspectable E3FindTileByName(std::wstring const& name, int* matches) {
    // 以 AppRegistry + g_appVms 为准（覆盖隐藏嵌套组内的应用磁贴），显示名仅用于查找；
    // 同名多磁贴直接报歧义（fail closed），不猜测合并（E3 范围的身份问题本轮不掩盖）。
    if (matches) *matches = 0;
    wf::IInspectable first{nullptr};
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    for (auto const& kv : g_appVms) {
        if (!kv.second) continue;
        auto const* e = g_appRegistry.FindById(kv.first);
        if (!e || !e->present || e->name != name) continue;
        if (ClassOfObj(kv.second) != L"StartMenu.AllAppsTileViewModel") continue;
        if (matches) (*matches)++;
        if (!first) first = kv.second;
    }
    return first;
}

static void E3CmdSuiteDump(std::wstring const& tag) {
    auto it = g_s3c.suites.find(tag);
    if (it == g_s3c.suites.end()) { Log(L"[e3] suitedump: '%ls' missing", tag.c_str()); return; }
    void* suiteAbi = winrt::get_abi(it->second);
    void** svt = *(void***)suiteAbi;
    void* appsVec = nullptr;
    int32_t hrA = (svt[6]) ? ((int32_t(__stdcall*)(void*, void**))svt[6])(suiteAbi, &appsVec) : -1;
    if (hrA != 0 || !appsVec) { Log(L"[e3] suitedump %ls get_Apps FAIL hr=0x%08X", tag.c_str(), (unsigned)hrA); return; }
    wf::IInspectable v = S3cCopyFromAbi(appsVec);
    S3cRel(appsVec);
    Log(L"[e3] suitedump %ls suite=%p", tag.c_str(), suiteAbi);
    E1DumpVector((L"suite:" + tag).c_str(), v);
}

static void E3CmdWrapApps(std::wstring const& tag, std::wstring const& namesCsv) {
    auto it = g_s3c.suites.find(tag);
    if (it == g_s3c.suites.end()) { Log(L"[e3] wrapapps: suite '%ls' missing", tag.c_str()); return; }
    std::vector<std::wstring> names;
    { std::wstring cur; for (wchar_t c : namesCsv) { if (c == L',') { if (!cur.empty()) names.push_back(cur); cur.clear(); } else if (c != L' ') cur.push_back(c); } if (!cur.empty()) names.push_back(cur); }
    void* suiteAbi = winrt::get_abi(it->second);
    void** svt = *(void***)suiteAbi;
    void* appsVec = nullptr;
    int32_t hrA = (svt[6]) ? ((int32_t(__stdcall*)(void*, void**))svt[6])(suiteAbi, &appsVec) : -1;
    if (hrA != 0 || !appsVec) { Log(L"[e3] wrapapps %ls get_Apps FAIL hr=0x%08X", tag.c_str(), (unsigned)hrA); return; }
    std::wstring dump;
    void* tfac = S3cGetActFactory(L"StartMenu.AllAppsSuiteTileViewModel", kS3cIidSuiteTileFactory, 0x0FC1A0u, dump);
    if (!tfac) { Log(L"[e3] wrapapps: no SuiteTile factory %ls", dump.c_str()); S3cRel(appsVec); return; }
    void** tvt = *(void***)tfac;
    for (auto const& nm : names) {
        if (g_e3WrappedNames.count(nm)) { Log(L"[e3] wrapapps REFUSE '%ls': already wrapped once (no duplicate membership)", nm.c_str()); continue; }
        int matches = 0;
        wf::IInspectable tile = E3FindTileByName(nm, &matches);
        if (!tile) { Log(L"[e3] wrapapps '%ls': no AllAppsTileViewModel (matches=%d)", nm.c_str(), matches); continue; }
        if (matches > 1) { Log(L"[e3] wrapapps REFUSE '%ls': %d tiles share display name (ambiguous, fail closed)", nm.c_str(), matches); continue; }
        void* tileDef = S3cQi(winrt::get_abi(tile), kS3cIidTileDefault);
        if (!tileDef) { Log(L"[e3] wrapapps '%ls': QI(TileDefault) FAIL", nm.c_str()); continue; }
        void* wrap = nullptr;
        int32_t hrW = ((S3cCreateSuiteTileFn)tvt[6])(tfac, tileDef, &wrap);
        S3cRel(tileDef);
        if (hrW != 0 || !wrap) { Log(L"[e3] wrapapps '%ls': SuiteTile FAIL hr=0x%08X", nm.c_str(), (unsigned)hrW); continue; }
        void* item = S3cQi(wrap, kS3cIidItem);
        if (item) {
            int32_t hrAp = S3cVecAppend(appsVec, item);
            Log(L"[e3] wrapapps %ls += '%ls' wrap=%p item=%p hr=0x%08X", tag.c_str(), nm.c_str(), wrap, item, (unsigned)hrAp);
            if (hrAp == 0) g_e3WrappedNames.insert(nm);
            S3cRel(item);
        }
        S3cRel(wrap);
    }
    if (tfac) S3cRel(tfac);
    S3cRel(appsVec);
    E3CmdSuiteDump(tag);
}

static void E3CmdSuiteAppend(std::wstring const& parentTag, std::wstring const& childTag) {
    auto ip = g_s3c.suites.find(parentTag);
    auto ic = g_s3c.suites.find(childTag);
    if (ip == g_s3c.suites.end() || ic == g_s3c.suites.end()) { Log(L"[e3] suiteappend: missing parent=%ls child=%ls", parentTag.c_str(), childTag.c_str()); return; }
    void* pAbi = winrt::get_abi(ip->second);
    void** pvt = *(void***)pAbi;
    void* appsVec = nullptr;
    int32_t hrA = (pvt[6]) ? ((int32_t(__stdcall*)(void*, void**))pvt[6])(pAbi, &appsVec) : -1;
    if (hrA != 0 || !appsVec) { Log(L"[e3] suiteappend %ls get_Apps FAIL hr=0x%08X", parentTag.c_str(), (unsigned)hrA); return; }
    uint32_t before = 0;
    S3cVecSize(appsVec, &before);
    void* item = S3cQi(winrt::get_abi(ic->second), kS3cIidItem);
    if (!item) { Log(L"[e3] suiteappend: child '%ls' QI(Item) FAIL", childTag.c_str()); S3cRel(appsVec); return; }
    int32_t hr = S3cVecAppend(appsVec, item);
    uint32_t after = 0;
    S3cVecSize(appsVec, &after);
    Log(L"[e3] suiteappend parent=%ls += child=%ls item=%p hr=0x%08X size %u->%u", parentTag.c_str(), childTag.c_str(), item, (unsigned)hr, (unsigned)before, (unsigned)after);
    S3cRel(item);
    S3cRel(appsVec);
    E3CmdSuiteDump(parentTag);
}

// ================= [E3P] 阶段 7.2-E3 正式整合层（统一成员模型驱动） =================
// 正式实现（区别于上方 [E1]/[E2]/[E3] 实验探针）：
//   1) 每个正式分类 ↔ 一个 AllAppsSuiteViewModel（canonical IUnknown 身份 + generation + 成员签名）；
//   2) Suite.Apps = [直属子分类 Suite 项..., 直属应用包装磁贴...]（v4 members 顺序）；
//   3) 可见自定义分类组 Apps = [直属子 Suite 项, 直属原生磁贴...]；原生分类组仅在头部插入我们
//      的子分类 Suite（原生项相对顺序不动、绝不删除原生项）；
//   4) 菜单重开/原生组重建后按稳定 key 重放（差量幂等，不重复注入）；
//   5) Suite 点击完全交还原生（弹层重绑定），本层只记录身份、推进导航栈；
//   6) 产品逐层返回 = 复用原生 GoToSubLevel(utcSelf, AllAppsVM, 父 Suite 显示名) 重绑定上一级。
typedef void(__stdcall* E3pGoToSubLevelFn)(void*, void*, HSTRING);

static bool E3pSameUnk(wf::IInspectable const& a, void* unkB) {
    if (!a || !unkB) return false;
    void* ua = Fix3cCanonicalUnk(winrt::get_abi(a));
    bool eq = ua && ua == unkB;
    if (ua) Fix3cRelAbi(ua);
    return eq;
}

static std::wstring E3pMemberSig(std::wstring const& key, std::wstring const& display) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    std::wstring s = display;
    for (auto const& m : UnifiedMembersFor(g_cfg, key)) {
        s += m.isCategory ? L"|c:" : L"|a:";
        s += m.ref;
    }
    return s;
}

// 应用成员解析（正式规则）：显示名 → 存活 AppId。
// 返回 0=成功；1=不存在；2=同名歧义（拒绝，不猜测归属）；3=归属不属于本分类。
static int E3pResolveAppInKey(std::wstring const& key, std::wstring const& name, AppId& outId) {
    outId = 0;
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    int matches = 0;
    for (AppId x : g_appRegistry.PresentOrder()) {
        auto const* e = g_appRegistry.FindById(x);
        if (e && e->present && e->name == name) {
            matches++;
            if (!outId && EffectiveDestKey(g_cfg, *e) == key) outId = x;
        }
    }
    if (matches == 0) return 1;
    if (matches > 1) return 2;
    if (!outId) return 3;
    return 0;
}

static bool E3pFillSuiteApps(E3pSuiteRec& rec);

static E3pSuiteRec* E3pEnsureSuite(std::wstring const& key, std::wstring const& display) {
    Tl(L"suite.ensure.begin key=%ls", key.c_str());
    // [顺序关键] 先深先建子 Suite（与 E2-R3 harness 一致：最深层的 InitializeComponent 先入队，
    // 父 Suite 异步初始化处理子项时子 Suite 已完成初始化；父先入队会在子未初始化时触碰其 XAML 状态）
    {
        std::vector<GroupMember> pre;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            pre = UnifiedMembersFor(g_cfg, key);
        }
        for (auto const& m : pre) {
            if (!m.isCategory) continue;
            std::wstring cdisplay;
            { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); cdisplay = CurrentDisplayNameFor(m.ref); }
            E3pEnsureSuite(m.ref, cdisplay);
        }
    }
    auto it = g_e3p.suites.find(key);
    if (it != g_e3p.suites.end()) {
        std::wstring sig = E3pMemberSig(key, display);
        if (it->second.sig == sig && it->second.display == display) {
            // 内容完整性检查：App 数量必须与成员数一致（注册表晚于 Suite 创建就绪时补建）
            uint32_t n = 0;
            {
                void* suiteAbi = winrt::get_abi(it->second.suite);
                void** svt = *(void***)suiteAbi;
                void* av = nullptr;
                if ((svt[6]) && ((int32_t(__stdcall*)(void*, void**))svt[6])(suiteAbi, &av) == 0 && av) {
                    S3cVecSize(av, &n);
                    S3cRel(av);
                }
            }
            size_t memberCount = 0;
            {
                std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                memberCount = UnifiedMembersFor(g_cfg, key).size();
            }
            if (memberCount > 0 && n == 0) {
                Log(L"[e3p] suite rebuild key=%ls (fill was empty, registry ready now)", key.c_str());
                Tl(L"suite.ensure.rebuild key=%ls reason=fill-was-empty gen=%llu", key.c_str(), (unsigned long long)it->second.gen);
                g_e3p.byUnk.erase(it->second.unk);
                g_e3p.pendingRelease.push_back(it->second);
                g_e3p.releaseAtMs = GetTickCount64() + 1500;
                g_e3p.suites.erase(it);
            } else {
                Tl(L"suite.ensure.hit key=%ls gen=%llu n=%u members=%d", key.c_str(), (unsigned long long)it->second.gen, (unsigned)n, (int)memberCount);
                return &it->second;
            }
        } else {
            Log(L"[e3p] suite rebuild key=%ls (sig changed)", key.c_str());
            Tl(L"suite.ensure.rebuild key=%ls reason=sig-changed gen=%llu", key.c_str(), (unsigned long long)it->second.gen);
            g_e3p.byUnk.erase(it->second.unk);
            g_e3p.pendingRelease.push_back(it->second);
            g_e3p.releaseAtMs = GetTickCount64() + 1500;
            g_e3p.suites.erase(it);
        }
    }
    int32_t hr = -1;
    wf::IInspectable suite = S3cCreateSuiteImpl(display.c_str(), key.c_str(), &hr);
    if (!suite) { Log(L"[e3p] suite create FAIL key=%ls hr=0x%08X", key.c_str(), (unsigned)hr); return nullptr; }
    E3pSuiteRec rec;
    rec.key = key;
    rec.gen = ++g_e3p.gen;
    rec.bornMs = GetTickCount64();
    rec.suite = suite;
    rec.display = display;
    rec.sig = E3pMemberSig(key, display);
    rec.unk = Fix3cCanonicalUnk(winrt::get_abi(suite));
    if (rec.unk) { g_e3p.byUnk[rec.unk] = key; Fix3cRelAbi(rec.unk); }
    E3pSuiteRec* slot = &g_e3p.suites[key];
    slot->key = rec.key; slot->gen = rec.gen; slot->bornMs = rec.bornMs; slot->suite = rec.suite;
    slot->unk = rec.unk; slot->display = rec.display; slot->sig = rec.sig;
    if (!E3pFillSuiteApps(*slot)) Log(L"[e3p] suite fill partial key=%ls", key.c_str());
    Log(L"[e3p] suite built key=%ls display='%ls' gen=%llu suites=%d", key.c_str(), display.c_str(), (unsigned long long)slot->gen, (int)g_e3p.suites.size());
    Tl(L"suite.ensure.created key=%ls gen=%llu abi=%p unk=%p", key.c_str(), (unsigned long long)slot->gen, winrt::get_abi(slot->suite), slot->unk);
    return slot;
}

static bool E3pFillSuiteApps(E3pSuiteRec& rec) {
    std::vector<GroupMember> members;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        members = UnifiedMembersFor(g_cfg, rec.key);
    }
    Tl(L"fill.begin key=%ls members=%d", rec.key.c_str(), (int)members.size());
    void* suiteAbi = winrt::get_abi(rec.suite);
    void** svt = *(void***)suiteAbi;
    void* appsVec = nullptr;
    int32_t hrA = (svt[6]) ? ((int32_t(__stdcall*)(void*, void**))svt[6])(suiteAbi, &appsVec) : -1;
    if (hrA != 0 || !appsVec) { Log(L"[e3p] fill %ls get_Apps FAIL hr=0x%08X", rec.key.c_str(), (unsigned)hrA); return false; }
    int ok = 0, want = 0;
    for (auto const& m : members) {
        want++;
        if (m.isCategory) {
            std::wstring cdisplay;
            { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); cdisplay = CurrentDisplayNameFor(m.ref); }
            E3pSuiteRec* child = E3pEnsureSuite(m.ref, cdisplay);
            if (!child) continue;
            // [ABI 关键] Suite.Apps 元素必须是 IAllAppsItemViewModel 接口指针：
            // 原生 Suite 内部（FirstFourApps/摘要）对元素做直接接口转换后按 vt[6..] 调用，
            // 传默认接口/IInspectable 指针会调错槽位 → 延迟 XAML failfast（E2-R3 已验证形态）。
            Tl(L"fill.append.begin key=%ls kind=cat ref=%ls", rec.key.c_str(), m.ref.c_str());
            void* childItem = S3cQi(winrt::get_abi(child->suite), kS3cIidItem);
            if (!childItem) { Log(L"[e3p] fill %ls child %ls QI(Item) FAIL", rec.key.c_str(), m.ref.c_str()); continue; }
            int32_t hr = S3cVecAppend(appsVec, childItem);
            S3cRel(childItem);
            { uint32_t sza = 0; S3cVecSize(appsVec, &sza);
              Tl(L"fill.append.end key=%ls kind=cat ref=%ls hr=0x%08X size=%u", rec.key.c_str(), m.ref.c_str(), (unsigned)hr, (unsigned)sza); }
            if (hr == 0) ok++;
            else Log(L"[e3p] fill %ls append child %ls FAIL hr=0x%08X", rec.key.c_str(), m.ref.c_str(), (unsigned)hr);
        } else {
            AppId id = 0;
            int st = E3pResolveAppInKey(rec.key, m.ref, id);
            if (st == 1) { Log(L"[e3p] fill %ls: app '%ls' not present -> skipped", rec.key.c_str(), m.ref.c_str()); continue; }
            if (st == 2) { Log(L"[e3p] fill %ls REFUSE '%ls': ambiguous same-name apps", rec.key.c_str(), m.ref.c_str()); continue; }
            if (st == 3) { Log(L"[e3p] fill %ls: app '%ls' not assigned to this category -> skipped", rec.key.c_str(), m.ref.c_str()); continue; }
            auto wit = g_e3p.wraps.find(m.ref);
            wf::IInspectable wrapInsp;
            if (wit != g_e3p.wraps.end()) {
                wrapInsp = wit->second.wrap;
            } else {
                wf::IInspectable vm;
                { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); vm = VmForAppIdLocked(id); }
                if (!vm) { Log(L"[e3p] fill %ls: app '%ls' has no live VM", rec.key.c_str(), m.ref.c_str()); continue; }
                void* tileDef = S3cQi(winrt::get_abi(vm), kS3cIidTileDefault);
                if (!tileDef) continue;
                Tl(L"wrap.create.begin key=%ls app=%ls", rec.key.c_str(), m.ref.c_str());
                std::wstring dump;
                void* tfac = S3cGetActFactory(L"StartMenu.AllAppsSuiteTileViewModel", kS3cIidSuiteTileFactory, 0x0FC1A0u, dump);
                if (!tfac) { S3cRel(tileDef); break; }
                void** tvt = *(void***)tfac;
                void* wrap = nullptr;
                int32_t hrW = ((S3cCreateSuiteTileFn)tvt[6])(tfac, tileDef, &wrap);
                S3cRel(tileDef);
                S3cRel(tfac);
                Tl(L"wrap.create.end app=%ls wrap=%p hr=0x%08X", m.ref.c_str(), wrap, (unsigned)hrW);
                if (hrW != 0 || !wrap) { Log(L"[e3p] fill %ls wrap '%ls' FAIL hr=0x%08X", rec.key.c_str(), m.ref.c_str(), (unsigned)hrW); continue; }
                wrapInsp = S3cCopyFromAbi(wrap);
                S3cRel(wrap);
                if (!wrapInsp) continue;
                E3pWrapRec wr; wr.name = m.ref; wr.wrap = wrapInsp;
                g_e3p.wraps[m.ref] = std::move(wr);   // 每个应用只包装一次（缓存复用）
            }
            Tl(L"fill.append.begin key=%ls kind=app ref=%ls", rec.key.c_str(), m.ref.c_str());
            void* wrapItem = S3cQi(winrt::get_abi(wrapInsp), kS3cIidItem);
            if (!wrapItem) { Log(L"[e3p] fill %ls wrap '%ls' QI(Item) FAIL", rec.key.c_str(), m.ref.c_str()); continue; }
            int32_t hr = S3cVecAppend(appsVec, wrapItem);
            S3cRel(wrapItem);
            { uint32_t sza = 0; S3cVecSize(appsVec, &sza);
              Tl(L"fill.append.end key=%ls kind=app ref=%ls hr=0x%08X size=%u", rec.key.c_str(), m.ref.c_str(), (unsigned)hr, (unsigned)sza); }
            if (hr == 0) ok++;
            else Log(L"[e3p] fill %ls append app '%ls' FAIL hr=0x%08X", rec.key.c_str(), m.ref.c_str(), (unsigned)hr);
        }
    }
    uint32_t n = 0;
    S3cVecSize(appsVec, &n);
    S3cRel(appsVec);
    Log(L"[e3p] fill %ls done want=%d ok=%d size=%u", rec.key.c_str(), want, ok, (unsigned)n);
    Tl(L"fill.end key=%ls want=%d ok=%d size=%u", rec.key.c_str(), want, ok, (unsigned)n);
    return ok == want;
}

// Suite 沉降检查：任一涉及的新建 Suite 未满 1200ms 则本轮跳过写入（下一轮 ApplyPass 再写）
static bool E3pSuitesSettled(std::vector<std::wstring> const& keys) {
    uint64_t now = GetTickCount64();
    for (auto const& k : keys) {
        auto it = g_e3p.suites.find(k);
        if (it == g_e3p.suites.end()) continue;
        if (it->second.bornMs && now - it->second.bornMs < 1200) return false;
    }
    return true;
}

// [tl] 集合写入包装：每次单个 Append/InsertAt/RemoveAt 都记录时间线与返回 hr（不吞异常语义：
// 失败即中止本轮同步并返回错误，由调用方决定下一轮重试）
static int32_t E3pVecRemoveAt(wfc::IVector<wf::IInspectable> const& vec, uint32_t idx, wchar_t const* tag, std::wstring const& key) {
    try { vec.RemoveAt(idx); Tl(L"vec.op tag=%ls key=%ls op=RemoveAt idx=%u size=%u hr=0x0", tag, key.c_str(), (unsigned)idx, (unsigned)vec.Size()); return 0; }
    catch (hresult_error const& e) { Tl(L"vec.op tag=%ls key=%ls op=RemoveAt idx=%u hr=0x%08X", tag, key.c_str(), (unsigned)idx, (unsigned)e.code().value); return e.code().value; }
    catch (...) { Tl(L"vec.op tag=%ls key=%ls op=RemoveAt idx=%u hr=unknown", tag, key.c_str(), (unsigned)idx); return -2; }
}
static int32_t E3pVecInsertAt(wfc::IVector<wf::IInspectable> const& vec, uint32_t idx, wf::IInspectable const& v, wchar_t const* tag, std::wstring const& key) {
    try { vec.InsertAt(idx, v); Tl(L"vec.op tag=%ls key=%ls op=InsertAt idx=%u size=%u hr=0x0", tag, key.c_str(), (unsigned)idx, (unsigned)vec.Size()); return 0; }
    catch (hresult_error const& e) { Tl(L"vec.op tag=%ls key=%ls op=InsertAt idx=%u hr=0x%08X", tag, key.c_str(), (unsigned)idx, (unsigned)e.code().value); return e.code().value; }
    catch (...) { Tl(L"vec.op tag=%ls key=%ls op=InsertAt idx=%u hr=unknown", tag, key.c_str(), (unsigned)idx); return -2; }
}
static int32_t E3pVecAppend(wfc::IVector<wf::IInspectable> const& vec, wf::IInspectable const& v, wchar_t const* tag, std::wstring const& key) {
    try { vec.Append(v); Tl(L"vec.op tag=%ls key=%ls op=Append size=%u hr=0x0", tag, key.c_str(), (unsigned)vec.Size()); return 0; }
    catch (hresult_error const& e) { Tl(L"vec.op tag=%ls key=%ls op=Append hr=0x%08X", tag, key.c_str(), (unsigned)e.code().value); return e.code().value; }
    catch (...) { Tl(L"vec.op tag=%ls key=%ls op=Append hr=unknown", tag, key.c_str()); return -2; }
}

// 把集合差量同步到 want（按 canonical IUnknown 比较；从不整体清空；删除从尾部往前）
// [P0 根因修复 e3p-r13] 参数从裸接口指针改为调用方已持有的 IVector 引用：
// 旧实现在此对 vecRaw 再次 winrt::attach_abi（不 AddRef 直接接管）；调用方 E3pSyncNativeGroup
// 已用 attach_abi 接管过 get_Apps 返回的同一份引用 → 两个 IInspectable 包装共同“拥有”一个引用，
// 析构时各 Release 一次 = 多减 1，group.Apps 向量引用计数归零被销毁，而原生 AllAppsGroupViewModel
// 仍持有它 → 下一轮 ApplyPass 对已释放对象 QI → 取到堆空闲链表脏 vtable → CFG fastfail（0xC0000409/0xC000027B）。
static void E3pDiffSyncVector(wfc::IVector<wf::IInspectable> const& vec, std::vector<wf::IInspectable> const& wantIn, wchar_t const* tag, std::wstring const& key) {
    if (!vec) { Log(L"[e3p] %ls %ls: Apps IVector null", tag, key.c_str()); return; }
    std::vector<void*> unkOwned;
    std::vector<wf::IInspectable> uniq;
    std::vector<void*> uniqUnk;
    for (auto const& w : wantIn) {
        void* u = Fix3cCanonicalUnk(winrt::get_abi(w));
        unkOwned.push_back(u);
        bool dup = false;
        for (auto ex : uniqUnk) if (u && ex && u == ex) { dup = true; break; }
        if (!dup) { uniq.push_back(w); uniqUnk.push_back(u); }
    }
    uint32_t ops = 0;
    Tl(L"vec.sync.begin tag=%ls key=%ls cur=%u want=%d", tag, key.c_str(), (unsigned)vec.Size(), (int)uniq.size());
    for (uint32_t i = vec.Size(); i > 0; i--) {
        wf::IInspectable it = vec.GetAt(i - 1);
        void* u = it ? Fix3cCanonicalUnk(winrt::get_abi(it)) : nullptr;
        bool keep = false;
        for (auto wu : uniqUnk) if (u && wu && u == wu) { keep = true; break; }
        if (u) Fix3cRelAbi(u);
        if (!keep) { if (E3pVecRemoveAt(vec, i - 1, tag, key) != 0) return; ops++; }
    }
    for (uint32_t i = 0; i < (uint32_t)uniq.size(); i++) {
        void* wu = uniqUnk[i];
        if (i < vec.Size()) {
            wf::IInspectable cur = vec.GetAt(i);
            void* u = cur ? Fix3cCanonicalUnk(winrt::get_abi(cur)) : nullptr;
            bool same = u && wu && u == wu;
            if (u) Fix3cRelAbi(u);
            if (same) continue;
            for (uint32_t j = vec.Size(); j > i; j--) {
                wf::IInspectable it2 = vec.GetAt(j - 1);
                void* u2 = it2 ? Fix3cCanonicalUnk(winrt::get_abi(it2)) : nullptr;
                bool hit = u2 && wu && u2 == wu;
                if (u2) Fix3cRelAbi(u2);
                if (hit) { if (E3pVecRemoveAt(vec, j - 1, tag, key) != 0) return; ops++; break; }
            }
            if (E3pVecInsertAt(vec, i, uniq[i], tag, key) != 0) return; ops++;
        } else {
            if (E3pVecAppend(vec, uniq[i], tag, key) != 0) return; ops++;
        }
    }
    while (vec.Size() > (uint32_t)uniq.size()) { if (E3pVecRemoveAt(vec, vec.Size() - 1, tag, key) != 0) return; ops++; }
    for (auto u : unkOwned) if (u) Fix3cRelAbi(u);
    Log(L"[e3p] %ls key=%ls size=%u ops=%u", tag, key.c_str(), (unsigned)vec.Size(), (unsigned)ops);
    Tl(L"vec.sync.end tag=%ls key=%ls size=%u ops=%u", tag, key.c_str(), (unsigned)vec.Size(), (unsigned)ops);
}

// 排查阶段开关：runtime\phase.txt（0=完整管线 1=仅建 Suite 不写组集合 2=只观察 3=写组集合但剔除 Suite 项）
static int E3pPhase() {
    static int cached = 0;
    static uint64_t lastMs = 0;
    uint64_t now = GetTickCount64();
    if (now - lastMs < 500) return cached;
    lastMs = now;
    std::string out;
    if (S3cReadFileRel(L"phase.txt", out) && !out.empty()) {
        int v = atoi(out.c_str());
        if (v < 0 || v > 6) v = 0;
        if (v != cached) {
            Log(L"[e3p] phase %d -> %d (suites cleared)", cached, v);
            for (auto const& kv : g_e3p.suites) g_e3p.pendingRelease.push_back(kv.second);
            if (!g_e3p.suites.empty()) g_e3p.releaseAtMs = GetTickCount64() + 1500;
            g_e3p.suites.clear();
            g_e3p.byUnk.clear();
            cached = v;
        }
    }
    return cached;
}

// 可见自定义分类组：Apps = [直属子 Suite 项..., 直属原生磁贴...]（v4 members 顺序）
static void E3pSyncCustomGroup(void* groupAbi, std::wstring const& key) {
    if (!g_e3p.nativeMode || !groupAbi || !g_getApps) return;
    Tl(L"syncCustom.begin key=%ls group=%p", key.c_str(), groupAbi);
    int phase = E3pPhase();
    if (phase >= 2) { Log(L"[e3p] syncCustom key=%ls SKIPPED (phase=%d)", key.c_str(), phase); return; }
    std::wstring display;
    std::vector<GroupMember> members;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        display = CurrentDisplayNameFor(key);
        members = UnifiedMembersFor(g_cfg, key);
    }
    if (E3pPhase() < 4) E3pEnsureSuite(key, display);   // 自身 Suite（供父级引用；自身 Apps 由 Fill 维护）
    std::vector<wf::IInspectable> want;
    for (auto const& m : members) {
        if (m.isCategory) {
            if (E3pPhase() >= 4) continue;
            std::wstring cdisplay;
            { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); cdisplay = CurrentDisplayNameFor(m.ref); }
            E3pSuiteRec* rec = E3pEnsureSuite(m.ref, cdisplay);
            if (rec) {
                wf::IInspectable insp = S3cCopyFromAbi(winrt::get_abi(rec->suite));   // 组级元素 = IInspectable（E1/E2-R3 验证形态）
                if (insp) want.push_back(insp);
            }
        } else {
            AppId id = 0;
            int st = E3pResolveAppInKey(key, m.ref, id);
            if (st != 0) {
                if (st == 2) Log(L"[e3p] sync %ls REFUSE '%ls': ambiguous same-name apps", key.c_str(), m.ref.c_str());
                continue;
            }
            wf::IInspectable vm;
            { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); vm = VmForAppIdLocked(id); }
            if (vm) want.push_back(vm);
            else Log(L"[e3p] sync %ls: app '%ls' has no live VM", key.c_str(), m.ref.c_str());
        }
    }
    void* appsRaw = nullptr;
    if (g_getApps(groupAbi, &appsRaw) != 0 || !appsRaw) { Log(L"[e3p] sync %ls get_Apps FAIL", key.c_str()); return; }
    wf::IInspectable appsInsp{nullptr};
    winrt::attach_abi(appsInsp, appsRaw);   // 唯一所有者：接管 get_Apps 返回的引用（提前到各早退分支之前，避免泄漏）
    auto appsVec = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
    if (!appsVec) { Log(L"[e3p] syncCustom key=%ls Apps not IVector<IInspectable>", key.c_str()); return; }
    if (phase >= 1) { Log(L"[e3p] syncCustom key=%ls WRITE-SKIPPED (phase=%d) wouldSize=%d", key.c_str(), phase, (int)want.size()); return; }
    Tl(L"syncCustom.ready key=%ls wouldSize=%d", key.c_str(), (int)want.size());
    {
        std::vector<std::wstring> involved;
        for (auto const& m : members) if (m.isCategory) involved.push_back(m.ref);
        if (!involved.empty() && !E3pSuitesSettled(involved)) { Log(L"[e3p] syncCustom key=%ls DEFERRED (suite settling)", key.c_str()); Tl(L"syncCustom.deferred key=%ls", key.c_str()); return; }
    }
    if (phase == 3) {
        // 隔离实验：组集合只写普通磁贴（不含 Suite 项），定位崩溃源
        std::vector<wf::IInspectable> tilesOnly;
        for (auto const& w : want) {
            void* u = Fix3cCanonicalUnk(winrt::get_abi(w));
            bool isSuite = u && g_e3p.byUnk.count(u) > 0;
            if (u) Fix3cRelAbi(u);
            if (!isSuite) tilesOnly.push_back(w);
        }
        Log(L"[e3p] syncCustom key=%ls PHASE3 tilesOnly=%d (suites dropped)", key.c_str(), (int)tilesOnly.size());
        E3pDiffSyncVector(appsVec, tilesOnly, L"e3p.syncCustomP3", key);
        return;
    }
    E3pDiffSyncVector(appsVec, want, L"e3p.syncCustom", key);
}

// 原生分类组：仅在头部插入/更新我们的子分类 Suite；原生项相对顺序不动、绝不删除
static void E3pSyncNativeGroup(void* groupAbi, std::wstring const& key) {
    if (!g_e3p.nativeMode || !groupAbi || !g_getApps) return;
    int phase = E3pPhase();
    if (phase >= 2) { Log(L"[e3p] syncNative key=%ls SKIPPED (phase=%d)", key.c_str(), phase); return; }
    std::vector<GroupMember> members;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        members = UnifiedMembersFor(g_cfg, key);
    }
    void* appsRaw = nullptr;
    if (g_getApps(groupAbi, &appsRaw) != 0 || !appsRaw) return;
    wf::IInspectable insp{nullptr};
    winrt::attach_abi(insp, appsRaw);
    auto vec = insp.try_as<wfc::IVector<wf::IInspectable>>();
    if (!vec) return;
    std::vector<wf::IInspectable> nativeKeep;
    uint32_t oursSeen = 0;
    for (uint32_t i = 0; i < vec.Size(); i++) {
        wf::IInspectable it = vec.GetAt(i);
        void* u = it ? Fix3cCanonicalUnk(winrt::get_abi(it)) : nullptr;
        bool ours = false;
        if (u) { ours = g_e3p.byUnk.count(u) > 0; Fix3cRelAbi(u); }
        if (ours) oursSeen++;
        else if (it) nativeKeep.push_back(it);
    }
    std::vector<wf::IInspectable> want;
    std::vector<std::wstring> suiteKeys;
    for (auto const& m : members) {
        if (!m.isCategory) continue;
        if (E3pPhase() >= 4) continue;
        std::wstring cdisplay;
        { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); cdisplay = CurrentDisplayNameFor(m.ref); }
        E3pSuiteRec* rec = E3pEnsureSuite(m.ref, cdisplay);
        if (rec) {
            wf::IInspectable insp = S3cCopyFromAbi(winrt::get_abi(rec->suite));
            if (insp) { want.push_back(insp); suiteKeys.push_back(m.ref); }
        }
    }
    for (auto const& it2 : nativeKeep) want.push_back(it2);
    if (phase >= 1) { Log(L"[e3p] syncNative key=%ls WRITE-SKIPPED (phase=%d) wouldSize=%d", key.c_str(), phase, (int)want.size()); return; }
    {
        std::vector<std::wstring> involved;
        for (auto const& m : members) if (m.isCategory) involved.push_back(m.ref);
        if (!involved.empty() && !E3pSuitesSettled(involved)) { Log(L"[e3p] syncNative key=%ls DEFERRED (suite settling)", key.c_str()); return; }
    }
    if (phase == 3) {
        // 隔离实验：原生组本轮不插 Suite（只保留原生项）
        std::vector<wf::IInspectable> tilesOnly;
        for (auto const& w : want) {
            void* u = Fix3cCanonicalUnk(winrt::get_abi(w));
            bool isSuite = u && g_e3p.byUnk.count(u) > 0;
            if (u) Fix3cRelAbi(u);
            if (!isSuite) tilesOnly.push_back(w);
        }
        E3pDiffSyncVector(vec, tilesOnly, L"e3p.syncNativeP3", key);
        return;
    }
    E3pDiffSyncVector(vec, want, L"e3p.syncNative", key);
    Log(L"[e3p] replay key=%ls childSuites=%d oursSeenBefore=%u nativeKept=%d", key.c_str(), (int)suiteKeys.size(), (unsigned)oursSeen, (int)nativeKeep.size());
}

static void E3pDropKey(std::wstring const& key) {
    auto it = g_e3p.suites.find(key);
    if (it == g_e3p.suites.end()) return;
    Log(L"[e3p] drop key=%ls suite=%p", key.c_str(), winrt::get_abi(it->second.suite));
    g_e3p.byUnk.erase(it->second.unk);
    g_e3p.pendingRelease.push_back(it->second);
    g_e3p.releaseAtMs = GetTickCount64() + 1500;
    g_e3p.suites.erase(it);
}

static wux::DependencyObject E3pFindModal() {
    try {
        auto content = wux::Window::Current().Content();
        wux::DependencyObject root = content ? content.try_as<wux::DependencyObject>() : nullptr;
        if (!root) return nullptr;
        std::vector<wux::DependencyObject> st{root};
        int vis = 0;
        while (!st.empty() && vis < 3500) {
            auto n = st.back(); st.pop_back(); vis++;
            if (!n) continue;
            if (ClassOfObj(n) == L"StartMenu.FolderModal") return n;
            int c = 0; try { c = wuxm::VisualTreeHelper::GetChildrenCount(n); } catch (...) {}
            for (int i = c - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(n, i); if (ch) st.push_back(ch); } catch (...) {} }
        }
    } catch (...) {}
    return nullptr;
}

static bool E3pModalVisible(wux::DependencyObject const& modal) {
    try {
        auto fe = modal.try_as<wux::FrameworkElement>();
        return fe && fe.Visibility() == wux::Visibility::Visible;
    } catch (...) { return false; }
}

static void E3pRemoveBackBtn() {
    g_e3p.backBtnModal = nullptr;
    if (!g_e3p.backBtn) return;
    try {
        wux::DependencyObject par{nullptr};
        try { par = wuxm::VisualTreeHelper::GetParent(g_e3p.backBtn.try_as<wux::DependencyObject>()); } catch (...) {}
        if (par) {
            auto p = par.try_as<wuxc::Panel>();
            if (p) {
                auto kids = p.Children();
                void* target = winrt::get_abi(g_e3p.backBtn);
                for (uint32_t i = kids.Size(); i > 0; i--) {
                    auto k = kids.GetAt(i - 1);
                    if (!k) continue;
                    auto ue = k.try_as<wux::UIElement>();
                    if (ue && winrt::get_abi(ue) == target) { kids.RemoveAt(i - 1); break; }
                }
            }
        }
    } catch (...) { LogUnknownException(__LINE__); }
    g_e3p.backBtn = nullptr;
}

// 弹层内产品返回按钮：下钻深度 ≥2 时显示；点击 = GoToSubLevel 重绑定上一级
static void E3pModalTick() {
    if (!g_e3p.nativeMode) return;
    auto modal = E3pFindModal();
    bool vis = modal ? E3pModalVisible(modal) : false;
    if (!vis) {
        if (!g_e3p.drill.empty()) E3pResetDrill();
        if (g_e3p.backBtn) E3pRemoveBackBtn();
        return;
    }
    if (g_e3p.drill.size() < 2) {
        if (g_e3p.backBtn) E3pRemoveBackBtn();
        return;
    }
    if (g_e3p.backBtn && g_e3p.backBtnModal == winrt::get_abi(modal)) return; // 已注入
    E3pRemoveBackBtn();
    wuxc::Panel host{nullptr};
    {
        std::vector<wux::DependencyObject> st{modal};
        int vis2 = 0;
        while (!st.empty() && vis2 < 600 && !host) {
            auto n = st.back(); st.pop_back(); vis2++;
            if (!n) continue;
            if (n.try_as<wuxc::Button>()) {
                wux::DependencyObject par{nullptr};
                try { par = wuxm::VisualTreeHelper::GetParent(n); } catch (...) {}
                if (par) host = par.try_as<wuxc::Panel>();
                break;
            }
            int c = 0; try { c = wuxm::VisualTreeHelper::GetChildrenCount(n); } catch (...) {}
            for (int i = c - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(n, i); if (ch) st.push_back(ch); } catch (...) {} }
        }
    }
    if (!host) { Log(L"[e3p.nav] back anchor not found (depth=%u)", (unsigned)g_e3p.drill.size()); return; }
    try {
        wuxc::Button btn;
        btn.Width(36);
        btn.Height(36);
        btn.VerticalAlignment(wux::VerticalAlignment::Center);
        wuxc::FontIcon fi;
        fi.FontFamily(wuxm::FontFamily(L"Segoe Fluent Icons"));
        fi.Glyph(L"\uE72B");
        fi.FontSize(14);
        btn.Content(fi);
        btn.Click([](wf::IInspectable const&, wux::RoutedEventArgs const&) { E3pGoUp(); });
        host.Children().InsertAt(1, btn);
        g_e3p.backBtn = btn;
        g_e3p.backBtnModal = winrt::get_abi(modal);
        Log(L"[e3p.nav] product back button injected modal=%p depth=%u", winrt::get_abi(modal), (unsigned)g_e3p.drill.size());
    } catch (hresult_error const& e) { Log(L"[e3p.nav] inject hresult 0x%08X", (unsigned)e.code().value); }
    catch (...) { LogUnknownException(__LINE__); }
}

static void E3pGoUp() {
    if (g_e3p.drill.size() < 2) return;
    auto parent = g_e3p.drill[g_e3p.drill.size() - 2];
    void* utc = g_e3p.lastUtcSelf;
    void* allApps = ReadGlobalPtr(RVA_GLOBAL_ALLAPPS);
    if (!utc || !allApps) { Log(L"[e3p.back] missing utc/allApps -> ignored"); return; }
    g_e3p.drill.pop_back();
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        PanelNavBack(g_nav, g_cfg);
    }
    HSTRING hd = nullptr;
    if (FAILED(WindowsCreateString(parent.second.c_str(), (UINT32)parent.second.size(), &hd))) return;
    void* fn = g_base ? (BYTE*)g_base + RVA_UTC_GOTO_SUBLEVEL : nullptr;
    Log(L"[e3p.back] up to '%ls' key=%ls utc=%p allApps=%p depth->%u", parent.second.c_str(), parent.first.c_str(), utc, allApps, (unsigned)g_e3p.drill.size());
    if (fn) ((E3pGoToSubLevelFn)fn)(utc, allApps, hd);
    WindowsDeleteString(hd);
    if (g_e3p.drill.size() < 2 && g_e3p.backBtn) E3pRemoveBackBtn();
}

static void E3pDiag() {
    Log(L"[e3p.diag] nativeMode=%d suites=%d wraps=%d drill=%u lastUtc=%p backBtn=%d pending=%d",
        g_e3p.nativeMode ? 1 : 0, (int)g_e3p.suites.size(), (int)g_e3p.wraps.size(), (unsigned)g_e3p.drill.size(),
        g_e3p.lastUtcSelf, g_e3p.backBtn ? 1 : 0, (int)g_e3p.pendingRelease.size());
    for (auto const& kv : g_e3p.suites)
        Log(L"[e3p.diag] suite key=%ls gen=%llu suite=%p display='%ls' sig=%.120ls", kv.first.c_str(), (unsigned long long)kv.second.gen, winrt::get_abi(kv.second.suite), kv.second.display.c_str(), kv.second.sig.c_str());
    for (size_t i = 0; i < g_e3p.drill.size(); i++)
        Log(L"[e3p.diag] drill[%d] key=%ls display='%ls'", (int)i, g_e3p.drill[i].first.c_str(), g_e3p.drill[i].second.c_str());
}

static void E3pTestGoto(std::wstring const& display) {
    void* utc = g_e3p.lastUtcSelf;
    void* allApps = ReadGlobalPtr(RVA_GLOBAL_ALLAPPS);
    if (!utc || !allApps) { Log(L"[e3p] goto test: missing utc=%p allApps=%p", utc, allApps); return; }
    HSTRING hd = nullptr;
    if (FAILED(WindowsCreateString(display.c_str(), (UINT32)display.size(), &hd))) return;
    void* fn = g_base ? (BYTE*)g_base + RVA_UTC_GOTO_SUBLEVEL : nullptr;
    Log(L"[e3p] goto test display='%ls' utc=%p allApps=%p fn=%p", display.c_str(), utc, allApps, fn);
    if (fn) ((E3pGoToSubLevelFn)fn)(utc, allApps, hd);
    WindowsDeleteString(hd);
}

static void PanelLayerApply() {
    if (!g_pl.attached || !g_pl.grid) return;
    if (Spike3cArmed()) { Fix3cApplyView(); return; }
    std::wstring cur, root;
    bool canBack = false;
    std::wstring curName;
    std::vector<PanelCardData> cardData;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        cur = PanelNavCurrent(g_nav);
        root = g_nav.rootKey;
        canBack = PanelNavCanGoBack(g_nav);
        if (cur.empty()) return;
        curName = CurrentDisplayNameFor(cur);
        for (auto const& ck : ChildKeysOf(g_cfg, cur)) {
            PanelCardData cd;
            cd.key = ck;
            cd.name = CurrentDisplayNameFor(ck);
            for (AppId id : DesiredAppIdsForLocked(ck)) {
                if (cd.glyphs.size() >= 4) break;
                auto const* e = g_appRegistry.FindById(id);
                if (!e || !e->present || e->name.empty()) continue;
                cd.glyphs.push_back(e->name.substr(0, 1));
            }
            cardData.push_back(std::move(cd));
        }
    }
    try { if (g_pl.title) g_pl.title.Text(curName); } catch (...) { LogUnknownException(__LINE__); }
    try { g_pl.backBtn.Visibility(canBack ? wux::Visibility::Visible : wux::Visibility::Collapsed); } catch (...) { LogUnknownException(__LINE__); }
    try {
        g_pl.cards.Children().Clear();
        g_pl.layer.Visibility(canBack ? wux::Visibility::Visible : wux::Visibility::Collapsed);
        if (g_pl.marginSaved) g_pl.grid.Margin(g_pl.origMargin);
    } catch (...) { LogUnknownException(__LINE__); }

    // ItemsSource: root -> restored native source; child -> that child's hidden group Apps
    try {
        if (cur == root) {
            if (g_pl.swapped && g_pl.savedSource) {
                g_pl.grid.ItemsSource(g_pl.savedSource);
                g_pl.swapped = false;
                Log(L"[nav] items restored to root source");
            }
        } else {
            wf::IInspectable childApps{nullptr};
            {
                std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                auto it = g_customGroups.find(cur);
                if (it != g_customGroups.end() && it->second && g_getApps) {
                    void* raw = nullptr;
                    if (g_getApps(winrt::get_abi(it->second), &raw) == 0 && raw) winrt::attach_abi(childApps, raw);
                }
            }
            if (childApps) {
                if (!g_pl.swapped) {
                    g_pl.savedSource = g_pl.grid.ItemsSource();
                    g_pl.swapped = true;
                }
                g_pl.grid.ItemsSource(childApps);
                Log(L"[nav] items switched to child App list key=%ls", cur.c_str());
            } else {
                Log(L"[nav] child group Apps unavailable key=%ls", cur.c_str());
            }
        }
    } catch (hresult_error const& e) {
        Log(L"[nav] items switch hresult 0x%08X", (unsigned)e.code().value);
    } catch (...) { LogUnknownException(__LINE__); }
    // spike3c: old spike2/spike3 auto experiments disabled
    g_pl.renderedKey = cur;
    size_t glyphTotal = 0;
    for (auto const& cd : cardData) glyphTotal += cd.glyphs.size();
    Log(L"[nav] apply cur=%ls depth=%d cards=%d glyphs=%d canBack=%d", cur.c_str(), (int)PanelNavDepth(g_nav), (int)cardData.size(), (int)glyphTotal, canBack ? 1 : 0);
}

static void PanelLayerDetachUi() {
    if (Spike3cArmed()) Fix3cResetUi();
    SpikeClearCells();
    g_s2 = Spike2State{};
    try {
        if (g_pl.grid) {
            if (g_pl.swapped && g_pl.savedSource) { g_pl.grid.ItemsSource(g_pl.savedSource); }
            if (g_pl.marginSaved) g_pl.grid.Margin(g_pl.origMargin);
        }
        if (g_pl.title && g_pl.titleSaved) g_pl.title.Text(g_pl.origTitle);
        if (g_pl.hostGrid && g_pl.layer) {
            auto kids = g_pl.hostGrid.Children();
            void* labi = winrt::get_abi(g_pl.layer);
            int removed = 0;
            for (uint32_t i = kids.Size(); i > 0; i--) {
                auto k = kids.GetAt(i - 1);
                if (!k) continue;
                // Children() 存的是 UIElement，与 StackPanel 的接口指针不同，必须按同一接口比较后再移除
                auto sp = k.try_as<wuxc::StackPanel>();
                if (sp && winrt::get_abi(sp) == labi) { kids.RemoveAt(i - 1); removed++; }
            }
            Log(L"[nav] layer removed from tree count=%d", removed);
        }
    } catch (...) { LogUnknownException(__LINE__); }
    g_pl = PanelLayerState{};
    Log(L"[nav] layer detached");
}

static void PanelLayerEnter(std::wstring const& childKey) {
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        if (!PanelNavPush(g_nav, g_cfg, childKey)) { Log(L"[nav] enter rejected child=%ls", childKey.c_str()); return; }
        Log(L"[nav] enter child=%ls depth=%d", childKey.c_str(), (int)PanelNavDepth(g_nav));
    }
    // 延迟到当前输入事件处理结束之后再改视觉树（在 Tapped 处理器内同步改 ItemsSource/子元素会触发 XAML 重入崩溃）
    PostUi([]() { PanelLayerApply(); VisualPass(); });
}

static void PanelLayerBack() {
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        if (!PanelNavBack(g_nav, g_cfg)) { Log(L"[nav] back rejected (already at root)"); return; }
        Log(L"[nav] back -> %ls depth=%d", PanelNavCurrent(g_nav).c_str(), (int)PanelNavDepth(g_nav));
    }
    PostUi([]() { PanelLayerApply(); VisualPass(); });
}

static void PanelLayerTick() {
    if (g_state.load(std::memory_order_acquire) != (int)DllState::Running) return;
    Fix3cTickPendingRelease();
    E1TickDeferred();
    E3pTickRelease();
    if (g_e3p.nativeMode) { try { E3pModalTick(); } catch (...) { LogUnknownException(__LINE__); } }
    bool navActive = false;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        navActive = g_nav.active;
    }
    if (!navActive) {
        if (g_pl.attached) PanelLayerDetachUi();
        return;
    }
    if (!g_menuVisible) {
        if (g_pl.attached) PanelLayerDetachUi();
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            PanelNavReset(g_nav);
        }
        Log(L"[nav] panel closed -> nav reset");
        return;
    }
    if (g_pl.attached) {
        if (Spike3cArmed() && !Fix3cPanelAlive()) {
            Log(L"[fix.panel] panel no longer attached to window -> detach + nav reset");
            PanelLayerDetachUi();
            { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); PanelNavReset(g_nav); }
            return;
        }
        std::wstring cur;
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            cur = PanelNavCurrent(g_nav);
        }
        if (cur.empty()) return;
        if (g_pl.refreshPending || cur != g_pl.renderedKey) {
            bool wasPending = g_pl.refreshPending;
            g_pl.refreshPending = false;
            if (wasPending) g_fix.dirty = true; // 配置/数据变更后必须重建当前视图（此前 refreshPending 在 Apply 前被清零导致不重建）
            PanelLayerApply();
        } else {
            // spike3c: old spike2 cell injection disabled
        }
        return;
    }
    std::wstring rootKey;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        rootKey = g_nav.rootKey;
    }
    if (rootKey.empty()) return;
    PanelLayerInfo info = FindPanelLayerInfo(rootKey);
    if (!info.found) return;

    if (Spike3cArmed()) {
        g_pl.grid = info.grid;
        g_pl.host = info.host;
        g_pl.hostGrid = info.host.try_as<wuxc::Grid>();
        g_pl.title = info.title;
        if (info.title) { try { g_pl.origTitle = std::wstring(info.title.Text()); g_pl.titleSaved = true; } catch (...) {} }
        try { g_pl.origMargin = info.grid.Margin(); g_pl.marginSaved = true; } catch (...) {}
        std::wstring curKey;
        { std::lock_guard<std::recursive_mutex> lk(g_cfgMu); curKey = PanelNavCurrent(g_nav); }
        g_pl.attached = true;
        g_pl.renderedKey.clear();
        g_pl.refreshPending = true; // 延迟到下一个 UI tick 再建视图/改 ItemsSource（不在原生展开事件里同步改）
        g_fix.dirty = true;
        g_fix.viewKey.clear();
        Log(L"[fix.panel] attached grid=%p host=%p key=%ls title=%d", winrt::get_abi(info.grid), winrt::get_abi(info.host), curKey.c_str(), info.title ? 1 : 0);
        return;
    }

    wuxc::StackPanel layer;
    layer.Orientation(wuxc::Orientation::Horizontal);
    layer.HorizontalAlignment(wux::HorizontalAlignment::Center);
    layer.VerticalAlignment(wux::VerticalAlignment::Top);
    layer.Margin(wux::Thickness{0, 8, 0, 0});
    layer.Spacing(10);
    wuxc::Button back;
    back.Width(36);
    back.Height(36);
    back.VerticalAlignment(wux::VerticalAlignment::Center);
    back.Visibility(wux::Visibility::Collapsed);
    wuxc::FontIcon fi;
    fi.FontFamily(wuxm::FontFamily(L"Segoe Fluent Icons"));
    fi.Glyph(L"\uE72B");
    fi.FontSize(14);
    back.Content(fi);
    back.Click([](wf::IInspectable const&, wux::RoutedEventArgs const&) { PanelLayerBack(); });
    wuxc::StackPanel cards;
    cards.Orientation(wuxc::Orientation::Horizontal);
    cards.Spacing(12);
    cards.VerticalAlignment(wux::VerticalAlignment::Center);
    layer.Children().Append(back);
    layer.Children().Append(cards);

    auto hg = info.host.try_as<wuxc::Grid>();
    if (!hg) { Log(L"[nav] host is not a Grid; layer skipped"); return; }
    try { hg.Children().Append(layer); } catch (...) { LogUnknownException(__LINE__); return; }

    g_pl.grid = info.grid;
    g_pl.host = info.host;
    g_pl.hostGrid = hg;
    g_pl.title = info.title;
    if (info.title) { try { g_pl.origTitle = std::wstring(info.title.Text()); g_pl.titleSaved = true; } catch (...) {} }
    try { g_pl.origMargin = info.grid.Margin(); g_pl.marginSaved = true; } catch (...) {}
    g_pl.layer = layer;
    g_pl.backBtn = back;
    g_pl.cards = cards;
    g_pl.attached = true;
    Log(L"[nav] layer attached root=%ls", rootKey.c_str());
    PanelLayerApply();
}

static void PanelLayerMarkDirty() {
    // 只置脏标记；由 Tick（UI 线程）在事件处理结束后刷新，避免在菜单/对话框回调里同步改视觉树
    g_pl.refreshPending = true;
}

static void PanelLayerRequestRefresh() {
    g_pl.refreshPending = true;
    try { PanelLayerTick(); } catch (hresult_error const& e) { Log(L"[nav] refresh hresult 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
}

struct HitInfo {
    wux::FrameworkElement card{nullptr};
    void* groupAbi = nullptr;
    std::wstring key;
    std::wstring appName;
    bool suiteCard = false;
};
static bool ResolveHit(wux::DependencyObject start, HitInfo& hi) {
    wux::DependencyObject cur = start;
    std::wstring chain;
    for (int depth = 0; depth < 80 && cur; depth++) {
        std::wstring cls = ClassOfObj(cur);
        if (depth < 16) { if (!chain.empty()) chain += L" > "; chain += cls; }
        if (auto fe = cur.try_as<wux::FrameworkElement>()) {
            auto dc = fe.DataContext();
            if (dc) {
                std::wstring dcls = ClassOfObj(dc);
                if (IsTileClass(dcls)) {
                    if (hi.appName.empty()) hi.appName = GetAppNameByClass(winrt::get_abi(dc), dcls);
                } else if (dcls == L"StartMenu.AllAppsGroupViewModel") {
                    if (!hi.groupAbi && !hi.suiteCard) {
                        hi.groupAbi = winrt::get_abi(dc);
                        hi.card = fe;
                    }
                } else if (dcls == L"StartMenu.AllAppsSuiteViewModel") {
                    if (!hi.suiteCard && !hi.groupAbi) {
                        void* unk = Fix3cCanonicalUnk(winrt::get_abi(dc));
                        std::wstring sk;
                        if (unk) { sk = Fix3cKeyByUnkStr(unk); Fix3cRelAbi(unk); }
                        if (!sk.empty()) {
                            hi.suiteCard = true;
                            hi.groupAbi = winrt::get_abi(dc);
                            hi.key = sk;
                            hi.card = fe;
                        }
                    }
                }
            }
        }
        if (cls == L"StartMenu.CategoryControl") {
            if (auto fe = cur.try_as<wux::FrameworkElement>()) {
                auto dc = fe.DataContext();
                if (dc && ClassOfObj(dc) == L"StartMenu.AllAppsGroupViewModel") {
                    hi.groupAbi = winrt::get_abi(dc);
                    hi.card = fe;
                }
            }
            break;
        }
        if (hi.groupAbi && cls == L"Windows.UI.Xaml.Controls.GridViewItem") break;
        try { cur = wuxm::VisualTreeHelper::GetParent(cur); } catch (...) { cur = nullptr; }
    }
    if (!hi.groupAbi) { Log(L"[hit] miss chain=%ls", chain.c_str()); return false; }
    if (!hi.suiteCard && hi.key.empty()) {
        hi.key = KeyFromGroupVmAbi(hi.groupAbi);
    }
    if (hi.key.empty() && Spike3cArmed()) {
        // 分类面板内的普通应用磁贴：其所属分类即当前导航分类（不是“第一个分类”）
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        if (g_nav.active) hi.key = PanelNavCurrent(g_nav);
    }
    return !hi.key.empty();
}

// ---------- 原生磁贴菜单增强 ----------
// 磁贴右键的原生菜单（固定到“开始”屏幕 / 以管理员身份运行 / 打开文件位置 / 固定到任务栏 / 卸载 / 最近…）
// 由 CategoryControl / AllAppsControl 的 OnContextRequested → StartMenu 内部 CreateMenuFlyout 构建。
// 这里不再拦截磁贴右键：让原生照常弹出，并在 CreateMenuFlyout 返回时给该 MenuFlyout 追加
// 一个「w11cat 分类管理」二级菜单 —— 原生项（如以管理员身份运行）与扩展项同时可用。
struct NativeMenuCtx {
    std::wstring appName;
    std::wstring key;
    uint64_t untilMs = 0;
    bool active = false;
};
static std::mutex g_nativeMenuMu;
static NativeMenuCtx g_nativeMenuCtx;

static void ArmNativeMenuCtx(std::wstring const& key, std::wstring const& appName) {
    if (key.empty() || appName.empty()) return;
    std::lock_guard<std::mutex> lk(g_nativeMenuMu);
    g_nativeMenuCtx.appName = appName;
    g_nativeMenuCtx.key = key;
    g_nativeMenuCtx.untilMs = GetTickCount64() + 2500;
    g_nativeMenuCtx.active = true;
}

// 从被点击的视觉节点向上找磁贴 ViewModel（DataContext 或容器 Content），返回应用显示名
static std::wstring ResolveTileAppName(wux::DependencyObject start) {
    wux::DependencyObject cur = start;
    for (int depth = 0; depth < 80 && cur; depth++) {
        if (auto fe = cur.try_as<wux::FrameworkElement>()) {
            auto dc = fe.DataContext();
            if (dc) {
                std::wstring dcls = ClassOfObj(dc);
                if (IsTileClass(dcls)) {
                    std::wstring nm = GetAppNameByClass(winrt::get_abi(dc), dcls);
                    if (!nm.empty()) return nm;
                }
            }
        }
        if (auto cc = cur.try_as<wuxc::ContentControl>()) {
            auto c = cc.Content();
            if (c) {
                std::wstring ccls = ClassOfObj(c);
                if (IsTileClass(ccls)) {
                    std::wstring nm = GetAppNameByClass(winrt::get_abi(c), ccls);
                    if (!nm.empty()) return nm;
                }
            }
        }
        try { cur = wuxm::VisualTreeHelper::GetParent(cur); } catch (...) { cur = nullptr; }
    }
    return L"";
}

static bool ClassEndsWith(std::wstring const& cls, wchar_t const* suffix) {
    size_t n = wcslen(suffix);
    return cls.size() >= n && cls.compare(cls.size() - n, n, suffix) == 0;
}
// 是否位于「全部」区域（「全部」标题下的应用/类别网格）。
// 「已固定」「最近使用」也有 GridView+SemanticZoom 祖先，靠元素类名/ItemsSource 都区分不开
// （原生把集合包了一层）。这里做两步判定：
// 是否位于「全部」区域（「全部」标题下的应用/类别网格空白处）。
// 实测（26H2）：整个开始菜单内容区共享同一个 GridView（尺寸覆盖整个内容区），
// 「已固定」「最近使用」的标题/空白也挂在这个 GridView 内部的项容器（GridViewItem/ContentControl）里，
// 所以只看「祖先里有 GridView」或「网格边界矩形」都区分不开。可靠特征：
//   1) 祖先 GridView 的 Items[0] 与原生 CategorizedGroups[0] 是同一个 group VM（确认是类别卡片网格）；
//   2) 从源元素到该 GridView 的链路上没有经过 ContentControl（项容器）——
//      「已固定」「最近使用」的点击都落在项容器内，而「全部」卡片间隙/空白直接命中 GridView 模板面板。
static bool IsInAllAppsArea(wux::DependencyObject start, std::wstring* chain = nullptr) {
    void* firstGroupAbi = nullptr;
    {
        void* allApps = ReadGlobalPtr(RVA_GLOBAL_ALLAPPS);
        if (allApps && g_getCatGroups) {
            void* v = nullptr;
            if (g_getCatGroups(allApps, &v) == 0 && v) {
                wf::IInspectable insp{nullptr};
                winrt::attach_abi(insp, v);
                auto vec = insp.try_as<wfc::IVector<wf::IInspectable>>();
                if (vec && vec.Size() > 0) firstGroupAbi = winrt::get_abi(vec.GetAt(0));
            }
        }
    }
    wux::DependencyObject cur = start;
    bool inItemContainer = false;
    for (int d = 0; d < 80 && cur; d++) {
        std::wstring cls = ClassOfObj(cur);
        if (chain) {
            if (!chain->empty()) *chain += L" < ";
            *chain += cls;
        }
        if (cls == L"Windows.UI.Xaml.Controls.ContentControl") inItemContainer = true;
        if (ClassEndsWith(cls, L".GridView")) {
            void* item0 = nullptr;
            uint32_t count = 0;
            std::wstring item0Cls;
            try {
                if (auto ic = cur.try_as<wuxc::ItemsControl>()) {
                    auto items = ic.Items();
                    if (items) {
                        count = items.Size();
                        if (count > 0) {
                            auto first = items.GetAt(0);
                            item0 = winrt::get_abi(first);
                            item0Cls = ClassOfObj(first);
                        }
                    }
                }
            } catch (...) { LogUnknownException(__LINE__); }
            bool identity = (item0 && firstGroupAbi && item0 == firstGroupAbi);
            bool ok = identity && !inItemContainer;
            Log(L"[ctx] gridview count=%u item0cls=%ls identity=%d inItemContainer=%d -> allapps=%d", count, item0Cls.c_str(), identity ? 1 : 0, inItemContainer ? 1 : 0, ok ? 1 : 0);
            if (ok) return true;
        }
        if (cls == L"StartMenu.StartHome") break;
        try { cur = wuxm::VisualTreeHelper::GetParent(cur); } catch (...) { break; }
    }
    return false;
}

// CreateMenuFlyout：StartMenu 内部构建原生右键菜单的帮手（RVA 0x213560）。
// 调用约定：rcx = MenuFlyout 返回槽（sret），其后为原生参数；返回值为该槽地址。
using CreateMenuFlyoutFn = void* (__stdcall*)(void*, void*, void*, void*, void*, void*, void*, void*);
static CreateMenuFlyoutFn g_createMenuFlyoutOrig = nullptr;

static void* __stdcall CreateMenuFlyout_Hook(void* out, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7, void* a8) {
    HookCallScope scope;
    if (!g_createMenuFlyoutOrig) return nullptr;
    if (!scope.running) return g_createMenuFlyoutOrig(out, a2, a3, a4, a5, a6, a7, a8);
    w11perf::Add("hook.menuFlyout.calls", 1);
    void* ret = g_createMenuFlyoutOrig(out, a2, a3, a4, a5, a6, a7, a8);
    w11perf::Scope hookScope("hook.menuFlyout.extra");
    NativeMenuCtx ctx;
    {
        std::lock_guard<std::mutex> lk(g_nativeMenuMu);
        if (g_nativeMenuCtx.active && GetTickCount64() <= g_nativeMenuCtx.untilMs) {
            ctx = g_nativeMenuCtx;
            g_nativeMenuCtx.active = false;
        }
    }
    if (!ctx.appName.empty() && out) {
        try {
            void* abi = *(void**)out;
            if (abi) {
                wf::IInspectable insp{nullptr};
                winrt::copy_from_abi(insp, abi);
                auto mf = insp.try_as<wuxc::MenuFlyout>();
                if (mf) {
                    mf.Items().Append(wuxc::MenuFlyoutSeparator());
                    // 顶层子菜单 1：将「app」移动到（分类平铺，系统 XAML 不支持二级嵌套子菜单）
                    {
                        wuxc::MenuFlyoutSubItem moveSub;
                        moveSub.Text(L"将「" + ctx.appName + L"」移动到");
                        AppendMoveTargetItems(moveSub.Items(), ctx.key, ctx.appName);
                        if (moveSub.Items().Size() > 0) mf.Items().Append(moveSub);
                    }
                    // 顶层子菜单 2：w11cat 分类管理
                    {
                        wuxc::MenuFlyoutSubItem root;
                        root.Text(L"w11cat 分类管理");
                        AppendCategoryActions(root.Items(), ctx.key, ctx.appName, false, false);
                        mf.Items().Append(root);
                    }
                    Log(L"[menu] native menu += w11cat submenus app='%ls' key=%ls items=%u", ctx.appName.c_str(), ctx.key.c_str(), mf.Items().Size());
                }
            }
        } catch (hresult_error const& e) {
            hookScope.fail();
            Log(L"[menu] augment failed 0x%08X %ls", (unsigned)e.code().value, e.message().c_str());
        } catch (...) {
            hookScope.fail();
            Log(L"[menu] augment failed (unknown exception)");
        }
    }
    return ret;
}

// 通用：处理「磁贴网格」类控件的右键请求 —— 只登记上下文，让原生照常弹菜单，
// 之后 CreateMenuFlyout 钩子会追加二级菜单。
static void HandleGridCtx(wchar_t const* tag, void* argsPtr) {
    w11perf::Scope ctxScope("hook.gridCtx");
    try {
        void* a0 = argsPtr ? *(void**)argsPtr : nullptr;
        wuxi::ContextRequestedEventArgs args{nullptr};
        if (a0) {
            wf::IInspectable ai{nullptr};
            winrt::copy_from_abi(ai, a0);
            try { args = ai.try_as<wuxi::ContextRequestedEventArgs>(); } catch (...) { LogUnknownException(__LINE__); }
        }
        if (args) {
            auto src = args.OriginalSource();
            auto srcDo = src ? src.try_as<wux::DependencyObject>() : nullptr;
            std::wstring app = srcDo ? ResolveTileAppName(srcDo) : L"";
            Log(L"[ctx] %ls src=%p class=%ls app='%ls'", tag, winrt::get_abi(src), ClassOfObj(src).c_str(), app.c_str());
            if (!app.empty()) {
                std::wstring key;
                {
                    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                    key = EffectiveDestByName(g_cfg, g_appRegistry, app);
                }
                if (!key.empty()) ArmNativeMenuCtx(key, app);
            }
        }
    } catch (hresult_error const& e) {
        ctxScope.fail();
        Log(L"[ctx] %ls hook hresult 0x%08X", tag, (unsigned)e.code().value);
    } catch (...) {
        ctxScope.fail();
        LogUnknownException(__LINE__);
    }
}

// AllAppsControl::OnContextRequested（RVA 0xE4BF0）：展开分类后的磁贴网格右键。
static void __cdecl AllAppsCtx_Hook(void* self, void* senderPtr, void* argsPtr) {
    HookCallScope scope;
    if (!scope.running || !g_allAppsCtxOrig) {
        if (g_allAppsCtxOrig) g_allAppsCtxOrig(self, senderPtr, argsPtr);
        return;
    }
    w11perf::Add("hook.allAppsCtx.calls", 1);
    HandleGridCtx(L"allapps", argsPtr);
    g_allAppsCtxOrig(self, senderPtr, argsPtr);
}

// UniversalTileContainer::OnContextRequested（RVA 0x1F0310）：分类展开面板中的磁贴右键。
static void __cdecl UnivTileCtx_Hook(void* self, void* senderPtr, void* argsPtr) {
    HookCallScope scope;
    if (!scope.running || !g_univTileCtxOrig) {
        if (g_univTileCtxOrig) g_univTileCtxOrig(self, senderPtr, argsPtr);
        return;
    }
    w11perf::Add("hook.univTileCtx.calls", 1);
    HandleGridCtx(L"univtile", argsPtr);
    g_univTileCtxOrig(self, senderPtr, argsPtr);
}

// 从元素（Button 'SeeAllButton' 或其子元素）向上找到 AllAppsGroupViewModel 数据上下文并解析分类 key

// [FIX3C] UniversalTileContainer::OnItemClick（RVA 0x1F2D70，签名 (self, sender, args)）：
// 分类 Suite 的点击由本 DLL 接管（canonical IUnknown 身份 → key → PanelNavPush），不调用原生 GoToSubLevel；
// 普通应用一律交回原生 trampoline（LaunchAsync 等行为不变）。
static void __cdecl UnivTileItemClick_Hook(void* self, void* senderPtr, void* argsPtr) {
    HookCallScope scope;
    if (!scope.running || !g_univTileClickOrig) {
        if (g_univTileClickOrig) g_univTileClickOrig(self, senderPtr, argsPtr);
        return;
    }
    if (g_e3p.nativeMode) {
        // [E3P] Suite 点击完全交还原生（弹层重绑定）；本层仅记录真实对象身份、推进导航栈。
        try {
            void* a0 = argsPtr ? *(void**)argsPtr : nullptr;
            if (a0) {
                wf::IInspectable ai{nullptr};
                winrt::copy_from_abi(ai, a0);
                wuxc::ItemClickEventArgs args{nullptr};
                try { args = ai.try_as<wuxc::ItemClickEventArgs>(); } catch (...) {}
                if (args) {
                    auto item = args.ClickedItem();
                    if (item && ClassOfObj(item) == L"StartMenu.AllAppsSuiteViewModel") {
                        void* unk = Fix3cCanonicalUnk(winrt::get_abi(item));
                        std::wstring key;
                        if (unk) {
                            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                            auto it = g_e3p.byUnk.find(unk);
                            if (it != g_e3p.byUnk.end()) key = it->second;
                            else {
                                auto it2 = g_fix.byUnk.find(unk);
                                if (it2 != g_fix.byUnk.end()) key = it2->second;
                            }
                            if (!key.empty()) {
                                if (g_nav.active) {
                                    bool ok = PanelNavPush(g_nav, g_cfg, key);
                                    if (!ok) Log(L"[e3.click] nav push rejected key=%ls current=%ls", key.c_str(), PanelNavCurrent(g_nav).c_str());
                                }
                                g_e3p.drill.push_back({key, CurrentDisplayNameFor(key)});
                                g_e3p.lastUtcSelf = self;
                            }
                            Fix3cRelAbi(unk);
                        }
                        Log(L"[e3.click] suite key=%ls abi=%p depth=%u utc=%p", key.c_str(), winrt::get_abi(item), (unsigned)g_e3p.drill.size(), self);
                    }
                }
            }
        } catch (hresult_error const& e) {
            Log(L"[e3.click] hresult 0x%08X", (unsigned)e.code().value);
        } catch (...) {
            LogUnknownException(__LINE__);
        }
    } else if (Spike3cArmed() && !E1Mode()) {
        try {
            void* a0 = argsPtr ? *(void**)argsPtr : nullptr;
            if (a0) {
                wf::IInspectable ai{nullptr};
                winrt::copy_from_abi(ai, a0);
                wuxc::ItemClickEventArgs args{nullptr};
                try { args = ai.try_as<wuxc::ItemClickEventArgs>(); } catch (...) {}
                if (args) {
                    auto item = args.ClickedItem();
                    if (item) {
                        void* itemAbi = winrt::get_abi(item);
                        std::wstring cls = ClassOfObj(item);
                        void* unk = Fix3cCanonicalUnk(itemAbi);
                        std::wstring key;
                        if (unk) { key = Fix3cKeyByUnkStr(unk); Fix3cRelAbi(unk); }
                        if (!key.empty()) {
                            Log(L"[fix.click] source=suite_click item_class=%ls item=%p unk=%p resolved_key=%ls", cls.c_str(), itemAbi, unk, key.c_str());
                            Fix3cEnterChild(key, L"suite");
                            return; // 已接管：不调用原生 GoToSubLevel/FolderModal
                        }
                        if (cls == L"StartMenu.AllAppsSuiteViewModel") {
                            Log(L"[fix.click] stale/unknown suite item=%p class=%ls -> ignored (no fallback)", itemAbi, cls.c_str());
                            return;
                        }
                        Log(L"[fix.click] source=native_click item_class=%ls -> native trampoline", cls.c_str());
                    }
                }
            }
        } catch (hresult_error const& e) {
            Log(L"[fix.click] hresult 0x%08X", (unsigned)e.code().value);
        } catch (...) {
            LogUnknownException(__LINE__);
        }
    } else if (E1Mode()) {
        try {
            void* a0 = argsPtr ? *(void**)argsPtr : nullptr;
            if (a0) {
                wf::IInspectable ai{nullptr};
                winrt::copy_from_abi(ai, a0);
                wuxc::ItemClickEventArgs args{nullptr};
                try { args = ai.try_as<wuxc::ItemClickEventArgs>(); } catch (...) {}
                if (args) {
                    auto item = args.ClickedItem();
                    if (item) Log(L"[e1] itemclick -> native trampoline class=%ls abi=%p", ClassOfObj(item).c_str(), winrt::get_abi(item));
                }
            }
        } catch (...) {}
    }
    g_univTileClickOrig(self, senderPtr, argsPtr);
}

static std::wstring ResolveGroupKeyFromElement(void* abiPtr) {
    if (!abiPtr) return L"";
    wux::DependencyObject cur{nullptr};
    try { cur = Borrow<wux::DependencyObject>(abiPtr); } catch (...) { return L""; }
    for (int d = 0; d < 16 && cur; d++) {
        if (auto fe = cur.try_as<wux::FrameworkElement>()) {
            auto dc = fe.DataContext();
            if (dc && ClassOfObj(dc) == L"StartMenu.AllAppsGroupViewModel") {
                std::wstring k = KeyFromGroupVmAbi(winrt::get_abi(dc));
                if (!k.empty()) return k;
            }
        }
        try { cur = wuxm::VisualTreeHelper::GetParent(cur); } catch (...) { cur = nullptr; }
    }
    return L"";
}

// CategoryControl::SeeAllButtonTapped（RVA 0x1213B0）：指针点击/触摸分类卡片底部标签。
// 原生实现：先调用 OnCategoryOpened(this) 展开分类，再把 TappedRoutedEventArgs.Handled 置 true。
// 现在改为：点击标签文字直接打开该分类的「重命名分类」对话框，不再展开分类（不调用原函数）。
// 展开分类仍可用：卡片右键菜单「打开分类」、卡片右下角「更多」堆叠方块（原生）、键盘激活标签（SeeAllButtonClicked 原生保留）。
static void __cdecl SeeAllTapped_Hook(void* self, void* senderPtr, void* argsPtr) {
    HookCallScope scope;
    if (!scope.running) {
        if (g_seeAllTappedOrig) g_seeAllTappedOrig(self, senderPtr, argsPtr);
        return;
    }
    w11perf::Add("hook.seeAllTapped.calls", 1);
    {
    w11perf::Scope extraScope("hook.seeAllTapped.extra");
    try {
        void* s0 = senderPtr ? *(void**)senderPtr : nullptr;
        std::wstring key = ResolveGroupKeyFromElement(s0);
        if (!key.empty()) {
            RecordCcImpl(key, self, nullptr, L"tap");   // 记录 key -> CategoryControl 实现对象 this
            // 标记事件已处理：阻止同一 Tapped 继续冒泡触发展开/其他处理器
            try {
                void* a0 = argsPtr ? *(void**)argsPtr : nullptr;
                auto args = Borrow<wuxi::TappedRoutedEventArgs>(a0);
                if (args) args.Handled(true);
            } catch (hresult_error const& e) { Log(L"[label] handled hr 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
            Log(L"[label] tap on category label -> rename dialog key=%ls", key.c_str());
            PostUi([key]() { ShowRenameDialog(key); });
            return;
        }
        Log(L"[label] tap on category label: key unresolved, fallback to native");
    } catch (hresult_error const& e) {
        extraScope.fail();
        Log(L"[label] hook hresult 0x%08X", (unsigned)e.code().value);
    } catch (...) {
        extraScope.fail();
        LogUnknownException(__LINE__);
    }
    }
    if (g_seeAllTappedOrig) g_seeAllTappedOrig(self, senderPtr, argsPtr);
}

// CategoryControl::OnApplyTemplate（RVA 0x11D01C）：卡片模板应用时记录 key -> 实现对象 this。
// CategoryControl 是 C++/WinRT 可组合类型，实现对象 [this+8] 是其内部 XAML FrameworkElement 对象
// （原生 OnCategoryOpened 也是读 [this+8] 取 DataContext），借它拿到 AllAppsGroupViewModel 并解析 key。
static void __cdecl ApplyTpl_Hook(void* self, void* a2, void* a3) {
    HookCallScope scope;
    if (g_applyTplOrig) g_applyTplOrig(self, a2, a3);
    if (!scope.running) return;
    w11perf::Add("hook.applyTpl.calls", 1);
    w11perf::Scope extraScope("hook.applyTpl.extra");
    try {
        std::wstring k = KeyFromCategoryImpl(self);
        if (!k.empty()) {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            auto it = g_ccImplByKey.find(k);
            if (it == g_ccImplByKey.end() || it->second != self) {
                g_ccImplByKey[k] = self;
                Log(L"[card] impl mapped key=%ls impl=%p (apply)", k.c_str(), self);
            }
            // Template reapplied: drop cached label/badge elements for this card.
            g_cardTreeCache.erase(k);
        } else {
            // 新卡片模板应用时 DataContext 往往尚未绑定：先挂起，等右键菜单/展开时再解析（重开开始菜单后靠它恢复映射）
            RecordCcPending(self);
        }
    } catch (...) { extraScope.fail(); LogUnknownException(__LINE__); }
}

static void __cdecl CategoryCtx_Hook(void* self, void* senderPtr, void* argsPtr) {
    HookCallScope scope;
    if (!scope.running) {
        if (g_ccCtxOrig) g_ccCtxOrig(self, senderPtr, argsPtr);
        return;
    }
    w11perf::Add("hook.categoryCtx.calls", 1);
    bool handled = false;
    {
    w11perf::Scope extraScope("hook.categoryCtx.extra");
    try {
        void* s0 = senderPtr ? *(void**)senderPtr : nullptr;
        void* a0 = argsPtr ? *(void**)argsPtr : nullptr;
        wux::UIElement sender{nullptr};
        if (s0) {
            wf::IInspectable insp{nullptr};
            winrt::copy_from_abi(insp, s0);
            try { sender = insp.try_as<wux::UIElement>(); } catch (...) { LogUnknownException(__LINE__); }
        }
        wuxi::ContextRequestedEventArgs args{nullptr};
        if (a0) {
            wf::IInspectable ai{nullptr};
            winrt::copy_from_abi(ai, a0);
            try { args = ai.try_as<wuxi::ContextRequestedEventArgs>(); } catch (...) { LogUnknownException(__LINE__); }
        }
        Log(L"[ctx] cc sender=%p class=%ls args=%p", winrt::get_abi(sender), ClassOfObj(sender).c_str(), winrt::get_abi(args));
        if (sender && args) {
            HitInfo hi;
            bool hit = ResolveHit(sender, hi);
            Log(L"[ctx] cc hit=%d key='%ls' app='%ls' card=%p", hit ? 1 : 0, hi.key.c_str(), hi.appName.c_str(), winrt::get_abi(hi.card));
            if (hit && self) {   // 记录 key -> CategoryControl 实现对象 this（「打开分类」菜单项用）
                RecordCcImpl(hi.key, self, winrt::get_abi(hi.card), L"ctx");
            }
            if (hit) {
                if (!hi.appName.empty()) {
                    // 磁贴：交给原生菜单（以管理员身份运行 / 打开文件位置 / 卸载…），并登记以便追加二级菜单
                    ArmNativeMenuCtx(hi.key, hi.appName);
                } else {
                    args.Handled(true);
                    wf::Point pt{0, 0};
                    try { args.TryGetPosition(sender, pt); } catch (...) { LogUnknownException(__LINE__); }
                    if (auto fe = sender.try_as<wux::FrameworkElement>()) {
                        handled = true;
                        auto key = hi.key;
                        PostUi([fe, pt, key]() { ShowCardMenu(fe, pt, key, L""); });
                    }
                }
            }
        }
    } catch (hresult_error const& e) {
        extraScope.fail();
        Log(L"[ctx] category hook hresult 0x%08X", (unsigned)e.code().value);
    } catch (...) {
        extraScope.fail();
        LogUnknownException(__LINE__);
    }
    }
    if (!handled && g_ccCtxOrig) g_ccCtxOrig(self, senderPtr, argsPtr);
}

static void __cdecl FrameCtx_Hook(void* self, void* senderPtr, void* argsPtr) {
    HookCallScope scope;
    if (!scope.running) {
        if (g_frameCtxOrig) g_frameCtxOrig(self, senderPtr, argsPtr);
        return;
    }
    w11perf::Add("hook.frameCtx.calls", 1);
    bool handled = false;
    {
    w11perf::Scope extraScope("hook.frameCtx.extra");
    Log(L"[ctx] frame hook self=%p senderPtr=%p argsPtr=%p", self, senderPtr, argsPtr);
    try {
        void* argsAbi = argsPtr ? *(void**)argsPtr : nullptr;
        if (argsAbi) {
            wuxi::ContextRequestedEventArgs args{nullptr};
            {
                wf::IInspectable ai{nullptr};
                winrt::copy_from_abi(ai, argsAbi);
                try { args = ai.try_as<wuxi::ContextRequestedEventArgs>(); } catch (...) { LogUnknownException(__LINE__); }
            }
            auto src = args ? args.OriginalSource() : nullptr;
            auto srcDo = src ? src.try_as<wux::DependencyObject>() : nullptr;
            Log(L"[ctx] frame src=%p class=%ls do=%p", winrt::get_abi(src), ClassOfObj(src).c_str(), winrt::get_abi(srcDo));
            if (srcDo) {
                HitInfo hi;
                bool hit = ResolveHit(srcDo, hi);
                Log(L"[ctx] frame hit=%d key='%ls' app='%ls' card=%p", hit ? 1 : 0, hi.key.c_str(), hi.appName.c_str(), winrt::get_abi(hi.card));
                if (hit && hi.card) {
                    if (!hi.appName.empty()) {
                        // 磁贴：交给原生菜单，登记上下文以便追加二级菜单
                        ArmNativeMenuCtx(hi.key, hi.appName);
                    } else {
                        // 若此前记录过「内部 XAML 对象 -> CategoryControl 实现对象」，顺手补一次 key -> impl 映射
                        {
                            void* feAbi = winrt::get_abi(hi.card);
                            void* impl = nullptr;
                            {
                                std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                                auto it = g_implByInner.find(feAbi);
                                if (it != g_implByInner.end()) impl = it->second;
                            }
                            if (impl && KeyFromCategoryImpl(impl) == hi.key) RecordCcImpl(hi.key, impl, feAbi, L"frame");
                        }
                        args.Handled(true);
                        wf::Point pt{0, 0};
                        try { args.TryGetPosition(hi.card, pt); } catch (...) { LogUnknownException(__LINE__); }
                        handled = true;
                        auto fe = hi.card;
                        auto key = hi.key;
                        {
                            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
                            std::wstring cur = PanelNavCurrent(g_nav);
                            if (g_nav.active && !cur.empty() && key == g_nav.rootKey && cur != g_nav.rootKey) {
                                Log(L"[ctx] panel blank: NavCurrent %ls -> %ls", key.c_str(), cur.c_str());
                                key = cur;
                            }
                        }
                        PostUi([fe, pt, key]() { ShowCardMenu(fe, pt, key, L""); });
                    }
                } else if (!hit && hi.appName.empty()) {
                    // 只有「全部」区域的空白/卡片间隙才弹「新建分类…」；其他区域交回原生
                    std::wstring chain;
                    if (IsInAllAppsArea(srcDo, &chain)) {
                        if (auto fe = src.try_as<wux::FrameworkElement>()) {
                            wf::Point pt{0, 0};
                            try { args.TryGetPosition(fe, pt); } catch (...) { LogUnknownException(__LINE__); }
                            args.Handled(true);
                            handled = true;
                            Log(L"[ctx] blank-area new-category menu queued chain=%ls", chain.c_str());
                            PostUi([fe, pt]() { ShowBlankAreaMenu(fe, pt); });
                        }
                    } else {
                        Log(L"[ctx] blank-area ignored (not AllApps) chain=%ls", chain.c_str());
                    }
                }
            }
        }
    } catch (hresult_error const& e) {
        extraScope.fail();
        Log(L"[ctx] frame hook hresult 0x%08X", (unsigned)e.code().value);
    } catch (...) {
        extraScope.fail();
        LogUnknownException(__LINE__);
    }
    }
    if (!handled && g_frameCtxOrig) g_frameCtxOrig(self, senderPtr, argsPtr);
}

// ============================================================ UI 线程调度
static LRESULT CALLBACK CallWndProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        const CWPSTRUCT* cwp = (const CWPSTRUCT*)lp;
        if (cwp->message == g_runMsg) {
            std::function<void()> task;
            {
                std::lock_guard<std::mutex> lk(g_taskMu);
                task = g_uiTask;
            }
            if (task) {
                try { task(); } catch (hresult_error const& e) { Log(L"[ui] task hresult 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}
static bool RunOnUiThread(HWND core, std::function<void()> task, DWORD timeoutMs) {
    std::lock_guard<std::mutex> seq(g_uiSeq);
    w11perf::Scope sendScope("ui.send");
    if (!core || !IsWindow(core)) { sendScope.fail(); return false; }
    DWORD tid = GetWindowThreadProcessId(core, nullptr);
    if (!tid) { sendScope.fail(); return false; }
    {
        std::lock_guard<std::mutex> lk(g_taskMu);
        g_uiTask = std::move(task);
    }
    bool ok = false;
    HHOOK hook = SetWindowsHookExW(WH_CALLWNDPROC, CallWndProc, nullptr, tid);
    if (hook) {
        DWORD_PTR result = 0;
        LRESULT r = SendMessageTimeoutW(core, g_runMsg, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, timeoutMs, &result);
        UnhookWindowsHookEx(hook);
        ok = r != 0;
    }
    {
        std::lock_guard<std::mutex> lk(g_taskMu);
        g_uiTask = nullptr;
    }
    if (!ok) sendScope.fail();
    return ok;
}
static bool IsStartCoreWindow(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return false;
    wchar_t cls[128]{};
    if (!GetClassNameW(hwnd, cls, 128)) return false;
    return wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0;
}
static HWND FindCoreWindow() {
    struct Ctx { HWND found; } ctx{nullptr};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        if (IsStartCoreWindow(h)) { ((Ctx*)lp)->found = h; return FALSE; }
        return TRUE;
    }, (LPARAM)&ctx);
    return ctx.found;
}

static void LogStateSummary() {
    std::wstring s;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        wchar_t buf[256];
        swprintf(buf, 256, L"native=%d apps=%d customs=%d ", (int)g_nativeNames.size(), (int)g_appRegistry.PresentCount(), (int)g_cfg.customs.size());
        s = buf;
        for (auto const& kv : g_nativeNames) {
            swprintf(buf, 256, L"[cat:%d='%ls'] ", kv.first, kv.second.c_str());
            s += buf;
        }
        for (auto const& kv : g_customGroups) {
            void* gabi = *(void**)(&kv.second);
            swprintf(buf, 256, L"{%ls abi=%p} ", kv.first.c_str(), gabi);
            s += buf;
        }
    }
    if (s != g_lastSummary) {
        g_lastSummary = s;
        Log(L"[state] %ls", s.c_str());
    }
}
// 对话框打开时的灰色遮罩（Popup 里的 Rectangle SmokeLayerBackground）原生铺满整个窗口(1680x1002)，
// 比开始菜单亚克力面板（Border AcrylicBorder，834x866 圆角 8）大一圈，四角露出灰色方角，很难看。
// 这里把遮罩改成与开始菜单面板完全贴合（位置/尺寸/圆角一致）。
static bool ConstrainSmokeLayer() {
    auto w = wux::Window::Current();
    if (!w) return false;
    auto content = w.Content();
    if (!content) return false;
    // 1) 找亚克力面板（Border name='AcrylicBorder'）：屏幕坐标 + 尺寸 + 圆角
    double px = 0, py = 0, pw = 0, ph = 0, radius = 8;
    bool found = false;
    {
        std::vector<wux::DependencyObject> st;
        st.push_back(content);
        int guard = 0;
        while (!st.empty() && guard++ < 4000 && !found) {
            auto node = st.back(); st.pop_back();
            try {
                if (auto fe = node.try_as<wux::FrameworkElement>()) {
                    if (std::wstring(fe.Name().c_str()) == L"AcrylicBorder") {
                        pw = fe.ActualWidth();
                        ph = fe.ActualHeight();
                        wf::Point p = fe.TransformToVisual(nullptr).TransformPoint(wf::Point{0, 0});
                        px = p.X;
                        py = p.Y;
                        try { if (auto b = node.try_as<wuxc::Border>()) radius = b.CornerRadius().TopLeft; } catch (...) { LogUnknownException(__LINE__); }
                        found = (pw > 100 && ph > 100);
                    }
                }
            } catch (...) { LogUnknownException(__LINE__); }
            if (found) break;
            int n = 0; try { n = wuxm::VisualTreeHelper::GetChildrenCount(node); } catch (...) { LogUnknownException(__LINE__); }
            for (int i = n - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(node, i); if (ch) st.push_back(ch); } catch (...) { LogUnknownException(__LINE__); } }
        }
    }
    if (!found) return false;
    // 2) 把遮罩约束到面板范围
    bool applied = false;
    auto popups = wuxm::VisualTreeHelper::GetOpenPopups(w);
    for (auto const& p : popups) {
        try {
            auto ch = p.Child();
            if (!ch) continue;
            auto rect = ch.try_as<wuxs::Rectangle>();
            if (!rect) continue;
            if (std::wstring(rect.Name().c_str()) != L"SmokeLayerBackground") continue;
            rect.HorizontalAlignment(wux::HorizontalAlignment::Left);
            rect.VerticalAlignment(wux::VerticalAlignment::Top);
            rect.Width(pw);
            rect.Height(ph);
            rect.Margin(wux::Thickness{px, py, 0, 0});
            rect.RadiusX(radius);
            rect.RadiusY(radius);
            applied = true;
        } catch (...) { LogUnknownException(__LINE__); }
    }
    if (applied) Log(L"[dlg] smoke constrained to panel pos=(%.0f,%.0f) size=(%.0f,%.0f) r=%.1f", px, py, pw, ph, radius);
    return applied;
}

static void Tick(int tick) {
    if (g_state.load(std::memory_order_acquire) != (int)DllState::Running) return;
    if (!g_supportedVersion) return;
    w11perf::Scope tickScope("tick.total");
    w11perf::Tick();
    InstallWindowEventsOnce();
    PanelLayerTick();
    try { Spike3cTick(); } catch (hresult_error const& e) { Log(L"[s3c] tick hresult 0x%08X", (unsigned)e.code().value); } catch (...) { Log(L"[s3c] tick unknown exception"); }
    bool s3cArmedNow = Spike3cArmed();
    // 对话框打开：ShowAsync 返回时灰罩弹层可能还没创建好，此后每个 tick 重试一次，成功即停
    if (g_pendingDialogOp && !g_smokeApplied) {
        try { if (ConstrainSmokeLayer()) g_smokeApplied = true; } catch (...) { LogUnknownException(__LINE__); }
    }
    // 脏标记驱动：配置变更时立即重放；其余靠读取钩子 + 低频兜底
    bool dirty = g_dirty.load();
    uint64_t now = GetTickCount64();
    if (dirty || (now - g_lastApplyMs.load() > 900)) { // [FIX3C] 数据层在 armed 模式下也正常运行（否则自定义分类组不建立）
        try { ApplyPass(); if (dirty) g_dirty.store(false); } catch (hresult_error const& e) { Log(L"[tick] ApplyPass hresult 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
    }
    // 视觉层：开始菜单可见时每个 tick 都跑（原生约 90s 会就地重建分组，越早纠正闪动窗口越短）；
    // 菜单收起时视觉树无人看，降频到每 2 秒兜底一次，避免后台空转占 CPU。
    // 注意 IsWindowVisible 对 UWP CoreWindow 一直是 true（关闭后窗口仍"可见"），
    // 只能用「前台窗口是否属于本进程」判断开始菜单当前是否真的展开着。
    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fgPid);
    bool visible = (fgPid == GetCurrentProcessId()) || g_menuVisible;
    // 开始菜单收起（CoreWindow 不可见）时，原生 ContentDialog 的弹层不会跟着下沉，
    // 还会在重开开始菜单时再次出现 —— 这里主动 Hide 掉。
    // 文件选择器打开时会短暂失去前台，那时（g_pendingPickOp 非空）不要误关。
    if (g_pendingDialogOp && g_currentDialog && !g_menuVisible && !g_pendingPickOp) {
        HideCurrentDialog(L"menu hidden (corewindow invisible)");
    }
    if (visible || (tick % 8) == 0) {
        try { VisualPass(); } catch (hresult_error const& e) { Log(L"[tick] VisualPass hresult 0x%08X", (unsigned)e.code().value); } catch (...) { LogUnknownException(__LINE__); }
    }
    if (w11perf::Enabled()) {
        w11perf::Gauge("runtime.state", (double)g_state.load(std::memory_order_acquire));
        w11perf::Gauge("runtime.hookActive", (double)g_hookActive.load(std::memory_order_acquire));
        w11perf::Gauge("runtime.worker", g_workerThread ? 1.0 : 0.0);
        w11perf::Gauge("runtime.menuVisible", visible ? 1.0 : 0.0);
    }
    if ((tick % 40) == 0) {
        static int lastVisible = -1;
        if ((int)visible != lastVisible) {
            lastVisible = (int)visible;
            Log(L"[tick] menu visible=%d (visual pass %ls)", visible ? 1 : 0, visible ? L"every tick" : L"every 2s");
        }
        LogStateSummary();
    }
}

// ============================================================ 安装 Hook
static void ResolveFunctions() {
    if (!g_supportedVersion) {
        Log(L"[hook] StartMenu.dll version is not the supported 2610.22004.400.0; skipping internal function resolution");
        return;
    }
    if (SigCheck(RVA_GET_CATEGORYID, SIG_GET_CATEGORYID, 8)) g_getCategoryId = (GetCatIdFn)(g_base + RVA_GET_CATEGORYID);
    else Log(L"[hook] signature mismatch: get_CategoryId");
    if (SigCheck(RVA_GET_APPS, SIG_GET_APPS, 8)) g_getApps = (GetObjFn)(g_base + RVA_GET_APPS);
    else Log(L"[hook] signature mismatch: get_Apps");
    if (SigCheck(RVA_CATEGORIZED_GROUPS, SIG_CATEGORIZED_GROUPS, 8)) g_getCatGroups = (GetObjFn)(g_base + RVA_CATEGORIZED_GROUPS);
    else Log(L"[hook] signature mismatch: CategorizedGroups");
    if (SigCheck(RVA_TILEVM_GET_NAME, SIG_TILEVM_GET_NAME, 8)) g_tileGetName = (GetDisplayNameFn)(g_base + RVA_TILEVM_GET_NAME);
    else Log(L"[hook] signature mismatch: tile get_DisplayName");
    if (SigCheck(RVA_SUITEVM_GET_NAME, SIG_SUITEVM_GET_NAME, 8)) g_suiteGetName = (GetDisplayNameFn)(g_base + RVA_SUITEVM_GET_NAME);
    else Log(L"[hook] signature mismatch: suite get_DisplayName");
    if (SigCheck(RVA_GET_DISPLAYNAME, SIG_GET_DISPLAYNAME, 8)) g_getDisplayNameOrig = (GetDisplayNameFn)(g_base + RVA_GET_DISPLAYNAME);
    else Log(L"[hook] signature mismatch: group get_DisplayName");
    if (SigCheck(RVA_GET_ZOOMED_NAME, SIG_GET_ZOOMED_NAME, 8)) g_getZoomedNameOrig = (GetDisplayNameFn)(g_base + RVA_GET_ZOOMED_NAME);
    else Log(L"[hook] signature mismatch: group get_ZoomedOutDisplayName");
    if (SigCheck(RVA_ON_CATEGORY_OPENED, SIG_ON_CATEGORY_OPENED, 8)) g_onCategoryOpened = (OnCategoryOpenedFn)(g_base + RVA_ON_CATEGORY_OPENED);
    else Log(L"[hook] signature mismatch: CategoryControl::OnCategoryOpened");
    if (SigCheck(RVA_CREATE_INSTANCE, SIG_CREATE_INSTANCE, 8)) {
        // 通过 DllGetActivationFactory 获取 IAllAppsGroupViewModelFactory（factory+8）
        HMODULE mod = GetModuleHandleW(L"StartMenu.dll");
        using DgafFn = HRESULT(__stdcall*)(HSTRING, void**);
        auto dgaf = mod ? (DgafFn)GetProcAddress(mod, "DllGetActivationFactory") : nullptr;
        if (dgaf) {
            HSTRING cls = nullptr;
            static const wchar_t kGroupClass[] = L"StartMenu.AllAppsGroupViewModel";
            if (SUCCEEDED(WindowsCreateString(kGroupClass, (UINT32)wcslen(kGroupClass), &cls))) {
                void* factory = nullptr;
                HRESULT hr = dgaf(cls, &factory);
                WindowsDeleteString(cls);
                if (hr == 0 && factory) {
                    void** vt = nullptr;
                    if (MemReadable((BYTE*)factory + 8, sizeof(void*))) {
                        vt = *(void***)((BYTE*)factory + 8);
                    }
                    bool ok = false;
                    if (vt && MemReadable(vt, sizeof(void*) * 7)) {
                        BYTE* target = (BYTE*)vt[6];
                        if (target >= g_base && target < g_base + g_startMenuSize &&
                            (DWORD)(target - g_base) == RVA_CREATE_INSTANCE) {
                            ok = true;
                        }
                    }
                    if (ok) {
                        g_groupFactoryObj = factory; // 持有引用，进程生命周期
                        g_createSelf = (BYTE*)factory + 8;
                        g_createInst = (CreateInstFn)vt[6];
                        Log(L"[hook] group factory ok self=%p", g_createSelf);
                    } else {
                        Log(L"[hook] factory vtable mismatch vt=%p", vt);
                    }
                } else {
                    Log(L"[hook] DllGetActivationFactory failed hr=0x%08X", (unsigned)hr);
                }
            }
        }
    } else {
        Log(L"[hook] signature mismatch: CreateInstance");
    }
    Log(L"[hook] resolved: getCategoryId=%p getApps=%p catGroups=%p tileName=%p suiteName=%p createInst=%p",
        g_getCategoryId, g_getApps, g_getCatGroups, g_tileGetName, g_suiteGetName, g_createInst);
}

// ============================================================ 原生重建兜底
// StartMenu 会周期性从真实分类数据重建 CategorizedGroups，把内存态的改动还原。
// UI 每次读取 CategorizedGroups 时，在交给 XAML 之前补齐改动，尽量避免中间态被渲染。
static int32_t __stdcall CatGroups_Hook(void* self, void** out) {
    HookCallScope scope;
    if (!g_getCatGroupsOrig) return (int32_t)0x80004005;
    if (!scope.running) return g_getCatGroupsOrig(self, out);
    w11perf::Add("hook.catGroups.calls", 1);
    int32_t hr = g_getCatGroupsOrig(self, out);
    w11perf::Scope extraScope("hook.catGroups.extra");
    static std::atomic<uint32_t> busy{0};
    if (hr >= 0 && out && busy.exchange(1) == 0) {
        if (GetTickCount64() - g_lastApplyMs.load() > 120) {
            try { ApplyPass(); } catch (hresult_error const& e) { extraScope.fail(); Log(L"[gg] apply hr 0x%08X", (unsigned)e.code().value); } catch (...) { extraScope.fail(); LogUnknownException(__LINE__); }
        }
        busy.store(0);
    }
    return hr;
}

static void InstallHooks() {
    if (!g_supportedVersion) {
        Log(L"[hook] unsupported/unknown StartMenu.dll version; all hooks skipped (safe degrade: UI stays native)");
        return;
    }
    int rc = (int)MH_Initialize();
    Log(L"[hook] MH_Initialize=%d", rc);
    if (rc == 0) g_mhInitialized = true;
    auto tryHook = [](DWORD rva, BYTE const* sig, LPVOID detour, LPVOID* orig, char const* name) {
        if (!SigCheck(rva, sig, 8)) { Log(L"[hook] skip %S (signature mismatch)", name); return; }
        int c = (int)MH_CreateHook(g_base + rva, detour, orig);
        if (c != 0) Log(L"[hook] MH_CreateHook %S rc=%d", name, c);
        else Log(L"[hook] hooked %S at rva 0x%X", name, (unsigned)rva);
    };
    tryHook(RVA_GET_DISPLAYNAME, SIG_GET_DISPLAYNAME, (LPVOID)&GetDisplayName_Hook, (LPVOID*)&g_getDisplayNameOrig, "get_DisplayName");
    tryHook(RVA_GET_ZOOMED_NAME, SIG_GET_ZOOMED_NAME, (LPVOID)&GetZoomedName_Hook, (LPVOID*)&g_getZoomedNameOrig, "get_ZoomedOutDisplayName");
    tryHook(RVA_CC_ON_CTX, SIG_CC_ON_CTX, (LPVOID)&CategoryCtx_Hook, (LPVOID*)&g_ccCtxOrig, "CategoryControl::OnContextRequested");
    tryHook(RVA_FRAME_ON_CTX, SIG_FRAME_ON_CTX, (LPVOID)&FrameCtx_Hook, (LPVOID*)&g_frameCtxOrig, "StartBlendedFlexFrame::OnContextRequested");
    tryHook(RVA_ALLAPPS_ON_CTX, SIG_ALLAPPS_ON_CTX, (LPVOID)&AllAppsCtx_Hook, (LPVOID*)&g_allAppsCtxOrig, "AllAppsControl::OnContextRequested");
    tryHook(RVA_UNIVTILE_ON_CTX, SIG_UNIVTILE_ON_CTX, (LPVOID)&UnivTileCtx_Hook, (LPVOID*)&g_univTileCtxOrig, "UniversalTileContainer::OnContextRequested");
    tryHook(RVA_UNIVTILE_ON_ITEMCLICK, SIG_UNIVTILE_ON_ITEMCLICK, (LPVOID)&UnivTileItemClick_Hook, (LPVOID*)&g_univTileClickOrig, "UniversalTileContainer::OnItemClick");
    tryHook(RVA_CREATE_MENU_FLYOUT, SIG_CREATE_MENU_FLYOUT, (LPVOID)&CreateMenuFlyout_Hook, (LPVOID*)&g_createMenuFlyoutOrig, "CreateMenuFlyout");
    tryHook(RVA_SEEALL_TAPPED, SIG_SEEALL_TAPPED, (LPVOID)&SeeAllTapped_Hook, (LPVOID*)&g_seeAllTappedOrig, "CategoryControl::SeeAllButtonTapped");
    tryHook(RVA_CC_ON_APPLY_TEMPLATE, SIG_CC_ON_APPLY_TEMPLATE, (LPVOID)&ApplyTpl_Hook, (LPVOID*)&g_applyTplOrig, "CategoryControl::OnApplyTemplate");
    // 原生展开入口统一接入 PanelNav：所有入口（卡片「更多」FolderPlate → OnAppsListItemClick、键盘 SeeAllButtonClicked、
    // 右键菜单「打开分类」）最终都调用 CategoryControl::OnCategoryOpened；此处仅做观测并启动导航，原函数先照常执行。
    tryHook(RVA_ON_CATEGORY_OPENED, SIG_ON_CATEGORY_OPENED, (LPVOID)&OnCategoryOpened_Hook, (LPVOID*)&g_onCategoryOpenedOrig, "CategoryControl::OnCategoryOpened");
    if (g_onCategoryOpenedOrig) g_onCategoryOpened = g_onCategoryOpenedOrig;   // 菜单路径直接用原生实现，避免重复进 Hook
    // 关键：让 ApplyPass 走 trampoline，并在每次读取分组时补齐改动
    if (SigCheck(RVA_CATEGORIZED_GROUPS, SIG_CATEGORIZED_GROUPS, 8)) {
        int c = (int)MH_CreateHook(g_base + RVA_CATEGORIZED_GROUPS, (LPVOID)&CatGroups_Hook, (LPVOID*)&g_getCatGroupsOrig);
        if (c == 0 && g_getCatGroupsOrig) {
            g_getCatGroups = g_getCatGroupsOrig;
            Log(L"[hook] hooked CategorizedGroups (rebuild guard) at rva 0x%X orig=%p", (unsigned)RVA_CATEGORIZED_GROUPS, g_getCatGroupsOrig);
        } else {
            Log(L"[hook] MH_CreateHook CategorizedGroups rc=%d", c);
        }
    } else {
        Log(L"[hook] skip CategorizedGroups (signature mismatch)");
    }
    int e = (int)MH_EnableHook(MH_ALL_HOOKS);
    Log(L"[hook] MH_EnableHook=%d", e);
}

// ============================================================ 入口 / 线程 / 生命周期
static void ResetRuntimeStateForInit() {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    g_base = nullptr;
    g_startMenuSize = 0;
    g_supportedVersion = false;
    g_coreHwnd.store(nullptr);
    g_menuVisible = true;
    g_runMsg = 0;
    { std::lock_guard<std::mutex> t(g_taskMu); g_uiTask = nullptr; }
    g_customPtrToKey.clear();
    g_customGroups.clear();
    g_ccImplByKey.clear();
    g_implPending.clear();
    g_customAbiHistory.clear();
    g_implByInner.clear();
    g_dirtyKeys.clear();
    g_nativeNames.clear();
    PanelNavReset(g_nav);
    g_pl = PanelLayerState{};
    g_appRegistry.Clear();
    g_appVms.clear();
    g_cardTreeCache.clear();
    w11ui::ResetCardSyncState();
    g_activeMenu = nullptr;
    g_pendingDialogOp = nullptr;
    g_currentDialog = nullptr;
    g_dialogHiding = false;
    g_pickerBusy.store(false);
    g_pendingPickOp = nullptr;
    ClearImageCache();
    g_lastSummary.clear();
    g_smokeApplied = false;
    g_dlgFgTimer = nullptr;
    // g_windowEventsInstalled / event tokens are managed by RevokeWindowEventsOnThread
    // on the UI thread during uninstall; resetting the flag here without revoking
    // would duplicate handlers on same-process re-initialization.
    g_hookActive.store(0);
    g_lastApplyMs.store(0);
    g_getDisplayNameOrig = nullptr;
    g_getZoomedNameOrig = nullptr;
    g_getCategoryId = nullptr;
    g_getApps = nullptr;
    g_getCatGroups = nullptr;
    g_getCatGroupsOrig = nullptr;
    g_tileGetName = nullptr;
    g_suiteGetName = nullptr;
    g_createInst = nullptr;
    g_createSelf = nullptr;
    g_ccCtxOrig = nullptr;
    g_frameCtxOrig = nullptr;
    g_allAppsCtxOrig = nullptr;
    g_univTileCtxOrig = nullptr;
    g_univTileClickOrig = nullptr;
    g_customUnkToKey.clear();
    Fix3cClearAll();
    g_s3c = S3cState{};
    g_seeAllTappedOrig = nullptr;
    g_applyTplOrig = nullptr;
    g_onCategoryOpened = nullptr;
    g_onCategoryOpenedOrig = nullptr;
    g_createMenuFlyoutOrig = nullptr;
}

static void StopUiResourcesOnThread() {
    RevokeWindowEventsOnThread();
    try { Fix3cResetUi(); } catch (...) {}
    try { if (g_dlgFgTimer) g_dlgFgTimer.Stop(); } catch (hresult_error const& e) { Log(L"[life] stop timer hresult 0x%08X", (unsigned)e.code().value); } catch (...) { Log(L"[life] stop timer failed (unknown exception)"); }
    g_dlgFgTimer = nullptr;
    if (g_currentDialog && g_pendingDialogOp) {
        try { g_currentDialog.Hide(); } catch (hresult_error const& e) { Log(L"[life] hide dialog hresult 0x%08X", (unsigned)e.code().value); } catch (...) { Log(L"[life] hide dialog failed (unknown exception)"); }
    }
    g_pendingDialogOp = nullptr;
    g_currentDialog = nullptr;
    g_dialogHiding = false;
    g_smokeApplied = false;
    g_activeMenu = nullptr;
}

static void StopUiResources() {
    HWND core = g_coreHwnd.load();
    if (core && IsWindow(core)) {
        DWORD tid = GetWindowThreadProcessId(core, nullptr);
        if (tid && tid == GetCurrentThreadId()) {
            StopUiResourcesOnThread();
            return;
        }
        if (RunOnUiThread(core, []() { StopUiResourcesOnThread(); }, 1500)) return;
        Log(L"[life] UI thread busy/unavailable; timer will self-stop on next tick");
        return;
    }
    StopUiResourcesOnThread();
}

static DWORD WINAPI WorkerMain();
static DWORD WINAPI WorkerThread(LPVOID) {
    try {
        return WorkerMain();
    } catch (winrt::hresult_error const& e) {
        Log(L"[life] worker unhandled hresult 0x%08X", (unsigned)e.code().value);
    } catch (...) {
        Log(L"[life] worker unhandled exception");
    }
    // Unexpected worker exit: mark Failed so Initialize refuses re-init until a
    // successful W11Cat_Uninstall cleans up hooks/UI resources.
    int cur = g_state.load(std::memory_order_acquire);
    if (cur == (int)DllState::Initializing || cur == (int)DllState::Running) {
        int expected = cur;
        g_state.compare_exchange_strong(expected, (int)DllState::Failed, std::memory_order_acq_rel);
    }
    return 1;
}

static DWORD WINAPI WorkerMain() {
    ResetRuntimeStateForInit();
    // 路径
    wchar_t buf[MAX_PATH];
    std::wstring local;
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) local = buf;
    else local = L"C:\\ProgramData";
    std::wstring dataDir = local + L"\\Win11StartCategoryStudio";
    CreateDirectoryW(dataDir.c_str(), nullptr);
    g_cfgPath = dataDir + L"\\config.json";
    // 日志设置（由安装脚本写入 settings.json）：是否开启、目录、文件名
    bool logEnabled = true;
    std::wstring logDir = dataDir + L"\\logs";
    std::wstring logName = L"w11cat.log";
    bool settingsUnsafe = false;
    {
        std::string raw;
        if (ReadFileUtf8(dataDir + L"\\settings.json", raw, 64 * 1024)) {
            JVal root;
            bool parsed = JParseDocument(raw, root) && root.t == JVal::T::Obj;
            if (parsed) {
                JVal const* lv = root.get("log");
                if (lv && lv->t == JVal::T::Obj) {
                    JVal const* en = lv->get("enabled");
                    if (en && en->t == JVal::T::Bool) logEnabled = en->b;
                    std::string d = lv->str("dir");
                    if (!d.empty()) {
                        std::wstring nd = SafeLocalPath(U82W(d), 900);
                        if (nd.empty()) settingsUnsafe = true; else logDir = nd;
                    }
                    std::string f = lv->str("file");
                    if (!f.empty()) {
                        std::wstring nf = U82W(f);
                        bool bad = nf.empty() || nf.size() > 64 || nf == L"." || nf == L"..";
                        for (wchar_t c : nf) {
                            if (c < 0x20 || wcschr(L"\\/:*?\"<>|", c)) { bad = true; break; }
                        }
                        if (bad) settingsUnsafe = true; else logName = nf;
                    }
                }
            } else {
                settingsUnsafe = true;
            }
        }
    }
    if (logEnabled) {
        if (!CreateDirectoryW(logDir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            logEnabled = false;
        }
    }
    if (logEnabled) {
        if ((logDir + L"\\" + logName).size() > 900 || !OpenLogFile(logDir, logName)) logEnabled = false;
    }
    E3pCrashInit(logDir);
    Log(L"==== w11cat v%ls attach pid=%lu ====", W11CAT_PRODUCT_VERSION, GetCurrentProcessId());
    w11perf::Init(dataDir);
    if (settingsUnsafe) Log(L"[cfg] settings.json contains unsafe/invalid fields; defaults used for those fields");
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        ConfigLoadStatus loadStatus = LoadConfigLocked();
        Log(L"[cfg] loaded status=%d readOnly=%d customs=%d renames=%d icons=%d appDest=%d",
            (int)loadStatus, (int)g_configReadOnly, (int)g_cfg.customs.size(), (int)g_cfg.renames.size(), (int)g_cfg.icons.size(), (int)g_cfg.appDest.size());
    }
    for (int i = 0; i < 150 && !g_base; i++) {
        if (g_stopEvent && WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0) break;
        g_base = (BYTE*)GetModuleHandleW(L"StartMenu.dll");
        if (!g_base) {
            if (g_stopEvent) WaitForSingleObject(g_stopEvent, 100); else Sleep(100);
        }
    }
    if (!g_base) {
        Log(L"[init] StartMenu.dll not loaded or stop requested, abort");
        w11perf::Shutdown();
        int expected = (int)DllState::Initializing;
        g_state.compare_exchange_strong(expected, (int)DllState::Unloaded);
        return 0;
    }
    Log(L"[init] StartMenu.dll base=%p", g_base);
    ProbeStartMenuModuleInfo();
    g_runMsg = RegisterWindowMessageW(L"W11CatStudio.RunMsg");
    ResolveFunctions();
    InstallHooks();
    {
        int expected = (int)DllState::Initializing;
        if (!g_state.compare_exchange_strong(expected, (int)DllState::Running, std::memory_order_acq_rel)) {
            Log(L"[life] stop requested during init (state=%d); worker exit", expected);
            w11perf::Shutdown();
            return 0;
        }
    }
    Log(L"[life] running");
    HWND core = nullptr;
    int tick = 0;
    while (g_state.load(std::memory_order_acquire) == (int)DllState::Running) {
        if (g_stopEvent && WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0) break;
        if (core && !IsWindow(core)) core = nullptr;
        if (!core) core = FindCoreWindow();
        if (core) {
            g_coreHwnd.store(core);
            int t = tick;
            RunOnUiThread(core, [t]() {
                if (g_state.load(std::memory_order_acquire) == (int)DllState::Running) Tick(t);
            }, 2500);
        }
        tick++;
        if (g_stopEvent) {
            if (WaitForSingleObject(g_stopEvent, 250) == WAIT_OBJECT_0) break;
        } else {
            Sleep(250);
        }
    }
    Log(L"[life] worker loop exit");
    w11perf::Shutdown();
    return 0;
}

static bool StartWorkerLocked() {
    DllState st = (DllState)g_state.load(std::memory_order_acquire);
    if (st == DllState::Running || st == DllState::Initializing) return true;
    if (!w11life::CanInitialize(st)) {
        Log(L"[life] refuse re-init while previous worker/uninstall incomplete (state=%d)", (int)st);
        return false;
    }
    if (g_workerThread) {
        // Defensive: only discard a handle that is already signaled.
        if (WaitForSingleObject(g_workerThread, 0) != WAIT_OBJECT_0) {
            Log(L"[life] previous worker still alive; refuse re-init");
            return false;
        }
        CloseHandle(g_workerThread);
        g_workerThread = nullptr;
        g_workerThreadId = 0;
    }
    if (!g_stopEvent) g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stopEvent) return false;
    ResetEvent(g_stopEvent);
    g_state.store((int)DllState::Initializing, std::memory_order_release);
    HANDLE th = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
    if (!th) { g_state.store((int)DllState::Unloaded, std::memory_order_release); return false; }
    g_workerThread = th;
    g_workerThreadId = GetThreadId(th);
    return true;
}

extern "C" __declspec(dllexport) BOOL W11Cat_Initialize() {
    std::lock_guard<std::mutex> lk(g_lifeMu);
    bool ok = StartWorkerLocked();
    Log(L"[life] W11Cat_Initialize -> %d (state=%d)", ok ? 1 : 0, g_state.load(std::memory_order_acquire));
    return ok ? TRUE : FALSE;
}

// Read-only lifecycle state accessor (values match w11life::State). Intended for
// diagnostics/tests; does not expose any mutation capability.
extern "C" __declspec(dllexport) int W11Cat_GetLifecycleState() {
    return g_state.load(std::memory_order_acquire);
}

extern "C" __declspec(dllexport) void W11Cat_Uninstall() {
    std::lock_guard<std::mutex> lk(g_lifeMu);
    DllState st = (DllState)g_state.load(std::memory_order_acquire);
    if (st == DllState::Unloaded) {
        if (g_workerThread) {
            DWORD w = WaitForSingleObject(g_workerThread, 0);
            if (w == WAIT_OBJECT_0) {
                CloseHandle(g_workerThread);
                g_workerThread = nullptr;
                g_workerThreadId = 0;
            } else {
                Log(L"[life] uninstall (unloaded) sees live worker; refuse to drop handle");
                g_state.store((int)DllState::Failed, std::memory_order_release);
                return;
            }
        }
        CloseLogFile();
        return;
    }
    if (st == DllState::Stopped) {
        CloseLogFile(); // idempotent repeated call after a completed uninstall
        return;
    }
    if (st == DllState::Running || st == DllState::Initializing) {
        Log(L"[life] W11Cat_Uninstall begin (state=%d)", (int)st);
    } else {
        Log(L"[life] W11Cat_Uninstall retry (state=%d)", (int)st);
    }
    // 卸载顺序：
    //  1) 置 Stopping（Hook 回调转为直接转发原函数，PostUi 拒绝新任务）
    //  2) 发停止信号；禁用 Hook 入口；停止 UI 资源
    //  3) 等待 worker 退出（超时/失败 -> Failed，保留线程句柄以便重试，绝不 CloseHandle）
    //  4) 等待在途 Hook 回调全部退出
    //  5) MH_Uninitialize，关闭日志，进入 Stopped
    g_state.store((int)DllState::Stopping, std::memory_order_release);
    if (g_stopEvent) SetEvent(g_stopEvent);
    if (g_mhInitialized) MH_DisableHook(MH_ALL_HOOKS);
    StopUiResources();
    if (g_workerThread) {
        if (g_workerThreadId == GetCurrentThreadId()) {
            // Calling uninstall from inside the worker cannot join itself; keep handle.
            g_state.store((int)DllState::Failed, std::memory_order_release);
            Log(L"[life] uninstall called on worker thread; cannot join, state=Failed");
            return;
        }
        DWORD w = WaitForSingleObject(g_workerThread, 15000);
        if (w == WAIT_OBJECT_0) {
            CloseHandle(g_workerThread);
            g_workerThread = nullptr;
            g_workerThreadId = 0;
            Log(L"[life] worker stopped");
        } else {
            // Never close a handle to a thread that may still be running, and keep
            // the record so a repeated W11Cat_Uninstall can retry the join.
            g_state.store((int)DllState::Failed, std::memory_order_release);
            Log(L"[life] worker stop %ls wait=%lu; thread handle retained for retry (DLL must remain loaded)",
                w == WAIT_TIMEOUT ? L"TIMEOUT" : (w == WAIT_FAILED ? L"WAIT_FAILED" : L"UNEXPECTED"), w);
            return;
        }
    }
    for (int i = 0; i < 500 && g_hookActive.load(std::memory_order_acquire) > 0; i++) Sleep(10);
    int active = g_hookActive.load(std::memory_order_acquire);
    if (active > 0) {
        g_state.store((int)DllState::Failed, std::memory_order_release);
        Log(L"[life] hook callbacks still active=%d; refuse MH_Uninitialize, retry required", active);
        return;
    }
    if (g_mhInitialized) {
        int rc = (int)MH_Uninitialize();
        if (rc != 0) {
            g_state.store((int)DllState::Failed, std::memory_order_release);
            Log(L"[life] MH_Uninitialize=%d failed; retry required", rc);
            return;
        }
        g_mhInitialized = false;
        Log(L"[life] MH_Uninitialize=0");
    }
    Log(L"[life] uninstall done (state=Stopped)");
    CloseLogFile();
    g_state.store((int)DllState::Stopped, std::memory_order_release);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        // DllMain 只做最小工作：创建停止事件并启动 worker 线程（路径/配置/Hook 均在 worker 内完成）。
        StartWorkerLocked();
    } else if (reason == DLL_PROCESS_DETACH) {
        // 不在这里做复杂清理（loader lock）。宿主应先调用 W11Cat_Uninstall 再卸载 DLL；
        // 这里仅发出停止信号，尽量减少 detach 后线程继续运行。
        if (reserved == nullptr && g_stopEvent) SetEvent(g_stopEvent);
    }
    return TRUE;
}
