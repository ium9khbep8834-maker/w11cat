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

// ============================================================ 日志
static CRITICAL_SECTION g_logLock;
static FILE* g_log = nullptr;
static std::wstring g_logPath;

static void LogWriteUtf8(const wchar_t* text, size_t len) {
    if (!g_log || !text || len == 0) return;
    int need = WideCharToMultiByte(CP_UTF8, 0, text, (int)len, nullptr, 0, nullptr, nullptr);
    if (need <= 0) return;
    std::string buf(need, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, (int)len, buf.data(), need, nullptr, nullptr);
    fwrite(buf.data(), 1, buf.size(), g_log);
}
static void Log(const wchar_t* fmt, ...) {
    if (!g_log) return;
    EnterCriticalSection(&g_logLock);
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t prefix[64];
    swprintf(prefix, 64, L"[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    LogWriteUtf8(prefix, wcslen(prefix));
    wchar_t msg[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vswprintf(msg, 4096, fmt, ap);
    va_end(ap);
    if (n > 0) LogWriteUtf8(msg, (size_t)n < 4096 ? (size_t)n : 4095);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_logLock);
}

// ============================================================ 字符串 / 文件工具
static std::string W2U8(std::wstring const& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
static std::wstring U82W(std::string const& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}
static void TrimW(std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n' || s[a] == 0x3000)) a++;
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n' || s[b - 1] == 0x3000)) b--;
    s = s.substr(a, b - a);
}
static bool FileExistsW(std::wstring const& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static bool WriteFileUtf8(std::wstring const& path, std::string const& data) {
    std::wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = WriteFile(h, data.data(), (DWORD)data.size(), &wr, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || wr != data.size()) { DeleteFileW(tmp.c_str()); return false; }
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}
static bool ReadFileUtf8(std::wstring const& path, std::string& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart > 8 * 1024 * 1024) { CloseHandle(h); return false; }
    out.resize((size_t)sz.QuadPart);
    DWORD rd = 0;
    BOOL ok = out.empty() ? TRUE : ReadFile(h, out.data(), (DWORD)out.size(), &rd, nullptr);
    CloseHandle(h);
    if (!ok) return false;
    out.resize(rd);
    return true;
}

// ============================================================ 极简 JSON
struct JVal {
    enum class T { Null, Bool, Num, Str, Arr, Obj };
    T t = T::Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<JVal> a;
    std::vector<std::pair<std::string, JVal>> o;
    JVal const* get(char const* k) const {
        if (t != T::Obj) return nullptr;
        for (auto const& kv : o) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    std::string str(char const* k) const {
        auto v = get(k);
        return (v && v->t == T::Str) ? v->s : std::string();
    }
};
static void JSkipWs(std::string const& s, size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
}
static bool JParseString(std::string const& s, size_t& i, std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    i++;
    out.clear();
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') return true;
        if (c == '\\') {
            if (i >= s.size()) return false;
            char e = s[i++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (i + 4 > s.size()) return false;
                    unsigned cp = 0;
                    for (int k = 0; k < 4; k++) {
                        char h = s[i++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                        else return false;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        unsigned lo = 0;
                        size_t j = i + 2;
                        bool ok = true;
                        for (int k = 0; k < 4; k++) {
                            char h = s[j++];
                            lo <<= 4;
                            if (h >= '0' && h <= '9') lo |= (unsigned)(h - '0');
                            else if (h >= 'a' && h <= 'f') lo |= (unsigned)(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') lo |= (unsigned)(h - 'A' + 10);
                            else { ok = false; break; }
                        }
                        if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            i = j;
                        }
                    }
                    if (cp < 0x80) out.push_back((char)cp);
                    else if (cp < 0x800) {
                        out.push_back((char)(0xC0 | (cp >> 6)));
                        out.push_back((char)(0x80 | (cp & 0x3F)));
                    } else if (cp < 0x10000) {
                        out.push_back((char)(0xE0 | (cp >> 12)));
                        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back((char)(0x80 | (cp & 0x3F)));
                    } else {
                        out.push_back((char)(0xF0 | (cp >> 18)));
                        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
                        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back((char)(0x80 | (cp & 0x3F)));
                    }
                    break;
                }
                default: return false;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}
static bool JParseValue(std::string const& s, size_t& i, JVal& out, int depth = 0) {
    if (depth > 32) return false;
    JSkipWs(s, i);
    if (i >= s.size()) return false;
    char c = s[i];
    if (c == '{') {
        out.t = JVal::T::Obj;
        i++;
        JSkipWs(s, i);
        if (i < s.size() && s[i] == '}') { i++; return true; }
        while (i < s.size()) {
            JSkipWs(s, i);
            std::string k;
            if (!JParseString(s, i, k)) return false;
            JSkipWs(s, i);
            if (i >= s.size() || s[i] != ':') return false;
            i++;
            JVal v;
            if (!JParseValue(s, i, v, depth + 1)) return false;
            out.o.emplace_back(std::move(k), std::move(v));
            JSkipWs(s, i);
            if (i < s.size() && s[i] == ',') { i++; continue; }
            if (i < s.size() && s[i] == '}') { i++; return true; }
            return false;
        }
        return false;
    }
    if (c == '[') {
        out.t = JVal::T::Arr;
        i++;
        JSkipWs(s, i);
        if (i < s.size() && s[i] == ']') { i++; return true; }
        while (i < s.size()) {
            JVal v;
            if (!JParseValue(s, i, v, depth + 1)) return false;
            out.a.push_back(std::move(v));
            JSkipWs(s, i);
            if (i < s.size() && s[i] == ',') { i++; continue; }
            if (i < s.size() && s[i] == ']') { i++; return true; }
            return false;
        }
        return false;
    }
    if (c == '"') { out.t = JVal::T::Str; return JParseString(s, i, out.s); }
    if (s.compare(i, 4, "true") == 0) { out.t = JVal::T::Bool; out.b = true; i += 4; return true; }
    if (s.compare(i, 5, "false") == 0) { out.t = JVal::T::Bool; out.b = false; i += 5; return true; }
    if (s.compare(i, 4, "null") == 0) { out.t = JVal::T::Null; i += 4; return true; }
    {
        std::string num = s.substr(i, 64);
        char* end = nullptr;
        double d = strtod(num.c_str(), &end);
        if (end == num.c_str()) return false;
        out.t = JVal::T::Num;
        out.n = d;
        i += (size_t)(end - num.c_str());
        return true;
    }
}
static std::string JEsc(std::string const& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) { char buf[8]; sprintf_s(buf, "\\u%04x", (unsigned)c); out += buf; }
                else out.push_back((char)c);
        }
    }
    return out;
}

// ============================================================ 配置模型
struct CustomCategory {
    std::wstring id;
    std::wstring name;
    std::vector<std::wstring> apps;
};
struct Config {
    std::vector<CustomCategory> customs;
    std::map<std::wstring, std::wstring> renames;                        // catKey -> new display name
    std::map<std::wstring, std::pair<std::wstring, std::wstring>> icons; // catKey -> {path, glyph}
    std::map<std::wstring, std::wstring> appDest;                        // appName -> catKey | "none"
};
static std::recursive_mutex g_cfgMu;
static Config g_cfg;
static std::wstring g_cfgPath;

static std::wstring KeyForCat(int catId) { return L"cat:" + std::to_wstring(catId); }
static std::wstring CustomKey(std::wstring const& id) { return L"custom:" + id; }
static bool IsCustomKey(std::wstring const& key) { return key.rfind(L"custom:", 0) == 0; }
static int CatIdFromKey(std::wstring const& key) {
    if (key.rfind(L"cat:", 0) != 0) return -1;
    return _wtoi(key.c_str() + 4);
}
static CustomCategory* FindCustomByKey(std::wstring const& key) {
    if (!IsCustomKey(key)) return nullptr;
    std::wstring id = key.substr(7);
    for (auto& c : g_cfg.customs) if (c.id == id) return &c;
    return nullptr;
}

static void LoadConfigLocked() {
    g_cfg = Config{};
    std::string raw;
    if (!ReadFileUtf8(g_cfgPath, raw)) return;
    size_t i = 0;
    JVal root;
    if (!JParseValue(raw, i, root) || root.t != JVal::T::Obj) return;
    if (auto const* cs = root.get("customs"); cs && cs->t == JVal::T::Arr) {
        for (auto const& e : cs->a) {
            if (e.t != JVal::T::Obj) continue;
            CustomCategory c;
            c.id = U82W(e.str("id"));
            c.name = U82W(e.str("name"));
            if (auto const* apps = e.get("apps"); apps && apps->t == JVal::T::Arr) {
                for (auto const& a : apps->a) if (a.t == JVal::T::Str) c.apps.push_back(U82W(a.s));
            }
            if (!c.id.empty() && !c.name.empty()) g_cfg.customs.push_back(std::move(c));
        }
    }
    if (auto const* rn = root.get("renames"); rn && rn->t == JVal::T::Obj) {
        for (auto const& kv : rn->o) if (kv.second.t == JVal::T::Str && !kv.second.s.empty()) g_cfg.renames[U82W(kv.first)] = U82W(kv.second.s);
    }
    if (auto const* ic = root.get("icons"); ic && ic->t == JVal::T::Obj) {
        for (auto const& kv : ic->o) {
            if (kv.second.t != JVal::T::Obj) continue;
            std::wstring p = U82W(kv.second.str("path"));
            std::wstring g = U82W(kv.second.str("glyph"));
            if (!p.empty() || !g.empty()) g_cfg.icons[U82W(kv.first)] = {p, g};
        }
    }
    if (auto const* ad = root.get("appDest"); ad && ad->t == JVal::T::Obj) {
        for (auto const& kv : ad->o) if (kv.second.t == JVal::T::Str && !kv.second.s.empty()) g_cfg.appDest[U82W(kv.first)] = U82W(kv.second.s);
    }
}
static std::string SerializeConfigLocked() {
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
static std::atomic<bool> g_dirty{false};
static void SaveConfigLocked() {
    std::string data = SerializeConfigLocked();
    if (!WriteFileUtf8(g_cfgPath, data)) Log(L"[cfg] save FAILED path=%ls", g_cfgPath.c_str());
    g_dirty.store(true); // 配置变更：下一 tick 立即重放 ApplyPass + VisualPass
}

// ============================================================ 运行时地址（已验证 RVA，来自 StartMenu.dll 2610.22004.400.0）
#define RVA_GET_DISPLAYNAME      0x054460
#define RVA_GET_ZOOMED_NAME      0x0F9570
#define RVA_CC_ON_CTX            0x11DDC0
#define RVA_FRAME_ON_CTX         0x18FF24
#define RVA_ALLAPPS_ON_CTX       0x0E4BF0
#define RVA_UNIVTILE_ON_CTX      0x1F0310
#define RVA_CREATE_MENU_FLYOUT   0x213560
#define RVA_SEEALL_TAPPED        0x1213B0
#define RVA_ON_CATEGORY_OPENED   0x11DC6C
#define RVA_CC_ON_APPLY_TEMPLATE 0x11D01C
#define RVA_GET_CATEGORYID       0x0F8EC0
#define RVA_GET_APPS             0x0F8E00
#define RVA_CATEGORIZED_GROUPS   0x2D4150
#define RVA_TILEVM_GET_NAME      0x10D0C0
#define RVA_SUITEVM_GET_NAME     0x0FCE30
#define RVA_CREATE_INSTANCE      0x0F0770
#define RVA_GLOBAL_RESOLVER      0x472658
#define RVA_GLOBAL_ALLAPPS       0x472628

static BYTE* g_base = nullptr;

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
static CtxFn g_seeAllTappedOrig = nullptr;
static CtxFn g_applyTplOrig = nullptr;
// CategoryControl::OnCategoryOpened(void* self)（RVA 0x11DC6C）：原生展开分类（触发 CategoryOpened 事件）
using OnCategoryOpenedFn = void(__cdecl*)(void* self);
static OnCategoryOpenedFn g_onCategoryOpened = nullptr;

static bool SigCheck(DWORD rva, BYTE const* sig, size_t len) {
    if (!g_base) return false;
    return memcmp(g_base + rva, sig, len) == 0;
}

// ============================================================ 共享状态
static std::atomic<HWND> g_coreHwnd{nullptr};
// 开始菜单是否处于展开状态（由 CoreWindow.VisibilityChanged 事件维护，比看前台窗口可靠）
static bool g_menuVisible = true;
static UINT g_runMsg = 0;
static std::function<void()> g_uiTask;
static std::mutex g_taskMu;

// UI 线程数据（由 g_cfgMu 保护）
static std::map<void*, std::wstring> g_customPtrToKey;     // group abi -> custom key
static std::map<std::wstring, wf::IInspectable> g_customGroups; // custom key -> group object
static std::map<std::wstring, void*> g_ccImplByKey; // key -> CategoryControl 实现对象 this（OnCategoryOpened 用）
static std::map<void*, void*> g_implByInner; // CategoryControl 内部 XAML 对象 -> 实现对象 this（由卡片元素反查）
// 配置真正改变了应用归属的分组（cat:N / custom:id）：只有这些卡片的槽位需要修正
static std::set<std::wstring> g_dirtyKeys;
static std::map<int, std::wstring> g_nativeNames;          // catId -> native display name
struct AppReg {
    std::wstring name;
    wf::IInspectable vm{nullptr};
    int nativeCat = -1;
};
static std::map<std::wstring, AppReg> g_apps;
static std::vector<std::wstring> g_appOrder;
static wuxc::MenuFlyout g_activeMenu{nullptr};
static wf::IAsyncOperation<wuxc::ContentDialogResult> g_pendingDialogOp{nullptr};
static wuxc::ContentDialog g_currentDialog{nullptr};
static bool g_dialogHiding = false;
static std::atomic<bool> g_pickerBusy{false};    // 文件选择器打开中，失焦不算菜单收起
static wf::IAsyncOperation<wst::StorageFile> g_pendingPickOp{nullptr};
static std::map<std::wstring, wuxmi::SoftwareBitmapSource> g_imgCache;
static std::wstring g_lastSummary;

// ============================================================ WinRT 辅助
template <typename T>
static T Borrow(void* abi) {
    T obj{nullptr};
    if (abi) {
        wf::IInspectable insp{nullptr};
        winrt::copy_from_abi(insp, abi);
        try { obj = insp.try_as<T>(); } catch (...) {}
    }
    return obj;
}
static std::wstring ClassOfAbi(void* abi) {
    if (!abi) return L"";
    try {
        wf::IInspectable insp{nullptr};
        winrt::copy_from_abi(insp, abi);
        return std::wstring(winrt::get_class_name(insp).c_str());
    } catch (...) { return L""; }
}
static std::wstring ClassOfObj(wf::IInspectable const& o) {
    try {
        if (!o) return L"";
        return std::wstring(winrt::get_class_name(o).c_str());
    } catch (...) { return L""; }
}
static bool IsTileClass(std::wstring const& cls) {
    return cls == L"StartMenu.AllAppsTileViewModel" || cls == L"StartMenu.AllAppsSuiteTileViewModel";
}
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
    int32_t hr = g_getDisplayNameOrig(self, out);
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
    } catch (...) {}
    return hr;
}
static int32_t __stdcall GetZoomedName_Hook(void* self, void** out) {
    int32_t hr = g_getZoomedNameOrig(self, out);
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
    } catch (...) {}
    return hr;
}

