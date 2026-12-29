// w11cat-watch.exe — 无窗口常驻跟随注入器
// 轮询 StartMenuExperienceHost.exe，宿主启动/重启后自动注入同目录的 w11cat.dll。
// 用 Windows 子系统编译（无控制台），登录自启时不会闪任何窗口；
// 同一会话只跑一个实例，重复触发直接退出。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <cstdio>
#include <cwchar>
#include <cstdarg>
#include <string>
#include <map>

static CRITICAL_SECTION g_logLock;
static std::wstring g_logPath;
static bool g_logReady = false;

static void LogLine(const wchar_t* fmt, ...) {
    if (!g_logReady) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t msg[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vswprintf(msg, 2048, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    wchar_t line[2200];
    int m = swprintf(line, 2200, L"[%02d:%02d:%02d.%03d] %s\r\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
    if (m <= 0) return;
    int need = WideCharToMultiByte(CP_UTF8, 0, line, m, nullptr, 0, nullptr, nullptr);
    if (need <= 0) return;
    std::string u8((size_t)need, '\0');
    WideCharToMultiByte(CP_UTF8, 0, line, m, u8.data(), need, nullptr, nullptr);
    EnterCriticalSection(&g_logLock);
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_logPath.c_str(), L"ab") == 0 && f) {
        fwrite(u8.data(), 1, u8.size(), f);
        fclose(f);
    }
    LeaveCriticalSection(&g_logLock);
}

static void RotateLogIfNeeded() {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(g_logPath.c_str(), GetFileExInfoStandard, &fad)) return;
    ULONGLONG sz = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    if (sz < 1024ULL * 1024ULL) return;
    std::wstring old = g_logPath + L".old";
    DeleteFileW(old.c_str());
    MoveFileExW(g_logPath.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
}

static void InitLog() {
    InitializeCriticalSection(&g_logLock);
    wchar_t base[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    std::wstring dir;
    if (n > 0 && n < MAX_PATH) {
        dir = base;
        dir += L"\\w11cat\\logs";
    }
    if (!dir.empty()) {
        // 逐级创建：%LOCALAPPDATA%\w11cat 与 \logs
        std::wstring step = base;
        step += L"\\w11cat";
        CreateDirectoryW(step.c_str(), nullptr);
        CreateDirectoryW(dir.c_str(), nullptr);
        g_logPath = dir + L"\\watch.log";
        g_logReady = true;
        RotateLogIfNeeded();
    }
}

static bool FileExistsW(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// 进程创建时间作为身份标识：同一 pid 被复用时创建时间不同，可据此判断要不要重新注入
static ULONGLONG ProcStartKey(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    FILETIME c{}, e{}, k{}, u{};
    ULONGLONG key = 0;
    if (GetProcessTimes(h, &c, &e, &k, &u)) key = ((ULONGLONG)c.dwHighDateTime << 32) | c.dwLowDateTime;
    CloseHandle(h);
    return key;
}

// 该进程是否已经加载了 w11cat.dll（模块快照失败时返回 false，交给注入流程判定）
static bool HasModule(DWORD pid, const wchar_t* moduleName) {
    // Toolhelp 模块快照首次调用常返回 ERROR_BAD_LENGTH，必须重试
    HANDLE snap = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 5; attempt++) {
        snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (snap != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_BAD_LENGTH) return false;
        Sleep(10);
    }
    if (snap == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    bool found = false;
    if (Module32FirstW(snap, &me)) {
        do {
            if (_wcsicmp(me.szModule, moduleName) == 0) { found = true; break; }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

static bool Inject(DWORD pid, const std::wstring& dll, std::wstring& err) {
    HANDLE hp = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                            PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
    if (!hp) {
        err = L"OpenProcess err=" + std::to_wstring(GetLastError());
        return false;
    }
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    auto loadLib = (LPTHREAD_START_ROUTINE)GetProcAddress(k32, "LoadLibraryW");
    if (!loadLib) { CloseHandle(hp); err = L"GetProcAddress LoadLibraryW failed"; return false; }

    size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(hp, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) { CloseHandle(hp); err = L"VirtualAllocEx err=" + std::to_wstring(GetLastError()); return false; }
    SIZE_T written = 0;
    if (!WriteProcessMemory(hp, mem, dll.c_str(), bytes, &written)) {
        VirtualFreeEx(hp, mem, 0, MEM_RELEASE);
        CloseHandle(hp);
        err = L"WriteProcessMemory err=" + std::to_wstring(GetLastError());
        return false;
    }
    DWORD tid = 0;
    HANDLE th = CreateRemoteThread(hp, nullptr, 0, loadLib, mem, 0, &tid);
    if (!th) {
        VirtualFreeEx(hp, mem, 0, MEM_RELEASE);
        CloseHandle(hp);
        err = L"CreateRemoteThread err=" + std::to_wstring(GetLastError());
        return false;
    }
    WaitForSingleObject(th, 15000);
    DWORD code = 0;
    GetExitCodeThread(th, &code);
    CloseHandle(th);
    VirtualFreeEx(hp, mem, 0, MEM_RELEASE);
    CloseHandle(hp);
    if (code == 0) { err = L"LoadLibraryW returned 0（宿主内加载失败）"; return false; }
    wchar_t buf[64];
    swprintf(buf, 64, L"0x%llX", (unsigned long long)code);
    err = buf;
    return true;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    // 单实例：计划任务每 2 分钟重复触发，已在跑时直接退出
    HANDLE mtx = CreateMutexW(nullptr, TRUE, L"Local\\w11cat_watch_singleton");
    if (mtx && GetLastError() == ERROR_ALREADY_EXISTS) return 0;

    InitLog();

    std::wstring dll;
    int interval = 800;  // 800ms 轮询：宿主启动后最多 0.8 秒被注入，CPU 占用比 300ms 低一个量级
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; i++) {
            if (_wcsicmp(argv[i], L"--dll") == 0 && i + 1 < argc) dll = argv[++i];
            else if (_wcsicmp(argv[i], L"--interval") == 0 && i + 1 < argc) interval = _wtoi(argv[++i]);
        }
        LocalFree(argv);
    }
    if (dll.empty()) {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring p = exe;
        size_t pos = p.find_last_of(L"\\/");
        if (pos != std::wstring::npos) p = p.substr(0, pos);
        dll = p + L"\\w11cat.dll";
    }
    if (dll.find(L'\\') == std::wstring::npos) {
        wchar_t cwd[MAX_PATH]{};
        GetCurrentDirectoryW(MAX_PATH, cwd);
        dll = std::wstring(cwd) + L"\\" + dll;
    }
    if (!FileExistsW(dll)) {
        LogLine(L"watcher start pid=%lu 但 DLL 不存在: %s", GetCurrentProcessId(), dll.c_str());
        return 1;
    }
    if (interval < 100) interval = 100;
    LogLine(L"watcher start pid=%lu dll=%s interval=%d", GetCurrentProcessId(), dll.c_str(), interval);

    std::map<DWORD, ULONGLONG> retryAfter;  // 注入失败后 30 秒内不重试，避免刷日志
    std::map<DWORD, ULONGLONG> lastInject;  // 同一 pid 的注入节流
    std::map<DWORD, int> failCount;
    std::map<DWORD, ULONGLONG> injectedAt;  // pid -> 进程创建时间：已注入的宿主不再做模块快照
    bool firstRound = true;

    for (;;) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe)) {
                do {
                    if (_wcsicmp(pe.szExeFile, L"StartMenuExperienceHost.exe") != 0) continue;
                    DWORD pid = pe.th32ProcessID;
                    if (pid == 0 || pid == GetCurrentProcessId()) continue;
                    ULONGLONG startKey = ProcStartKey(pid);
                    if (startKey) {
                        auto ii = injectedAt.find(pid);
                        if (ii != injectedAt.end() && ii->second == startKey) continue;
                    }
                    if (HasModule(pid, L"w11cat.dll")) {
                        if (startKey) injectedAt[pid] = startKey;
                        continue;
                    }
                    ULONGLONG now = GetTickCount64();
                    auto it = retryAfter.find(pid);
                    if (it != retryAfter.end() && now < it->second) continue;
                    // 同一 pid 至少间隔 5 秒才再次尝试，避免快照偶发失败时把引用计数刷爆
                    auto li = lastInject.find(pid);
                    if (li != lastInject.end() && now - li->second < 5000) continue;
                    lastInject[pid] = now;
                    std::wstring res;
                    if (Inject(pid, dll, res)) {
                        failCount.erase(pid);
                        retryAfter.erase(pid);
                        if (startKey) injectedAt[pid] = startKey;
                        LogLine(L"injected pid=%lu module=0x%s", pid, res.c_str() + 2);
                    } else {
                        int fc = ++failCount[pid];
                        retryAfter[pid] = now + 30000;
                        if (fc <= 3 || (fc % 100) == 0) LogLine(L"inject FAILED pid=%lu %s (try %d)", pid, res.c_str(), fc);
                    }
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
        if (firstRound) { firstRound = false; }
        Sleep((DWORD)interval);
    }
    return 0;
}
