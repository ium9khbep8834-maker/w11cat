// Offline C++ unit tests for extracted safety-critical modules.
// Build: see tests/run_tests.ps1. Exits non-zero on any failure.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "model/json.h"
#include "platform/file_utils.h"
#include "storage/config_store.h"
#include "image_limits.h"
#include "watch/sha256.h"
#include "watch/inject_policy.h"
#include "rva_table.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, name) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; printf("FAIL: %s (line %d)\n", name, __LINE__); } \
} while (0)

static std::wstring TempFile(const wchar_t* suffix) {
    wchar_t base[MAX_PATH]{};
    GetTempPathW(MAX_PATH, base);
    wchar_t name[128];
    swprintf(name, 128, L"w11cat_unittest_%lu_%s", GetCurrentProcessId(), suffix);
    return std::wstring(base) + name;
}

static void TestJson() {
    JVal v;
    CHECK(JParseDocument("{\"a\":1,\"b\":[true,\"x\",null],\"c\":-2.5}", v), "json valid parse");
    CHECK(v.t == JVal::T::Obj && v.str("b") == "", "json object shape");
    CHECK(v.get("b") && v.get("b")->t == JVal::T::Arr && v.get("b")->a.size() == 3, "json array size");
    CHECK(v.get("b")->a[0].t == JVal::T::Bool && v.get("b")->a[0].b, "json bool");
    CHECK(v.get("b")->a[1].s == "x", "json string value");
    CHECK(v.get("c") && v.get("c")->t == JVal::T::Num, "json number");

    JVal bad;
    CHECK(!JParseDocument("{bad}", bad), "json malformed rejected");
    CHECK(!JParseDocument("[1,]", bad), "json trailing comma rejected");
    CHECK(!JParseDocument("{} trailing", bad), "json trailing data rejected");
    CHECK(!JParseDocument("{\"a\":1}   \n\t ", bad) == false, "json trailing ws accepted");
    CHECK(!JParseDocument("\"a\nb\"", bad), "json raw control char rejected");

    std::string deep;
    for (int i = 0; i < 40; i++) deep += "[";
    for (int i = 0; i < 40; i++) deep += "]";
    CHECK(!JParseDocument(deep, bad), "json deep nesting rejected");

    std::string longStr = "\"" + std::string(5000, 'a') + "\"";
    CHECK(!JParseDocument(longStr, bad), "json long string rejected");

    std::string bigArr = "[";
    for (int i = 0; i < 2049; i++) { if (i) bigArr += ","; bigArr += "0"; }
    bigArr += "]";
    CHECK(!JParseDocument(bigArr, bad), "json oversize array rejected");

    JVal uni;
    CHECK(JParseDocument("\"\\u4E2D\\uD83D\\uDE00\"", uni) && uni.t == JVal::T::Str, "json unicode surrogate parse");
    CHECK(uni.s.size() == 7 && (unsigned char)uni.s[0] == 0xE4 && (unsigned char)uni.s[3] == 0xF0, "json unicode utf8 encoding");

    std::string esc = JEsc("a\"b\\c\n\x01");
    CHECK(esc == "a\\\"b\\\\c\\n\\u0001", "json escape");
}

static void TestFileUtils() {
    std::wstring safe = SafeLocalPath(L"C:\\Windows\\win.ini", 1024);
    CHECK(!safe.empty() && _wcsicmp(safe.c_str(), L"C:\\Windows\\win.ini") == 0, "path valid absolute");
    CHECK(SafeLocalPath(L"C:\\foo\\..\\Windows\\win.ini", 1024).empty(), "path traversal rejected");
    CHECK(SafeLocalPath(L"\\\\server\\share\\x", 1024).empty(), "path UNC rejected");
    CHECK(SafeLocalPath(L"\\\\?\\C:\\Windows\\win.ini", 1024).empty(), "path device prefix rejected");
    CHECK(SafeLocalPath(L"relative\\x", 1024).empty(), "path relative rejected");
    CHECK(SafeLocalPath(L"C:\\dir\\NUL", 1024).empty(), "path reserved device rejected");
    CHECK(SafeLocalPath(L"C:\\dir\\file:stream", 1024).empty(), "path ADS colon rejected");
    CHECK(SafeLocalPath(L"C:\\dir\\a\x01" L"b", 1024).empty(), "path control char rejected");
    CHECK(SafeLocalPath(L"C:\\" + std::wstring(2000, L'a'), 1024).empty(), "path too long rejected");

    std::string u8 = W2U8(L"中文测试");
    CHECK(!u8.empty() && U82W(u8) == L"中文测试", "utf8 roundtrip");
    std::wstring tr = L"  \x3000 hello \t ";
    TrimW(tr);
    CHECK(tr == L"hello", "trim unicode whitespace");

    std::wstring tf = TempFile(L"file.txt");
    std::string payload(200, 'Z');
    CHECK(WriteFileUtf8(tf, payload), "atomic utf8 write");
    std::string readBack;
    CHECK(ReadFileUtf8(tf, readBack, 1024) && readBack == payload, "utf8 read back");
    readBack.clear();
    CHECK(!ReadFileUtf8(tf, readBack, 5), "utf8 read size limit enforced");
    CHECK(!WriteFileUtf8(tf, std::string(9 * 1024 * 1024, 'A')), "oversize write rejected");
    DeleteFileW(tf.c_str());
}