// ============================================================ 数据引擎
static std::wstring EffectiveDest(std::wstring const& app) {
    auto it = g_cfg.appDest.find(app);
    if (it != g_cfg.appDest.end() && !it->second.empty()) return it->second;
    for (auto const& c : g_cfg.customs) {
        if (std::find(c.apps.begin(), c.apps.end(), app) != c.apps.end()) return CustomKey(c.id);
    }
    auto itn = g_apps.find(app);
    if (itn != g_apps.end() && itn->second.nativeCat >= 0) return KeyForCat(itn->second.nativeCat);
    return L"";
}
static std::vector<std::wstring> DesiredAppsForCustom(CustomCategory const& c) {
    std::vector<std::wstring> desired;
    std::wstring key = CustomKey(c.id);
    auto add = [&](std::wstring const& n) {
        if (desired.end() != std::find(desired.begin(), desired.end(), n)) return;
        if (g_apps.find(n) == g_apps.end()) return;
        desired.push_back(n);
    };
    for (auto const& n : c.apps) if (EffectiveDest(n) == key) add(n);
    for (auto const& n : g_appOrder) if (EffectiveDest(n) == key) add(n);
    return desired;
}
static void ReadGroupApps(void* groupAbi, std::vector<std::pair<std::wstring, void*>>& out) {
    out.clear();
    if (!g_getApps || !groupAbi) return;
    void* appsRaw = nullptr;
    if (g_getApps(groupAbi, &appsRaw) != 0 || !appsRaw) return;
    wf::IInspectable appsInsp{nullptr};
    winrt::attach_abi(appsInsp, appsRaw);
    auto vec = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
    if (!vec) return;
    uint32_t n = vec.Size();
    for (uint32_t i = 0; i < n; i++) {
        wf::IInspectable el = vec.GetAt(i);
        std::wstring cls = ClassOfObj(el);
        if (!IsTileClass(cls)) continue;
        std::wstring nm = GetAppNameByClass(winrt::get_abi(el), cls);
        if (nm.empty()) continue;
        out.emplace_back(nm, winrt::get_abi(el));
    }
}
static void SetGroupApps(void* groupAbi, std::vector<std::wstring> const& desired, bool keepFolders) {
    if (!g_getApps || !groupAbi) return;
    void* appsRaw = nullptr;
    if (g_getApps(groupAbi, &appsRaw) != 0 || !appsRaw) return;
    wf::IInspectable appsInsp{nullptr};
    winrt::attach_abi(appsInsp, appsRaw);
    auto vec = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
    if (!vec) return;
    // 目标列表：先保留原生的非磁贴元素（套件/文件夹槽位），再接目标应用
    std::vector<void*> wantAbis;
    std::vector<wf::IInspectable> wantObjs;
    if (keepFolders) {
        uint32_t n = vec.Size();
        for (uint32_t i = 0; i < n; i++) {
            wf::IInspectable el = vec.GetAt(i);
            if (!IsTileClass(ClassOfObj(el))) {
                wantAbis.push_back(winrt::get_abi(el));
                wantObjs.push_back(el);
            }
        }
    }
    for (auto const& n : desired) {
        auto it = g_apps.find(n);
        if (it == g_apps.end() || !it->second.vm) continue;
        void* a = winrt::get_abi(it->second.vm);
        bool dup = false;
        for (auto w : wantAbis) { if (w == a) { dup = true; break; } }
        if (dup) continue;
        wantAbis.push_back(a);
        wantObjs.push_back(it->second.vm);
    }
    // 增量同步：先删掉目标里没有的项（从尾往前），再逐位置补齐/替换。
    // 不能整体清空重建 —— 集合一旦瞬时为空，原生展开的分类视图会立刻收起，
    // 表现就是「在展开的分类里移动一个应用就被踢回卡片视图」。
    for (uint32_t i = vec.Size(); i > 0; i--) {
        void* a = winrt::get_abi(vec.GetAt(i - 1));
        bool keep = false;
        for (auto w : wantAbis) { if (w == a) { keep = true; break; } }
        if (!keep) vec.RemoveAt(i - 1);
    }
    for (uint32_t i = 0; i < (uint32_t)wantObjs.size(); i++) {
        if (i < vec.Size()) {
            if (winrt::get_abi(vec.GetAt(i)) == wantAbis[i]) continue;
            for (uint32_t j = vec.Size(); j > i; j--) {
                if (winrt::get_abi(vec.GetAt(j - 1)) == wantAbis[i]) { vec.RemoveAt(j - 1); break; }
            }
            vec.InsertAt(i, wantObjs[i]);
        } else {
            vec.Append(wantObjs[i]);
        }
    }
    while (vec.Size() > (uint32_t)wantObjs.size()) vec.RemoveAt(vec.Size() - 1);
    Log(L"[apply] group %p synced -> %d apps (diff)", groupAbi, (int)wantObjs.size());
}
static wf::IInspectable CreateGroup(std::wstring const& name, std::vector<std::wstring> const& appNames) {
    if (!g_createInst || !g_createSelf || !g_getApps) return nullptr;
    void* resolver = *(void**)(g_base + RVA_GLOBAL_RESOLVER);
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
            for (auto const& n : appNames) {
                auto it = g_apps.find(n);
                if (it != g_apps.end() && it->second.vm) appsVec.Append(it->second.vm);
            }
        }
    }
    return group;
}
static bool VectorContainsAbi(wfc::IVector<wf::IInspectable> const& vec, void* abi) {
    uint32_t n = vec.Size();
    for (uint32_t i = 0; i < n; i++) {
        try { if (winrt::get_abi(vec.GetAt(i)) == abi) return true; } catch (...) {}
    }
    return false;
}
static void RemoveFromVector(wfc::IVector<wf::IInspectable> const& vec, void* abi) {
    for (uint32_t i = vec.Size(); i > 0; i--) {
        try { if (winrt::get_abi(vec.GetAt(i - 1)) == abi) vec.RemoveAt(i - 1); } catch (...) {}
    }
}

