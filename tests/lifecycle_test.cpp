// DLL lifecycle test: LoadLibrary -> W11Cat_Uninstall (x2, idempotent) ->
// W11Cat_Initialize -> W11Cat_Uninstall -> FreeLibrary, repeated cycles.
// The test process does not have StartMenu.dll loaded, so the worker takes the
// safe "StartMenu not loaded / stop requested" exit path.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>

using UninstallFn = void (*)();
using InitializeFn = BOOL (WINAPI*)();

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) { wprintf(L"usage: lifecycle_test <path-to-w11cat.dll>\n"); return 2; }
    const wchar_t* dllPath = argv[1];
    for (int cycle = 0; cycle < 3; cycle++) {
        HMODULE h = LoadLibraryW(dllPath);
        if (!h) { wprintf(L"FAIL: LoadLibraryW cycle=%d err=%lu\n", cycle, GetLastError()); return 1; }
        auto uninstall = (UninstallFn)GetProcAddress(h, "W11Cat_Uninstall");
        auto initialize = (InitializeFn)GetProcAddress(h, "W11Cat_Initialize");
        if (!uninstall || !initialize) {
            wprintf(L"FAIL: missing exports uninstall=%p initialize=%p\n", (void*)uninstall, (void*)initialize);
            FreeLibrary(h);
            return 1;
        }
        Sleep(120); // let DllMain worker start and block on StartMenu.dll wait
        uninstall();
        uninstall(); // idempotent / repeated call must not crash
        if (!initialize()) { wprintf(L"FAIL: W11Cat_Initialize after uninstall failed cycle=%d\n", cycle); FreeLibrary(h); return 1; }
        Sleep(120);
        uninstall();
        if (!FreeLibrary(h)) { wprintf(L"FAIL: FreeLibrary cycle=%d err=%lu\n", cycle, GetLastError()); return 1; }
        Sleep(80);
    }
    wprintf(L"LIFECYCLE_TEST PASS cycles=3\n");
    return 0;
}