static void TestConfig() {
    std::wstring cf = TempFile(L"config.json");
    g_cfgPath = cf;
    std::string legacy =
        "{\n  \"version\": 1,\n  \"customs\": [{\"id\":\"c1\",\"name\":\"MyCat\",\"apps\":[\"AppA\",\"AppB\"]}],\n"
        "  \"renames\": {\"cat:1\":\"Renamed\"},\n"
        "  \"icons\": {\"cat:1\":{\"path\":\"C:\\\\tmp\\\\..\\\\evil.png\",\"glyph\":\"\\uE721\"}},\n"
        "  \"appDest\": {\"AppA\":\"custom:c1\"}\n}\n";
    CHECK(WriteFileUtf8(cf, legacy), "write legacy config");
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        LoadConfigLocked();
        CHECK(g_cfg.customs.size() == 1 && g_cfg.customs[0].name == L"MyCat", "legacy config custom loaded");
        CHECK(g_cfg.customs[0].apps.size() == 2, "legacy config apps loaded");
        CHECK(g_cfg.renames[L"cat:1"] == L"Renamed", "legacy rename loaded");
        CHECK(g_cfg.appDest[L"AppA"] == L"custom:c1", "legacy appDest loaded");
        auto it = g_cfg.icons.find(L"cat:1");
        CHECK(it != g_cfg.icons.end(), "icon entry kept for glyph");
        if (it != g_cfg.icons.end()) CHECK(it->second.first.empty(), "unsafe icon path dropped on load");
    }
    CHECK(WriteFileUtf8(cf, "{ not valid json"), "write corrupt config");
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        LoadConfigLocked();
        CHECK(g_cfg.customs.empty() && g_cfg.renames.empty() && g_cfg.appDest.empty(), "corrupt config falls back to defaults");
    }
    std::string huge = "{\"renames\":{\"cat:1\":\"" + std::string(5000, 'x') + "\"}}";
    WriteFileUtf8(cf, huge);
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        LoadConfigLocked();
        CHECK(g_cfg.renames.empty(), "oversize config string rejected");
    }
    std::string tooMany = "{\"customs\":[";
    for (int i = 0; i < 70; i++) {
        if (i) tooMany += ",";
        tooMany += "{\"id\":\"c" + std::to_string(i) + "\",\"name\":\"N\"}";
    }
    tooMany += "]}";
    WriteFileUtf8(cf, tooMany);
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        LoadConfigLocked();
        CHECK(g_cfg.customs.size() == 64, "custom category count capped");
    }
    DeleteFileW(cf.c_str());
    g_cfgPath.clear();
}

static void TestImageLimits() {
    CHECK(!w11img::FileSizeAllowed(0), "image empty file rejected");
    CHECK(w11img::FileSizeAllowed(1) && w11img::FileSizeAllowed(w11img::kMaxFileBytes), "image file size boundary");
    CHECK(!w11img::FileSizeAllowed(w11img::kMaxFileBytes + 1), "image file size over limit rejected");
    CHECK(w11img::DimensionsAllowed(4096, 1024), "image pixels at limit allowed");
    CHECK(!w11img::DimensionsAllowed(4096, 1025), "image pixels over limit rejected");
    CHECK(!w11img::DimensionsAllowed(4097, 1), "image dimension over limit rejected");
    CHECK(!w11img::DimensionsAllowed(0, 10), "image zero dimension rejected");
    CHECK(!w11img::DimensionsAllowed(~0ULL, 2), "image pixel overflow rejected");
}

static void TestCryptoAndPolicy() {
    CHECK(w11sha::HexOf("abc", 3) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256 abc");
    CHECK(w11sha::HexOf("", 0) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "sha256 empty");
    CHECK(w11sha::HexOf("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56) ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", "sha256 56-byte vector");

    CHECK(w11policy::ShouldFreeRemoteMemoryAfterWait(WAIT_OBJECT_0), "remote memory freed after WAIT_OBJECT_0");
    CHECK(!w11policy::ShouldFreeRemoteMemoryAfterWait(WAIT_TIMEOUT), "remote memory NOT freed on WAIT_TIMEOUT");
    CHECK(!w11policy::ShouldFreeRemoteMemoryAfterWait(WAIT_FAILED), "remote memory NOT freed on WAIT_FAILED");

    CHECK(wcslen(w11rva::kSupportedStartMenuVersion) > 0, "rva supported version set");
    CHECK(w11rva::RVA_GET_DISPLAYNAME == 0x054460 && w11rva::RVA_CATEGORIZED_GROUPS == 0x2D4150, "rva constants match verified build");
    CHECK(w11rva::SIG_GET_DISPLAYNAME[0] == 0x40 && w11rva::SIG_CATEGORIZED_GROUPS[0] == 0x40, "rva signatures present");
}

int main() {
    TestJson();
    TestFileUtils();
    TestConfig();
    TestImageLimits();
    TestCryptoAndPolicy();
    printf("UNIT_TESTS pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