static void ApplyPass() {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    if (!g_base || !g_getCatGroups || !g_getCategoryId || !g_getApps) return;
    void* allApps = *(void**)(g_base + RVA_GLOBAL_ALLAPPS);
    if (!allApps) return;
    g_lastApplyMs.store(GetTickCount64());
    void* vecRaw = nullptr;
    if (g_getCatGroups(allApps, &vecRaw) != 0 || !vecRaw) return;
    {
        static void* lastVec = nullptr;
        if (vecRaw != lastVec) { Log(L"[vec] CategorizedGroups %p -> %p", lastVec, vecRaw); lastVec = vecRaw; }
    }
    wf::IInspectable vecInsp{nullptr};
    winrt::attach_abi(vecInsp, vecRaw);
    auto vec = vecInsp.try_as<wfc::IVector<wf::IInspectable>>();
    if (!vec) return;

    struct NativeSnap {
        void* abi = nullptr;
        int catId = -1;
        std::wstring name;
        std::vector<std::wstring> appNames;
    };
    std::vector<NativeSnap> snaps;
    uint32_t n = vec.Size();
    for (uint32_t i = 0; i < n; i++) {
        wf::IInspectable el = vec.GetAt(i);
        void* abi = winrt::get_abi(el);
        if (!abi) continue;
        if (g_customPtrToKey.count(abi)) continue;
        int32_t cat = -1;
        if (g_getCategoryId(abi, &cat) != 0 || cat < 0) continue;
        NativeSnap s;
        s.abi = abi;
        s.catId = cat;
        s.name = GetGroupNativeName(abi);
        void* appsRaw = nullptr;
        if (g_getApps(abi, &appsRaw) == 0 && appsRaw) {
            wf::IInspectable appsInsp{nullptr};
            winrt::attach_abi(appsInsp, appsRaw);
            auto appsVec = appsInsp.try_as<wfc::IVector<wf::IInspectable>>();
            if (appsVec) {
                uint32_t m = appsVec.Size();
                for (uint32_t j = 0; j < m; j++) {
                    wf::IInspectable app = appsVec.GetAt(j);
                    std::wstring cls = ClassOfObj(app);
                    if (!IsTileClass(cls)) continue;
                    std::wstring an = GetAppNameByClass(winrt::get_abi(app), cls);
                    if (an.empty()) continue;
                    s.appNames.push_back(an);
                    auto it = g_apps.find(an);
                    if (it == g_apps.end()) {
                        AppReg r;
                        r.name = an;
                        r.vm = app;
                        r.nativeCat = cat;
                        g_apps[an] = r;
                        g_appOrder.push_back(an);
                    } else {
                        if (winrt::get_abi(it->second.vm) != winrt::get_abi(app)) it->second.vm = app;
                        if (it->second.nativeCat < 0) it->second.nativeCat = cat;
                    }
                }
            }
        }
        if (!s.name.empty()) g_nativeNames[cat] = s.name;
        snaps.push_back(std::move(s));
    }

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

    // 记录「被配置改动过」的分组：只有这些卡片的 ItemsSource 需要由本 DLL 接管
    {
        g_dirtyKeys.clear();
        for (auto const& an : g_appOrder) {
            auto it = g_apps.find(an);
            int nc = (it != g_apps.end()) ? it->second.nativeCat : -1;
            std::wstring dest = EffectiveDest(an);
            std::wstring nat = nc >= 0 ? KeyForCat(nc) : std::wstring();
            if (dest.empty() || dest == nat) continue;
            g_dirtyKeys.insert(dest);
            if (!nat.empty()) g_dirtyKeys.insert(nat);
        }
        for (auto const& c : g_cfg.customs) g_dirtyKeys.insert(CustomKey(c.id));
    }

    // 1) 修正原生分组应用列表
    for (auto& s : snaps) {
        std::wstring key = KeyForCat(s.catId);
        std::vector<std::wstring> desired;
        for (auto const& an : g_appOrder) if (EffectiveDest(an) == key) desired.push_back(an);
        if (s.appNames != desired) {
            Log(L"[apply] native cat=%d '%ls' apps %d -> %d", s.catId, s.name.c_str(), (int)s.appNames.size(), (int)desired.size());
            SetGroupApps(s.abi, desired, true);
        }
    }

    // 2) 移除已删除的自定义分组
    for (auto it = g_customGroups.begin(); it != g_customGroups.end();) {
        if (!FindCustomByKey(it->first)) {
            void* abi = winrt::get_abi(it->second);
            RemoveFromVector(vec, abi);
            g_customPtrToKey.erase(abi);
            Log(L"[apply] removed custom group %ls", it->first.c_str());
            it = g_customGroups.erase(it);
        } else {
            ++it;
        }
    }

    // 3) 确保自定义分组存在且应用一致
    for (auto& c : g_cfg.customs) {
        std::wstring key = CustomKey(c.id);
        std::vector<std::wstring> desired = DesiredAppsForCustom(c);
        auto it = g_customGroups.find(key);
        if (it != g_customGroups.end()) {
            void* abi = winrt::get_abi(it->second);
            if (!VectorContainsAbi(vec, abi)) {
                g_customPtrToKey.erase(abi);
                g_customGroups.erase(it);
                it = g_customGroups.end();
                Log(L"[apply] custom group '%ls' vanished from vector, recreating", c.name.c_str());
            }
        }
        if (it == g_customGroups.end()) {
            wf::IInspectable grp = CreateGroup(c.name, desired);
            if (!grp) continue;
            void* abi = winrt::get_abi(grp);
            vec.Append(grp);
            g_customGroups[key] = grp;
            g_customPtrToKey[abi] = key;
            Log(L"[apply] created custom group '%ls' key=%ls apps=%d abi=%p", c.name.c_str(), key.c_str(), (int)desired.size(), abi);
        } else {
            void* abi = winrt::get_abi(it->second);
            std::vector<std::pair<std::wstring, void*>> cur;
            ReadGroupApps(abi, cur);
            bool same = cur.size() == desired.size();
            if (same) {
                for (size_t k = 0; k < cur.size(); k++) {
                    if (cur[k].first != desired[k]) { same = false; break; }
                    auto ita = g_apps.find(desired[k]);
                    void* want = ita != g_apps.end() && ita->second.vm ? winrt::get_abi(ita->second.vm) : nullptr;
                    if (cur[k].second != want) { same = false; break; }
                }
            }
            if (!same) {
                Log(L"[apply] refresh custom group '%ls' -> %d apps", c.name.c_str(), (int)desired.size());
                SetGroupApps(abi, desired, false);
            }
        }
    }
}

// ============================================================ 视觉层（卡片标签 / 自定义图标徽标）
static std::wstring FileSig(std::wstring const& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return L"0";
    return std::to_wstring(fad.ftLastWriteTime.dwLowDateTime) + L":" + std::to_wstring(fad.nFileSizeLow);
}
static bool DecodeImageToSoftwareBitmap(std::wstring const& path, wgi::SoftwareBitmap& out) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return false;
    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr)) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr)) return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) return false;
    ComPtr<IWICFormatConverter> conv;
    hr = factory->CreateFormatConverter(&conv);
    if (FAILED(hr)) return false;
    hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return false;
    ComPtr<IWICBitmapSource> src = conv;
    if (w > 64 || h > 64) {
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) &&
            SUCCEEDED(scaler->Initialize(conv.Get(), 64, 64, WICBitmapInterpolationModeFant))) {
            src = scaler;
            w = 64;
            h = 64;
        }
    }
    std::vector<BYTE> pixels((size_t)w * h * 4);
    hr = src->CopyPixels(nullptr, w * 4, (UINT)pixels.size(), pixels.data());
    if (FAILED(hr)) return false;
    try {
        auto ibuf = winrt::Windows::Security::Cryptography::CryptographicBuffer::CreateFromByteArray(pixels);
        out = wgi::SoftwareBitmap::CreateCopyFromBuffer(ibuf, wgi::BitmapPixelFormat::Bgra8, (int32_t)w, (int32_t)h, wgi::BitmapAlphaMode::Premultiplied);
        return out != nullptr;
    } catch (...) { return false; }
}
static wuxmi::SoftwareBitmapSource GetImageSource(std::wstring const& path) {
    std::wstring key = path + L"|" + FileSig(path);
    auto it = g_imgCache.find(key);
    if (it != g_imgCache.end()) return it->second;
    if (!FileExistsW(path)) return nullptr;
    wgi::SoftwareBitmap sb{nullptr};
    if (!DecodeImageToSoftwareBitmap(path, sb)) {
        Log(L"[icon] decode failed: %ls", path.c_str());
        return nullptr;
    }
    try {
        wuxmi::SoftwareBitmapSource src;
        src.SetBitmapAsync(sb);
        g_imgCache[key] = src;
        return src;
    } catch (hresult_error const& e) {
        Log(L"[icon] SetBitmapAsync failed 0x%08X", (unsigned)e.code().value);
        return nullptr;
    }
}
static std::wstring CurrentDisplayNameFor(std::wstring const& key) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    if (auto* c = FindCustomByKey(key)) return c->name;
    auto it = g_cfg.renames.find(key);
    if (it != g_cfg.renames.end() && !it->second.empty()) return it->second;
    int cat = CatIdFromKey(key);
    auto itn = g_nativeNames.find(cat);
    if (itn != g_nativeNames.end()) return itn->second;
    return key;
}
static bool UpdateBadge(wux::FrameworkElement badge, std::wstring const& iconPath, std::wstring const& iconGlyph) {
    std::wstring sig;
    if (!iconPath.empty()) sig = L"p|" + iconPath + L"|" + FileSig(iconPath);
    else if (!iconGlyph.empty()) sig = L"g|" + iconGlyph;
    std::wstring cur;
    try {
        auto t = badge.Tag();
        if (t) { cur = winrt::unbox_value<hstring>(t).c_str(); }
    } catch (...) {}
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
        try { border.Child(child); } catch (...) {}
    }
    try { badge.Tag(box_value(hstring(sig))); } catch (...) {}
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
static std::vector<std::wstring> DesiredNamesFor(std::wstring const& key) {
    std::vector<std::wstring> names;
    if (IsCustomKey(key)) {
        auto* c = FindCustomByKey(key);
        if (c) names = DesiredAppsForCustom(*c);
    } else {
        int catId = (key.size() > 4) ? _wtoi(key.c_str() + 4) : -1;
        std::wstring wantKey = KeyForCat(catId);
        for (auto const& an : g_appOrder) if (EffectiveDest(an) == wantKey) names.push_back(an);
    }
    return names;
}

static void ClearVector(wfc::IObservableVector<wf::IInspectable> const& v) {
    while (v.Size() > 0) v.RemoveAt(v.Size() - 1);
}

static void SyncCardItems(wuxc::ItemsControl ic, void* groupAbi, std::wstring const& key) {
    (void)groupAbi;
    std::vector<std::wstring> wantNames;
    std::vector<wf::IInspectable> want;
    bool dirty = false;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        dirty = g_dirtyKeys.count(key) > 0;
        if (!dirty) return;
        wantNames = DesiredNamesFor(key);
        for (auto const& nm : wantNames) {
            auto it = g_apps.find(nm);
            if (it != g_apps.end() && it->second.vm) want.push_back(it->second.vm);
        }
    }
    auto src = ic.ItemsSource();
    auto ov = src.try_as<wfc::IObservableVector<wf::IInspectable>>();
    if (!ov) return;
    uint32_t n = (uint32_t)want.size();
    uint32_t cur = ov.Size();
    // 原生的「多余应用堆叠」是一个非磁贴的嵌套集合，必须原样保留它的对象身份，否则模板不渲染
    bool hasStack = false;
    wf::IInspectable stackObj{nullptr};
    for (uint32_t i = 0; i < cur; i++) {
        auto el = ov.GetAt(i);
        std::wstring cls = ClassOfObj(el);
        if (IsTileClass(cls)) continue;
        if (cls.find(L"IObservableVector") == std::wstring::npos) continue;
        hasStack = true;
        stackObj = el;
        break;
    }
    bool overflow = n > 4 && hasStack;
    uint32_t tileCount = overflow ? 3u : (n > 4 ? 4u : n);
    uint32_t targetSize = tileCount + (overflow ? 1u : 0u);
    bool same = cur == targetSize;
    if (same) {
        for (uint32_t i = 0; i < tileCount; i++) {
            if (winrt::get_abi(ov.GetAt(i)) != winrt::get_abi(want[i])) { same = false; break; }
        }
        if (same && overflow && winrt::get_abi(ov.GetAt(tileCount)) != winrt::get_abi(stackObj)) same = false;
    }
    if (same) return;
    ClearVector(ov);
    for (uint32_t i = 0; i < tileCount; i++) ov.Append(want[i]);
    if (overflow) ov.Append(stackObj);
    Log(L"[card] sync key=%ls tiles=%u overflow=%d (desired=%u)", key.c_str(), tileCount, overflow ? 1 : 0, n);
}

static void UpdateCard(wux::DependencyObject cardDo) {
    auto fe = cardDo.try_as<wux::FrameworkElement>();
    if (!fe) return;
    auto dc = fe.DataContext();
    if (!dc || ClassOfObj(dc) != L"StartMenu.AllAppsGroupViewModel") return;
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
            if (!g_getCategoryId || g_getCategoryId(abi, &cat) != 0 || cat < 0) return;
            key = KeyForCat(cat);
        }
        if (isCustom) {
            auto* c = FindCustomByKey(key);
            if (!c) return;
            wantName = c->name;
        } else {
            auto rn = g_cfg.renames.find(key);
            if (rn != g_cfg.renames.end() && !rn->second.empty()) wantName = rn->second;
            else {
                int cat = CatIdFromKey(key);
                auto itn = g_nativeNames.find(cat);
                if (itn != g_nativeNames.end()) wantName = itn->second;
                else wantName = GetGroupNativeName(abi);
            }
        }
        auto iti = g_cfg.icons.find(key);
        if (iti != g_cfg.icons.end()) { iconPath = iti->second.first; iconGlyph = iti->second.second; }
    }
    if (auto ic = cardDo.try_as<wuxc::ItemsControl>()) {
        try { SyncCardItems(ic, abi, key); } catch (hresult_error const& e) { Log(L"[card] sync tiles failed 0x%08X", (unsigned)e.code().value); } catch (...) {}
    }
    // 直接子节点 RootGrid
    wuxc::Grid rootGrid{nullptr};
    int n = 0;
    try { n = wuxm::VisualTreeHelper::GetChildrenCount(cardDo); } catch (...) {}
    for (int i = 0; i < n; i++) {
        wux::DependencyObject ch{nullptr};
        try { ch = wuxm::VisualTreeHelper::GetChild(cardDo, i); } catch (...) {}
        if (!ch) continue;
        auto g = ch.try_as<wuxc::Grid>();
        if (!g) continue;
        auto gfe = ch.try_as<wux::FrameworkElement>();
        if (gfe && gfe.Name() == L"RootGrid") { rootGrid = g; break; }
    }
    if (!rootGrid) { Log(L"[card] key=%ls rootGrid missing", key.c_str()); return; }
    // 查找标签 TextBlock 与已有徽标
    wuxc::TextBlock label{nullptr};
    wux::FrameworkElement badge{nullptr};
    {
        std::vector<wux::DependencyObject> stack;
        int rc = 0;
        try { rc = wuxm::VisualTreeHelper::GetChildrenCount(rootGrid); } catch (...) {}
        for (int i = 0; i < rc; i++) {
            try { auto ch = wuxm::VisualTreeHelper::GetChild(rootGrid, i); if (ch) stack.push_back(ch); } catch (...) {}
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
            try { cn = wuxm::VisualTreeHelper::GetChildrenCount(node); } catch (...) {}
            for (int i = cn - 1; i >= 0; i--) {
                try { auto ch = wuxm::VisualTreeHelper::GetChild(node, i); if (ch) stack.push_back(ch); } catch (...) {}
            }
        }
    }
    if (label && !wantName.empty()) {
        try { if (label.Text() != wantName) label.Text(wantName); } catch (...) {}
    }
    bool wantBadge = !iconPath.empty() || !iconGlyph.empty();
    if (!wantBadge) {
        if (badge) { try { badge.Visibility(wux::Visibility::Collapsed); } catch (...) {} }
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
        try { wuxc::Grid::SetRow(b, 0); wuxc::Grid::SetRowSpan(b, 1); } catch (...) {}
        try { wuxc::Canvas::SetZIndex(b, 100); } catch (...) {}
        try { rootGrid.Children().Append(b); Log(L"[card] badge appended key=%ls", key.c_str()); } catch (hresult_error const& e) { Log(L"[card] badge append failed 0x%08X", (unsigned)e.code().value); } catch (...) { Log(L"[card] badge append failed (unknown)"); }
        badge = b;
    }
    bool ok = UpdateBadge(badge, iconPath, iconGlyph);
    try { badge.Visibility(ok ? wux::Visibility::Visible : wux::Visibility::Collapsed); } catch (...) {}
}

static void VisualPass() {
    auto w = wux::Window::Current();
    if (!w) return;
    auto content = w.Content();
    if (!content) return;
    std::vector<wux::DependencyObject> stack;
    stack.push_back(content);
    int visited = 0;
    while (!stack.empty() && visited < 3000) {
        auto node = stack.back();
        stack.pop_back();
        visited++;
        std::wstring cls = ClassOfObj(node);
        if (cls == L"StartMenu.CategoryControl") {
            try { UpdateCard(node); } catch (hresult_error const& e) { Log(L"[vis] UpdateCard hresult 0x%08X", (unsigned)e.code().value); } catch (...) {}
            continue; // 不深入卡片内部
        }
        int n = 0;
        try { n = wuxm::VisualTreeHelper::GetChildrenCount(node); } catch (...) {}
        for (int i = n - 1; i >= 0; i--) {
            try { auto ch = wuxm::VisualTreeHelper::GetChild(node, i); if (ch) stack.push_back(ch); } catch (...) {}
        }
    }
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
static void CommitChange() {
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        SaveConfigLocked();
    }
    ApplyPass();
    VisualPass();
}
static void AddAppToCategory(std::wstring const& app, std::wstring const& targetKey) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    for (auto& c : g_cfg.customs) c.apps.erase(std::remove(c.apps.begin(), c.apps.end(), app), c.apps.end());
    if (IsCustomKey(targetKey)) {
        if (auto* c = FindCustomByKey(targetKey)) {
            if (std::find(c->apps.begin(), c->apps.end(), app) == c->apps.end()) c->apps.push_back(app);
        }
        g_cfg.appDest[app] = targetKey;
    } else {
        auto it = g_apps.find(app);
        if (it != g_apps.end() && it->second.nativeCat >= 0 && KeyForCat(it->second.nativeCat) == targetKey) g_cfg.appDest.erase(app);
        else g_cfg.appDest[app] = targetKey;
    }
    Log(L"[cfg] AddApp '%ls' -> %ls", app.c_str(), targetKey.c_str());
    SaveConfigLocked();
}
static void RemoveAppFromCategory(std::wstring const& app, std::wstring const& key) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    if (IsCustomKey(key)) {
        if (auto* c = FindCustomByKey(key)) c->apps.erase(std::remove(c->apps.begin(), c->apps.end(), app), c->apps.end());
        auto it = g_cfg.appDest.find(app);
        if (it != g_cfg.appDest.end() && it->second == key) g_cfg.appDest.erase(it);
    } else {
        g_cfg.appDest[app] = L"none";
    }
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
    if (path.empty() && glyph.empty()) g_cfg.icons.erase(key);
    else g_cfg.icons[key] = {path, glyph};
    Log(L"[cfg] Icon %ls path='%ls' glyph='%ls'", key.c_str(), path.c_str(), glyph.c_str());
    SaveConfigLocked();
}
static void CreateCustomCategory(std::wstring const& name) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    CustomCategory c;
    c.id = NewCustomId();
    c.name = name;
    g_cfg.customs.push_back(c);
    Log(L"[cfg] CreateCustom '%ls' id=%ls", name.c_str(), c.id.c_str());
    SaveConfigLocked();
}
static void DeleteCustomCategory(std::wstring const& key) {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    std::wstring id = IsCustomKey(key) ? key.substr(7) : L"";
    g_cfg.customs.erase(std::remove_if(g_cfg.customs.begin(), g_cfg.customs.end(), [&](CustomCategory const& c) { return c.id == id; }), g_cfg.customs.end());
    for (auto it = g_cfg.appDest.begin(); it != g_cfg.appDest.end();) {
        if (it->second == key) it = g_cfg.appDest.erase(it);
        else ++it;
    }
    g_cfg.icons.erase(key);
    Log(L"[cfg] DeleteCustom %ls", key.c_str());
    SaveConfigLocked();
}
static std::vector<std::pair<std::wstring, std::wstring>> ListCategories() {
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    std::vector<std::pair<std::wstring, std::wstring>> out;
    for (auto const& kv : g_nativeNames) {
        std::wstring key = KeyForCat(kv.first);
        std::wstring name = kv.second;
        auto rn = g_cfg.renames.find(key);
        if (rn != g_cfg.renames.end() && !rn->second.empty()) name = rn->second;
        out.emplace_back(key, name);
    }
    for (auto const& c : g_cfg.customs) out.emplace_back(CustomKey(c.id), c.name);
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
    try { g_currentDialog.Hide(); } catch (hresult_error const& e) { Log(L"[dlg] Hide failed 0x%08X", (unsigned)e.code().value); } catch (...) {}
}
static void ShowDialog(wuxc::ContentDialog dlg, std::function<void(wuxc::ContentDialogResult)> onDone) {
    if (g_pendingDialogOp) { Log(L"[dlg] another dialog is open, skip"); return; }
    try {
        auto op = dlg.ShowAsync();
        g_pendingDialogOp = op;
        g_currentDialog = dlg;
        g_dialogHiding = false;
        g_smokeApplied = false;
        try { EnsureDialogFgTimer(); if (g_dlgFgTimer) g_dlgFgTimer.Start(); } catch (...) {}
        // 灰罩弹层若已随 ShowAsync 创建，立刻收缩到开始菜单面板（避免露一下整窗方形的灰罩）；
        // 若还没创建，由 Loaded 回调和 Tick 里继续重试。
        try { if (ConstrainSmokeLayer()) g_smokeApplied = true; } catch (...) {}
        try {
            dlg.Loaded([](wf::IInspectable const&, wux::RoutedEventArgs const&) {
                try { if (!g_smokeApplied && ConstrainSmokeLayer()) g_smokeApplied = true; } catch (...) {}
            });
        } catch (...) {}
        op.Completed([dlg, onDone](wf::IAsyncOperation<wuxc::ContentDialogResult> const& o, wf::AsyncStatus const&) {
            wuxc::ContentDialogResult r = wuxc::ContentDialogResult::None;
            try { r = o.GetResults(); } catch (...) {}
            g_pendingDialogOp = nullptr;
            if (g_currentDialog == dlg) g_currentDialog = nullptr;
            g_dialogHiding = false;
            g_smokeApplied = false;
            try { if (g_dlgFgTimer) g_dlgFgTimer.Stop(); } catch (...) {}
            Log(L"[dlg] closed result=%d", (int)r);
            try { onDone(r); } catch (hresult_error const& e) { Log(L"[dlg] onDone hresult 0x%08X", (unsigned)e.code().value); } catch (...) {}
        });
    } catch (hresult_error const& e) {
        Log(L"[dlg] ShowAsync failed 0x%08X %ls", (unsigned)e.code().value, e.message().c_str());
    }
}
// 窗口级事件（只装一次）：观察 XAML 窗口激活 / CoreWindow 可见性变化，
// 用于在开始菜单收起（下沉动画）时把原生 ContentDialog 一起 Hide 掉
static void InstallWindowEventsOnce() {
    static bool done = false;
    if (done) return;
    try {
        auto w = wux::Window::Current();
        if (!w) return;
        try {
            w.Activated([](wf::IInspectable const&, wuc::WindowActivatedEventArgs const& a) {
                Log(L"[win] XamlWindow.Activated state=%d", (int)a.WindowActivationState());
                // 窗口失活：如果前台已经不是开始菜单（点了桌面/其它窗口）→ 立刻 Hide 对话框。
                // 若是切到 SearchHost（开始菜单仍开着）不算收起，不能误关。
                if (a.WindowActivationState() == wuc::CoreWindowActivationState::Deactivated && !g_pickerBusy.load() && !IsStartMenuForeground()) {
                    HideCurrentDialog(L"window deactivated");
                }
            });
        } catch (...) {}
        try {
            auto cw = w.CoreWindow();
            if (cw) {
                cw.VisibilityChanged([](wuc::CoreWindow const&, wuc::VisibilityChangedEventArgs const& a) {
                    g_menuVisible = a.Visible();
                    Log(L"[win] CoreWindow.VisibilityChanged visible=%d", a.Visible() ? 1 : 0);
                    if (!a.Visible()) HideCurrentDialog(L"corewindow hidden");
                });
                cw.Activated([](wuc::CoreWindow const&, wuc::WindowActivatedEventArgs const& a) {
                    Log(L"[win] CoreWindow.Activated state=%d", (int)a.WindowActivationState());
                    if (a.WindowActivationState() == wuc::CoreWindowActivationState::Deactivated && !g_pickerBusy.load() && !IsStartMenuForeground()) {
                        HideCurrentDialog(L"corewindow deactivated");
                    }
                });
            }
        } catch (...) {}
        {
            HWND fg0 = GetForegroundWindow();
            DWORD p0 = 0;
            if (fg0) GetWindowThreadProcessId(fg0, &p0);
            g_menuVisible = (p0 == GetCurrentProcessId());
        }
        done = true;
        Log(L"[win] window events installed");
    } catch (hresult_error const& e) {
        Log(L"[win] install events hresult 0x%08X", (unsigned)e.code().value);
    } catch (...) {}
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
            try { auto f = o.GetResults(); if (f) path = f.Path().c_str(); } catch (...) {}
            g_pendingPickOp = nullptr;
            g_pickerBusy = false;
            if (!path.empty()) { try { onPicked(path); } catch (...) {} }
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
            try { tbPath.Text(path); } catch (...) {}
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
        for (auto const& n : g_appOrder) {
            if (EffectiveDest(n) != key) candidates.push_back(n);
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
                try { auto v = it.second.IsChecked(); checked = v && v.Value(); } catch (...) {}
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
        for (auto const& n : g_appOrder) if (EffectiveDest(n) == key) members.push_back(n);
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
                try { auto v = it.second.IsChecked(); checked = v && v.Value(); } catch (...) {}
                if (checked) RemoveAppFromCategory(it.first, key);
            }
        }
        CommitChange();
    });
}

static void ShowNewCategoryDialog() {
    auto panel = MakePanel();
    panel.Children().Append(MakeHint(L"输入新分类的名称（创建后可在卡片右键菜单中添加应用、设置图标）："));
    wuxc::TextBox tb;
    // 灰色占位文字：不真正预填文字，用户直接输入即可覆盖；不输入直接点「创建」则沿用该名字
    tb.PlaceholderText(L"我的分类");
    panel.Children().Append(tb);
    wuxc::ContentDialog dlg;
    dlg.Title(box_value(hstring(L"新建自定义分类")));
    dlg.Content(panel);
    dlg.PrimaryButtonText(L"创建");
    dlg.CloseButtonText(L"取消");
    dlg.DefaultButton(wuxc::ContentDialogButton::Primary);
    ShowDialog(dlg, [tb](wuxc::ContentDialogResult r) {
        if (r != wuxc::ContentDialogResult::Primary) return;
        std::wstring nn = tb.Text().c_str();
        TrimW(nn);
        if (nn.empty()) nn = L"我的分类";
        {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            // 同名时自动加序号，避免出现两个同名分类
            std::wstring base = nn;
            int suffix = 2;
            for (;;) {
                bool dup = false;
                for (auto& c : g_cfg.customs) if (c.name == nn) { dup = true; break; }
                if (!dup) break;
                nn = base + L" " + std::to_wstring(suffix++).c_str();
            }
            CreateCustomCategory(nn);
        }
        CommitChange();
    });
}

static void ShowDeleteDialog(std::wstring key) {
    std::wstring name = CurrentDisplayNameFor(key);
    auto panel = MakePanel();
    panel.Children().Append(MakeHint(L"确定要删除自定义分类「" + name + L"」吗？\n其中的应用将恢复到系统原有分类中。"));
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
            try { (*fnCopy)(); } catch (hresult_error const& e) { Log(L"[menu] click hresult 0x%08X", (unsigned)e.code().value); } catch (...) {}
        });
    }
    return item;
}
// 追加「将 app 移动到其它分类」的扁平菜单项（系统 XAML 的 MenuFlyout 不支持二级菜单再嵌套二级菜单，故平铺）
static void AppendMoveTargetItems(wfc::IVector<wuxc::MenuFlyoutItemBase> const& items, std::wstring const& key, std::wstring const& appName) {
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
static std::wstring KeyFromGroupVmAbi(void* gabi) {
    if (!gabi) return L"";
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        auto it = g_customPtrToKey.find(gabi);
        if (it != g_customPtrToKey.end()) return it->second;
    }
    int32_t cat = -1;
    if (g_getCategoryId && g_getCategoryId(gabi, &cat) == 0 && cat >= 0) return KeyForCat(cat);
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
        } catch (...) {}
    }
    if (isNew) Log(L"[card] impl recorded key=%ls impl=%p inner=%p cardFE=%p src=%ls", key.c_str(), self, inner, cardFeAbi, src);
}
// 「打开分类」菜单项是否可用：已记录该分类卡片的 CategoryControl 实现对象且校验通过
static bool CanExpandCategory(std::wstring const& key) {
    if (!g_onCategoryOpened) return false;
    void* impl = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        auto it = g_ccImplByKey.find(key);
        if (it != g_ccImplByKey.end()) impl = it->second;
    }
    if (!impl) return false;
    if (KeyFromCategoryImpl(impl) == key) return true;
    std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
    auto it = g_ccImplByKey.find(key);
    if (it != g_ccImplByKey.end() && it->second == impl) g_ccImplByKey.erase(it);
    return false;
}
static void ExpandCategoryByKey(std::wstring const& key) {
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
    try { g_onCategoryOpened(impl); } catch (hresult_error const& e) { Log(L"[expand] hresult 0x%08X", (unsigned)e.code().value); } catch (...) {}
}

// 向菜单集合追加「分类管理」相关项（本 DLL 自己的菜单与原生菜单追加的二级菜单共用）
// includeMoveSub: 是否把「将「app」移动到 ▸」作为嵌套子菜单放在这里（我们的菜单用）；
// 原生菜单里该子菜单是顶层单独一项（平铺分类），这里传 false。
static void AppendCategoryActions(wfc::IVector<wuxc::MenuFlyoutItemBase> const& items, std::wstring const& key, std::wstring const& appName, bool withHeader, bool includeMoveSub) {
    std::wstring curName = CurrentDisplayNameFor(key);
    bool isCustom = IsCustomKey(key);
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
    }
    items.Append(wuxc::MenuFlyoutSeparator());
    items.Append(MakeMenuItem(L"新建分类…", L"\uE710", []() { ShowNewCategoryDialog(); }));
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
        } catch (...) {}
        opts.Placement(wuxp::FlyoutPlacementMode::BottomEdgeAlignedLeft);
        opts.ShowMode(wuxp::FlyoutShowMode::Standard);
        menu.ShowAt(anchor, opts);
        return;
    } catch (hresult_error const& e) {
        Log(L"[menu] ShowAt(options) failed 0x%08X %ls", (unsigned)e.code().value, e.message().c_str());
    } catch (...) {}
    try {
        menu.ShowAt(anchor, pt);
    } catch (hresult_error const& e) {
        Log(L"[menu] ShowAt(pt) failed 0x%08X %ls", (unsigned)e.code().value, e.message().c_str());
    }
}

static void ShowCardMenu(wux::FrameworkElement anchor, wf::Point const& pt, std::wstring const& key, std::wstring const& appName) {
    wuxc::MenuFlyout menu;
    try { AppendCategoryActions(menu.Items(), key, appName, true, true); } catch (hresult_error const& e) { Log(L"[menu] build failed 0x%08X", (unsigned)e.code().value); } catch (...) {}
    g_activeMenu = menu;
    ShowMenuAt(menu, anchor, pt);
}

// 把 UI 操作推迟到当前输入事件处理结束之后执行。
// 原生菜单是异步构建后再 ShowAt；若在 ContextRequested 处理器里同步 ShowAt，
// 菜单弹出手感正常却拿不到交互焦点，因此统一走 Dispatcher 排队。
static void PostUi(std::function<void()> fn) {
    try {
        auto disp = wux::Window::Current().Dispatcher();
        if (disp) {
            disp.RunAsync(wuc::CoreDispatcherPriority::Normal, wuc::DispatchedHandler([fn]() {
                try { fn(); } catch (hresult_error const& e) { Log(L"[post] hresult 0x%08X", (unsigned)e.code().value); } catch (...) {}
            }));
            return;
        }
    } catch (hresult_error const& e) {
        Log(L"[post] dispatcher failed 0x%08X", (unsigned)e.code().value);
    } catch (...) {}
    try { fn(); } catch (...) {}
}

// 「全部 / 类别」网格空白处（含卡片间隙与标题栏）右键：弹出「新建分类…」
static void ShowBlankAreaMenu(wux::FrameworkElement anchor, wf::Point const& pt) {
    wuxc::MenuFlyout menu;
    menu.Items().Append(MakeMenuItem(L"新建分类…", L"\uE710", []() { ShowNewCategoryDialog(); }));
    g_activeMenu = menu;
    ShowMenuAt(menu, anchor, pt);
}

struct HitInfo {
    wux::FrameworkElement card{nullptr};
    void* groupAbi = nullptr;
    std::wstring key;
    std::wstring appName;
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
                    if (!hi.groupAbi) {
                        hi.groupAbi = winrt::get_abi(dc);
                        hi.card = fe;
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
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        auto it = g_customPtrToKey.find(hi.groupAbi);
        if (it != g_customPtrToKey.end()) hi.key = it->second;
    }
    if (hi.key.empty()) {
        int32_t cat = -1;
        if (g_getCategoryId && g_getCategoryId(hi.groupAbi, &cat) == 0 && cat >= 0) hi.key = KeyForCat(cat);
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
        void* allApps = g_base ? *(void**)(g_base + RVA_GLOBAL_ALLAPPS) : nullptr;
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
            } catch (...) {}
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
    void* ret = g_createMenuFlyoutOrig(out, a2, a3, a4, a5, a6, a7, a8);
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
            Log(L"[menu] augment failed 0x%08X %ls", (unsigned)e.code().value, e.message().c_str());
        } catch (...) {}
    }
    return ret;
}

// 通用：处理「磁贴网格」类控件的右键请求 —— 只登记上下文，让原生照常弹菜单，
// 之后 CreateMenuFlyout 钩子会追加二级菜单。
static void HandleGridCtx(wchar_t const* tag, void* argsPtr) {
    try {
        void* a0 = argsPtr ? *(void**)argsPtr : nullptr;
        wuxi::ContextRequestedEventArgs args{nullptr};
        if (a0) {
            wf::IInspectable ai{nullptr};
            winrt::copy_from_abi(ai, a0);
            try { args = ai.try_as<wuxi::ContextRequestedEventArgs>(); } catch (...) {}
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
                    key = EffectiveDest(app);
                }
                if (!key.empty()) ArmNativeMenuCtx(key, app);
            }
        }
    } catch (hresult_error const& e) {
        Log(L"[ctx] %ls hook hresult 0x%08X", tag, (unsigned)e.code().value);
    } catch (...) {}
}

// AllAppsControl::OnContextRequested（RVA 0xE4BF0）：展开分类后的磁贴网格右键。
static void __cdecl AllAppsCtx_Hook(void* self, void* senderPtr, void* argsPtr) {
    HandleGridCtx(L"allapps", argsPtr);
    if (g_allAppsCtxOrig) g_allAppsCtxOrig(self, senderPtr, argsPtr);
}

// UniversalTileContainer::OnContextRequested（RVA 0x1F0310）：分类展开面板中的磁贴右键。
static void __cdecl UnivTileCtx_Hook(void* self, void* senderPtr, void* argsPtr) {
    HandleGridCtx(L"univtile", argsPtr);
    if (g_univTileCtxOrig) g_univTileCtxOrig(self, senderPtr, argsPtr);
}

// 从元素（Button 'SeeAllButton' 或其子元素）向上找到 AllAppsGroupViewModel 数据上下文并解析分类 key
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
            } catch (hresult_error const& e) { Log(L"[label] handled hr 0x%08X", (unsigned)e.code().value); } catch (...) {}
            Log(L"[label] tap on category label -> rename dialog key=%ls", key.c_str());
            PostUi([key]() { ShowRenameDialog(key); });
            return;
        }
        Log(L"[label] tap on category label: key unresolved, fallback to native");
    } catch (hresult_error const& e) {
        Log(L"[label] hook hresult 0x%08X", (unsigned)e.code().value);
    } catch (...) {}
    if (g_seeAllTappedOrig) g_seeAllTappedOrig(self, senderPtr, argsPtr);
}

// CategoryControl::OnApplyTemplate（RVA 0x11D01C）：卡片模板应用时记录 key -> 实现对象 this。
// CategoryControl 是 C++/WinRT 可组合类型，实现对象 [this+8] 是其内部 XAML FrameworkElement 对象
// （原生 OnCategoryOpened 也是读 [this+8] 取 DataContext），借它拿到 AllAppsGroupViewModel 并解析 key。
static void __cdecl ApplyTpl_Hook(void* self, void* a2, void* a3) {
    if (g_applyTplOrig) g_applyTplOrig(self, a2, a3);
    try {
        std::wstring k = KeyFromCategoryImpl(self);
        if (!k.empty()) {
            std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
            auto it = g_ccImplByKey.find(k);
            if (it == g_ccImplByKey.end() || it->second != self) {
                g_ccImplByKey[k] = self;
                Log(L"[card] impl mapped key=%ls impl=%p (apply)", k.c_str(), self);
            }
        }
    } catch (...) {}
}

static void __cdecl CategoryCtx_Hook(void* self, void* senderPtr, void* argsPtr) {
    bool handled = false;
    try {
        void* s0 = senderPtr ? *(void**)senderPtr : nullptr;
        void* a0 = argsPtr ? *(void**)argsPtr : nullptr;
        wux::UIElement sender{nullptr};
        if (s0) {
            wf::IInspectable insp{nullptr};
            winrt::copy_from_abi(insp, s0);
            try { sender = insp.try_as<wux::UIElement>(); } catch (...) {}
        }
        wuxi::ContextRequestedEventArgs args{nullptr};
        if (a0) {
            wf::IInspectable ai{nullptr};
            winrt::copy_from_abi(ai, a0);
            try { args = ai.try_as<wuxi::ContextRequestedEventArgs>(); } catch (...) {}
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
                    try { args.TryGetPosition(sender, pt); } catch (...) {}
                    if (auto fe = sender.try_as<wux::FrameworkElement>()) {
                        handled = true;
                        auto key = hi.key;
                        PostUi([fe, pt, key]() { ShowCardMenu(fe, pt, key, L""); });
                    }
                }
            }
        }
    } catch (hresult_error const& e) {
        Log(L"[ctx] category hook hresult 0x%08X", (unsigned)e.code().value);
    } catch (...) {}
    if (!handled && g_ccCtxOrig) g_ccCtxOrig(self, senderPtr, argsPtr);
}

static void __cdecl FrameCtx_Hook(void* self, void* senderPtr, void* argsPtr) {
    bool handled = false;
    Log(L"[ctx] frame hook self=%p senderPtr=%p argsPtr=%p", self, senderPtr, argsPtr);
    try {
        void* argsAbi = argsPtr ? *(void**)argsPtr : nullptr;
        if (argsAbi) {
            wuxi::ContextRequestedEventArgs args{nullptr};
            {
                wf::IInspectable ai{nullptr};
                winrt::copy_from_abi(ai, argsAbi);
                try { args = ai.try_as<wuxi::ContextRequestedEventArgs>(); } catch (...) {}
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
                        try { args.TryGetPosition(hi.card, pt); } catch (...) {}
                        handled = true;
                        auto fe = hi.card;
                        auto key = hi.key;
                        PostUi([fe, pt, key]() { ShowCardMenu(fe, pt, key, L""); });
                    }
                } else if (!hit && hi.appName.empty()) {
                    // 只有「全部」区域的空白/卡片间隙才弹「新建分类…」；其他区域交回原生
                    std::wstring chain;
                    if (IsInAllAppsArea(srcDo, &chain)) {
                        if (auto fe = src.try_as<wux::FrameworkElement>()) {
                            wf::Point pt{0, 0};
                            try { args.TryGetPosition(fe, pt); } catch (...) {}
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
        Log(L"[ctx] frame hook hresult 0x%08X", (unsigned)e.code().value);
    } catch (...) {}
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
                try { task(); } catch (hresult_error const& e) { Log(L"[ui] task hresult 0x%08X", (unsigned)e.code().value); } catch (...) {}
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}
static bool RunOnUiThread(HWND core, std::function<void()> task, DWORD timeoutMs) {
    if (!core || !IsWindow(core)) return false;
    DWORD tid = GetWindowThreadProcessId(core, nullptr);
    if (!tid) return false;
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
        swprintf(buf, 256, L"native=%d apps=%d customs=%d ", (int)g_nativeNames.size(), (int)g_appOrder.size(), (int)g_cfg.customs.size());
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
                        try { if (auto b = node.try_as<wuxc::Border>()) radius = b.CornerRadius().TopLeft; } catch (...) {}
                        found = (pw > 100 && ph > 100);
                    }
                }
            } catch (...) {}
            if (found) break;
            int n = 0; try { n = wuxm::VisualTreeHelper::GetChildrenCount(node); } catch (...) {}
            for (int i = n - 1; i >= 0; i--) { try { auto ch = wuxm::VisualTreeHelper::GetChild(node, i); if (ch) st.push_back(ch); } catch (...) {} }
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
        } catch (...) {}
    }
    if (applied) Log(L"[dlg] smoke constrained to panel pos=(%.0f,%.0f) size=(%.0f,%.0f) r=%.1f", px, py, pw, ph, radius);
    return applied;
}

static void Tick(int tick) {
    InstallWindowEventsOnce();
    // 对话框打开：ShowAsync 返回时灰罩弹层可能还没创建好，此后每个 tick 重试一次，成功即停
    if (g_pendingDialogOp && !g_smokeApplied) {
        try { if (ConstrainSmokeLayer()) g_smokeApplied = true; } catch (...) {}
    }
    // 脏标记驱动：配置变更时立即重放；其余靠读取钩子 + 低频兜底
    bool dirty = g_dirty.load();
    uint64_t now = GetTickCount64();
    if (dirty || (now - g_lastApplyMs.load() > 900)) {
        try { ApplyPass(); if (dirty) g_dirty.store(false); } catch (hresult_error const& e) { Log(L"[tick] ApplyPass hresult 0x%08X", (unsigned)e.code().value); } catch (...) {}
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
        try { VisualPass(); } catch (hresult_error const& e) { Log(L"[tick] VisualPass hresult 0x%08X", (unsigned)e.code().value); } catch (...) {}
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
    struct ThunkCheck { char const* name; DWORD rva; BYTE sig[8]; };
    static const BYTE sigGetName[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B};
    static const BYTE sigZoomed[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B};
    static const BYTE sigCatId[8] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8D, 0x41, 0x50};
    static const BYTE sigGetApps[8] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83};
    static const BYTE sigCatGroups[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B};
    static const BYTE sigTileName[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B};
    static const BYTE sigSuiteName[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B};
    static const BYTE sigCreate[8] = {0x4C, 0x8B, 0xDC, 0x53, 0x48, 0x83, 0xEC, 0x40};
    static const BYTE sigCcCtx[8] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41};
    static const BYTE sigFrameCtx[8] = {0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57};

    if (SigCheck(RVA_GET_CATEGORYID, sigCatId, 8)) g_getCategoryId = (GetCatIdFn)(g_base + RVA_GET_CATEGORYID);
    else Log(L"[hook] signature mismatch: get_CategoryId");
    if (SigCheck(RVA_GET_APPS, sigGetApps, 8)) g_getApps = (GetObjFn)(g_base + RVA_GET_APPS);
    else Log(L"[hook] signature mismatch: get_Apps");
    if (SigCheck(RVA_CATEGORIZED_GROUPS, sigCatGroups, 8)) g_getCatGroups = (GetObjFn)(g_base + RVA_CATEGORIZED_GROUPS);
    else Log(L"[hook] signature mismatch: CategorizedGroups");
    if (SigCheck(RVA_TILEVM_GET_NAME, sigTileName, 8)) g_tileGetName = (GetDisplayNameFn)(g_base + RVA_TILEVM_GET_NAME);
    else Log(L"[hook] signature mismatch: tile get_DisplayName");
    if (SigCheck(RVA_SUITEVM_GET_NAME, sigSuiteName, 8)) g_suiteGetName = (GetDisplayNameFn)(g_base + RVA_SUITEVM_GET_NAME);
    else Log(L"[hook] signature mismatch: suite get_DisplayName");
    if (SigCheck(RVA_GET_DISPLAYNAME, sigGetName, 8)) g_getDisplayNameOrig = (GetDisplayNameFn)(g_base + RVA_GET_DISPLAYNAME);
    else Log(L"[hook] signature mismatch: group get_DisplayName");
    if (SigCheck(RVA_GET_ZOOMED_NAME, sigZoomed, 8)) g_getZoomedNameOrig = (GetDisplayNameFn)(g_base + RVA_GET_ZOOMED_NAME);
    else Log(L"[hook] signature mismatch: group get_ZoomedOutDisplayName");
    {
        static const BYTE sigCatOpened[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x8B};
        if (SigCheck(RVA_ON_CATEGORY_OPENED, sigCatOpened, 8)) g_onCategoryOpened = (OnCategoryOpenedFn)(g_base + RVA_ON_CATEGORY_OPENED);
        else Log(L"[hook] signature mismatch: CategoryControl::OnCategoryOpened");
    }
    if (SigCheck(RVA_CREATE_INSTANCE, sigCreate, 8)) {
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
                    // 校验 factory+8 的 vtable 槽位 6 是否为 CreateInstance RVA
                    void** vt = *(void***)((BYTE*)factory + 8);
                    if (vt && (DWORD)((BYTE*)vt[6] - g_base) == RVA_CREATE_INSTANCE) {
                        g_groupFactoryObj = factory; // 持有引用，进程生命周期
                        g_createSelf = (BYTE*)factory + 8;
                        g_createInst = (CreateInstFn)vt[6];
                        Log(L"[hook] group factory ok self=%p", g_createSelf);
                    } else {
                        Log(L"[hook] factory vtable mismatch vt=%p slot6=%p", vt, vt ? vt[6] : nullptr);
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
    int32_t hr = g_getCatGroupsOrig(self, out);
    static std::atomic<uint32_t> busy{0};
    if (hr >= 0 && out && busy.exchange(1) == 0) {
        if (GetTickCount64() - g_lastApplyMs.load() > 120) {
            try { ApplyPass(); } catch (hresult_error const& e) { Log(L"[gg] apply hr 0x%08X", (unsigned)e.code().value); } catch (...) {}
        }
        busy.store(0);
    }
    return hr;
}

static void InstallHooks() {
    int rc = (int)MH_Initialize();
    Log(L"[hook] MH_Initialize=%d", rc);
    static const BYTE sigGetName[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B};
    static const BYTE sigZoomed[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B};
    static const BYTE sigCcCtx[8] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41};
    static const BYTE sigFrameCtx[8] = {0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57};
    auto tryHook = [](DWORD rva, BYTE const* sig, LPVOID detour, LPVOID* orig, char const* name) {
        if (!SigCheck(rva, sig, 8)) { Log(L"[hook] skip %S (signature mismatch)", name); return; }
        int c = (int)MH_CreateHook(g_base + rva, detour, orig);
        if (c != 0) Log(L"[hook] MH_CreateHook %S rc=%d", name, c);
        else Log(L"[hook] hooked %S at rva 0x%X", name, (unsigned)rva);
    };
    tryHook(RVA_GET_DISPLAYNAME, sigGetName, (LPVOID)&GetDisplayName_Hook, (LPVOID*)&g_getDisplayNameOrig, "get_DisplayName");
    tryHook(RVA_GET_ZOOMED_NAME, sigZoomed, (LPVOID)&GetZoomedName_Hook, (LPVOID*)&g_getZoomedNameOrig, "get_ZoomedOutDisplayName");
    tryHook(RVA_CC_ON_CTX, sigCcCtx, (LPVOID)&CategoryCtx_Hook, (LPVOID*)&g_ccCtxOrig, "CategoryControl::OnContextRequested");
    tryHook(RVA_FRAME_ON_CTX, sigFrameCtx, (LPVOID)&FrameCtx_Hook, (LPVOID*)&g_frameCtxOrig, "StartBlendedFlexFrame::OnContextRequested");
    {
        static const BYTE sigAllAppsCtx[8] = {0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57};
        tryHook(RVA_ALLAPPS_ON_CTX, sigAllAppsCtx, (LPVOID)&AllAppsCtx_Hook, (LPVOID*)&g_allAppsCtxOrig, "AllAppsControl::OnContextRequested");
        static const BYTE sigUnivTileCtx[8] = {0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57};
        tryHook(RVA_UNIVTILE_ON_CTX, sigUnivTileCtx, (LPVOID)&UnivTileCtx_Hook, (LPVOID*)&g_univTileCtxOrig, "UniversalTileContainer::OnContextRequested");
        static const BYTE sigCreateFlyout[8] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x56, 0x48};
        tryHook(RVA_CREATE_MENU_FLYOUT, sigCreateFlyout, (LPVOID)&CreateMenuFlyout_Hook, (LPVOID*)&g_createMenuFlyoutOrig, "CreateMenuFlyout");
        static const BYTE sigSeeAllTapped[8] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83};
        tryHook(RVA_SEEALL_TAPPED, sigSeeAllTapped, (LPVOID)&SeeAllTapped_Hook, (LPVOID*)&g_seeAllTappedOrig, "CategoryControl::SeeAllButtonTapped");
        static const BYTE sigApplyTpl[8] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74};
        tryHook(RVA_CC_ON_APPLY_TEMPLATE, sigApplyTpl, (LPVOID)&ApplyTpl_Hook, (LPVOID*)&g_applyTplOrig, "CategoryControl::OnApplyTemplate");
    }
    // 关键：让 ApplyPass 走 trampoline，并在每次读取分组时补齐改动
    {
        static const BYTE sigCatGroups[8] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B};
        if (SigCheck(RVA_CATEGORIZED_GROUPS, sigCatGroups, 8)) {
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
    }
    int e = (int)MH_EnableHook(MH_ALL_HOOKS);
    Log(L"[hook] MH_EnableHook=%d", e);
}

// ============================================================ 入口 / 线程
static DWORD WINAPI WorkerThread(LPVOID) {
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
    {
        std::string raw;
        if (ReadFileUtf8(dataDir + L"\\settings.json", raw)) {
            JVal root;
            size_t i = 0;
            if (JParseValue(raw, i, root) && root.t == JVal::T::Obj) {
                JVal const* lv = root.get("log");
                if (lv && lv->t == JVal::T::Obj) {
                    JVal const* en = lv->get("enabled");
                    if (en && en->t == JVal::T::Bool) logEnabled = en->b;
                    std::string d = lv->str("dir");
                    if (!d.empty()) logDir = U82W(d);
                    std::string f = lv->str("file");
                    if (!f.empty()) logName = U82W(f);
                }
            }
        }
    }
    if (logEnabled) {
        CreateDirectoryW(logDir.c_str(), nullptr);
        g_logPath = logDir + L"\\" + logName;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(g_logPath.c_str(), GetFileExInfoStandard, &fad) && fad.nFileSizeLow > 4 * 1024 * 1024) {
            std::wstring old = g_logPath + L".old";
            DeleteFileW(old.c_str());
            MoveFileW(g_logPath.c_str(), old.c_str());
        }
        g_log = _wfsopen(g_logPath.c_str(), L"a", _SH_DENYNO);
    }
    Log(L"==== w11cat attach pid=%lu ====", GetCurrentProcessId());
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        LoadConfigLocked();
        Log(L"[cfg] loaded customs=%d renames=%d icons=%d appDest=%d", (int)g_cfg.customs.size(), (int)g_cfg.renames.size(), (int)g_cfg.icons.size(), (int)g_cfg.appDest.size());
    }
    for (int i = 0; i < 150 && !g_base; i++) {
        g_base = (BYTE*)GetModuleHandleW(L"StartMenu.dll");
        if (!g_base) Sleep(100);
    }
    if (!g_base) { Log(L"[init] StartMenu.dll not loaded, abort"); return 0; }
    Log(L"[init] StartMenu.dll base=%p", g_base);
    g_runMsg = RegisterWindowMessageW(L"W11CatStudio.RunMsg");
    ResolveFunctions();
    InstallHooks();
    HWND core = nullptr;
    int tick = 0;
    for (;;) {
        if (core && !IsWindow(core)) core = nullptr;
        if (!core) core = FindCoreWindow();
        if (core) {
            g_coreHwnd.store(core);
            int t = tick;
            RunOnUiThread(core, [t]() { Tick(t); }, 2500);
        }
        tick++;
        Sleep(250);
    }
    return 0;
}

extern "C" __declspec(dllexport) void W11Cat_Uninstall() {
    Log(L"[init] W11Cat_Uninstall requested");
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        InitializeCriticalSection(&g_logLock);
        HANDLE t = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
