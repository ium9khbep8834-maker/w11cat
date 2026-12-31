// Offline C++ unit tests for extracted safety-critical modules.
// Build: see tests/run_tests.ps1. Exits non-zero on any failure.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "model/json.h"
#include "model/app_registry.h"
#include "model/category_model.h"
#include "model/category_tree.h"
#include "model/panel_nav.h"
#include "model/card_layout.h"
#include "model/startmenu_classes.h"
#include "platform/file_utils.h"
#include "storage/config_store.h"
#include "image_limits.h"
#include "watch/sha256.h"
#include "watch/inject_policy.h"
#include "rva_table.h"
#include "runtime/lifecycle_core.h"
#include "core/perf_stats.h"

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

static void TestJsonStrict() {
    JVal v;
    // Valid numbers per RFC 8259
    CHECK(JParseDocument("0", v) && v.t == JVal::T::Num && v.n == 0.0, "json number 0");
    CHECK(JParseDocument("-0", v) && v.t == JVal::T::Num, "json number -0");
    CHECK(JParseDocument("1.5e-3", v) && v.t == JVal::T::Num && v.n == 0.0015, "json number exponent");
    CHECK(JParseDocument("-12.75E+2", v) && v.t == JVal::T::Num && v.n == -1275.0, "json number negative exponent");
    CHECK(JParseDocument("{\"a\":1234567890}", v) && v.get("a") && v.get("a")->n == 1234567890.0, "json number in object");

    // Invalid numbers: NaN/Infinity, signs, leading zeros, dots, exponents, overflow
    char const* badNums[] = {
        "NaN", "Infinity", "-Infinity", "nan", "inf",
        "+1", "01", "-01", "00", ".5", "-.5", "1.", "1.e2", "1e", "1e+", "1e-", "1e2.5",
        "--1", "-", "+", "0x10", "1_000", "1e400", "-1e400", "1e999999", "1.7976931348623159e308"
    };
    CHECK(JParseDocument("1e308", v) && v.t == JVal::T::Num, "json large finite number accepted");
    for (auto* n : badNums) {
        JVal b;
        std::string doc = n;
        CHECK(!JParseDocument(doc, b), (std::string("json invalid number rejected: ") + n).c_str());
        CHECK(!JParseDocument(std::string("[") + n + "]", b), (std::string("json invalid number in array rejected: ") + n).c_str());
    }

    // Duplicate keys rejected
    JVal b;
    CHECK(!JParseDocument("{\"a\":1,\"a\":2}", b), "json duplicate key rejected");
    CHECK(!JParseDocument("{\"a\":1,\"b\":{\"x\":1,\"x\":2}}", b), "json duplicate nested key rejected");
    CHECK(JParseDocument("{\"a\":1,\"b\":2}", b) && b.o.size() == 2, "json distinct keys accepted");

    // Invalid UTF-8 / surrogate handling
    CHECK(!JParseDocument(std::string("\"") + "\xFF" + "\"", b), "json invalid utf8 0xFF rejected");
    CHECK(!JParseDocument(std::string("\"") + "\xC0\xAF" + "\"", b), "json overlong utf8 rejected");
    CHECK(!JParseDocument(std::string("\"") + "\xE0\x80\xAF" + "\"", b), "json overlong 3-byte utf8 rejected");
    CHECK(!JParseDocument(std::string("\"") + "\xED\xA0\x80" + "\"", b), "json raw utf8 surrogate rejected");
    CHECK(!JParseDocument(std::string("\"") + "\xC2" + "\"", b), "json truncated utf8 rejected");
    CHECK(!JParseDocument("\"\\uD800\"", b), "json lone high surrogate escape rejected");
    CHECK(!JParseDocument("\"\\uDC00\"", b), "json lone low surrogate escape rejected");
    CHECK(!JParseDocument("\"\\uD800\\u0041\"", b), "json high surrogate followed by non-low rejected");
    CHECK(!JParseDocument("\"\\u12G4\"", b), "json malformed unicode escape rejected");
    CHECK(!JParseDocument("\"\\uD800\\uD800\"", b), "json double high surrogate rejected");
    CHECK(JParseDocument("\"\\uD83D\\uDE00\"", b) && b.t == JVal::T::Str && b.s.size() == 4, "json valid surrogate pair accepted");
    CHECK(!IsValidUtf8("\xF4\x90\x80\x80"), "utf8 > U+10FFFF rejected");
    CHECK(IsValidUtf8("ok\xE4\xB8\xAD\xF0\x9F\x98\x80"), "utf8 valid mixed accepted");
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
    DeleteFileW(cf.c_str());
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

// Schema versioning: v1 migrates in memory, corrupt files are backed up, and a
// newer-than-supported version puts the store into read-only mode without
// touching the original file.
static void TestConfigStatuses() {
    std::wstring cf = TempFile(L"status.json");
    g_cfgPath = cf;
    DeleteFileW(cf.c_str());
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        CHECK(LoadConfigLocked() == ConfigLoadStatus::Missing, "status: missing file -> Missing");
        CHECK(!g_configReadOnly, "status: missing file not read-only");
    }
    WriteFileUtf8(cf, "{\"version\": 3, \"renames\": {\"cat:1\": \"V3\"}}");
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        CHECK(LoadConfigLocked() == ConfigLoadStatus::Loaded, "status: current version -> Loaded");
        CHECK(g_cfg.renames[L"cat:1"] == L"V3", "status: v3 config value loaded");
        CHECK(!g_configReadOnly, "status: v3 config writable");
        CHECK(SerializeConfigLocked().find("\"version\": 3") != std::string::npos, "status: v3 serialized as version 3");
    }
    WriteFileUtf8(cf, "{\"version\": 2, \"renames\": {\"cat:1\": \"V2\"}}");
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        CHECK(LoadConfigLocked() == ConfigLoadStatus::Migrated, "status: v2 -> Migrated");
        CHECK(g_cfg.renames[L"cat:1"] == L"V2", "status: v2 config value loaded");
        CHECK(!g_configReadOnly, "status: v2 config writable");
        CHECK(FileExistsW(cf + L".v2.bak"), "status: v2 pre-migration backup created");
        CHECK(SerializeConfigLocked().find("\"version\": 3") != std::string::npos, "status: v2 serialized as version 3");
    }
    WriteFileUtf8(cf, "{\"version\": 1, \"renames\": {\"cat:1\": \"Legacy\"}}");
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        CHECK(LoadConfigLocked() == ConfigLoadStatus::Migrated, "status: v1 -> Migrated");
        CHECK(g_cfg.renames[L"cat:1"] == L"Legacy", "status: v1 value loaded");
        CHECK(!g_configReadOnly, "status: migrated config writable");
    }
    WriteFileUtf8(cf, "{ broken");
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        CHECK(LoadConfigLocked() == ConfigLoadStatus::RecoveredCorrupt, "status: corrupt -> RecoveredCorrupt");
        CHECK(g_cfg.renames.empty(), "status: corrupt defaults");
        CHECK(FileExistsW(cf + L".corrupt.bak"), "status: corrupt config backed up");
    }
    std::string future = "{\"version\": 99, \"renames\": {\"cat:1\": \"Future\"}}";
    WriteFileUtf8(cf, future);
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        CHECK(LoadConfigLocked() == ConfigLoadStatus::UnsupportedVersion, "status: future version -> UnsupportedVersion");
        CHECK(g_configReadOnly, "status: future version is read-only");
        CHECK(g_cfg.renames.empty(), "status: future version uses defaults in memory");
        std::string onDisk;
        CHECK(ReadFileUtf8(cf, onDisk, 4096) && onDisk == future, "status: future version file preserved byte-for-byte");
        CHECK(FileExistsW(cf + L".v99.bak"), "status: future version backup copy created");
    }
    DeleteFileW((cf + L".corrupt.bak").c_str());
    DeleteFileW((cf + L".v99.bak").c_str());
    DeleteFileW(cf.c_str());
    g_cfgPath.clear();
    g_configReadOnly = false;
}

static void TestAppRegistry() {
    AppRegistry reg;
    AppSnapshot s1;
    s1.apps = { {L"Alpha", 1, 0x100}, {L"Beta", 1, 0x200}, {L"Gamma", 2, 0x300} };
    RegistryUpdate u1 = reg.Update(s1);
    CHECK(u1.liveOrder.size() == 3 && u1.observationIds.size() == 3, "registry: first snapshot live count");
    CHECK(u1.anyChange, "registry: first snapshot changed");
    CHECK(reg.PresentCount() == 3, "registry: present count 3");
    std::vector<AppId> ids1 = u1.observationIds;

    RegistryUpdate u2 = reg.Update(s1);
    CHECK(!u2.anyChange, "registry: identical snapshot -> no change");
    CHECK(u2.observationIds == ids1, "registry: identical snapshot keeps ids");

    // VM object rebuilt (new vmKey), same name + native category -> same AppId.
    AppSnapshot s2;
    s2.apps = { {L"Alpha", 1, 0x900}, {L"Beta", 1, 0x901}, {L"Gamma", 2, 0x902} };
    RegistryUpdate u3 = reg.Update(s2);
    CHECK(u3.observationIds == ids1, "registry: VM rebuild keeps ids by name+native category");
    CHECK(!u3.anyChange, "registry: VM rebuild only -> no semantic change");

    // Same VM object renamed -> same AppId, rename reported.
    AppSnapshot s3;
    s3.apps = { {L"Alpha2", 1, 0x900}, {L"Beta", 1, 0x901}, {L"Gamma", 2, 0x902} };
    RegistryUpdate u4 = reg.Update(s3);
    CHECK(u4.observationIds[0] == ids1[0], "registry: rename keeps id via vmKey");
    CHECK(u4.renamed.size() == 1 && u4.renamed[0].first == L"Alpha" && u4.renamed[0].second == L"Alpha2", "registry: rename reported");
    CHECK(reg.FindById(ids1[0]) && reg.FindById(ids1[0])->name == L"Alpha2", "registry: renamed entry updated");

    // App moves between native categories with a fresh VM -> same AppId via name.
    AppSnapshot s4;
    s4.apps = { {L"Alpha2", 1, 0xA00}, {L"Beta", 1, 0xA01}, {L"Gamma", 3, 0xA02} };
    RegistryUpdate u5 = reg.Update(s4);
    CHECK(u5.observationIds[2] == ids1[2], "registry: native category move keeps id by name");
    CHECK(reg.FindById(ids1[2]) && reg.FindById(ids1[2])->nativeCat == 3, "registry: native category updated");

    // Duplicate display names are never collapsed.
    AppRegistry dup;
    AppSnapshot sd;
    sd.apps = { {L"Dup", 1, 0xB01}, {L"Dup", 1, 0xB02} };
    RegistryUpdate ud = dup.Update(sd);
    CHECK(ud.observationIds.size() == 2 && ud.observationIds[0] != ud.observationIds[1], "registry: duplicate names get distinct ids");
    CHECK(dup.FindAllByName(L"Dup").size() == 2, "registry: FindAllByName returns both duplicates");
    CHECK(dup.FindByNameFirst(L"Dup") != nullptr, "registry: FindByNameFirst returns one");

    // Removal: absent for kPruneAfterGenerations snapshots, then pruned.
    AppRegistry pr;
    pr.Update(s1);
    AppSnapshot sNoGamma;
    sNoGamma.apps = { {L"Alpha", 1, 0x100}, {L"Beta", 1, 0x200} };
    for (int i = 0; i < AppRegistry::kPruneAfterGenerations - 1; i++) {
        RegistryUpdate ur = pr.Update(sNoGamma);
        CHECK(ur.liveOrder.size() == 2 && ur.removedNames.empty(), "registry: absent app retained before prune threshold");
        CHECK(pr.PresentCount() == 2, "registry: absent app not present");
    }
    RegistryUpdate last = pr.Update(sNoGamma);
    CHECK(last.removedNames.size() == 1 && last.removedNames[0] == L"Gamma", "registry: pruned after threshold");
    CHECK(pr.FindByNameFirst(L"Gamma") == nullptr, "registry: pruned entry gone");
    pr.Clear();
    CHECK(pr.PresentCount() == 0 && pr.PresentOrder().empty(), "registry: Clear empties state");

    // ---- stage 2 supplemental production-integration scenarios ----
    // 1) Consecutive identical complete snapshots keep ids and PresentOrder stable.
    {
        AppRegistry r;
        AppSnapshot s;
        s.apps = { {L"One", 1, 0xD01}, {L"Two", 2, 0xD02}, {L"Three", 3, 0xD03} };
        RegistryUpdate a = r.Update(s);
        std::vector<AppId> orderA = r.PresentOrder();
        RegistryUpdate b = r.Update(s);
        CHECK(a.observationIds.size() == 3 && b.observationIds == a.observationIds, "registry2: identical snapshots keep ids");
        CHECK(r.PresentOrder() == orderA && orderA == a.liveOrder, "registry2: identical snapshots keep PresentOrder");
        CHECK(!b.anyChange, "registry2: identical snapshot no change");
    }
    // 2) vmKey == 0 falls back to name + nativeCat, then name alone for category move.
    {
        AppRegistry r;
        AppSnapshot s;
        s.apps = { {L"NoVm", 1, 0}, {L"Other", 2, 0xE02} };
        RegistryUpdate u1 = r.Update(s);
        AppId id0 = u1.observationIds[0];
        RegistryUpdate u2 = r.Update(s);
        CHECK(u2.observationIds[0] == id0, "registry2: vmKey=0 same name+cat keeps id");
        AppSnapshot sMove;
        sMove.apps = { {L"NoVm", 3, 0}, {L"Other", 2, 0xE02} };
        RegistryUpdate u3 = r.Update(sMove);
        CHECK(u3.observationIds[0] == id0 && r.FindById(id0)->nativeCat == 3, "registry2: vmKey=0 category move keeps id via name");
        AppRegistry dup;
        AppSnapshot sd;
        sd.apps = { {L"NoVmDup", 1, 0}, {L"NoVmDup", 1, 0} };
        RegistryUpdate ud = dup.Update(sd);
        CHECK(ud.observationIds.size() == 2 && ud.observationIds[0] != ud.observationIds[1], "registry2: vmKey=0 duplicate names still get distinct ids");
    }
    // 3) Absent one/two rounds then reappear: counter resets, identity preserved.
    {
        AppRegistry r;
        AppSnapshot full;
        full.apps = { {L"Alpha", 1, 0xF01}, {L"Beta", 1, 0xF02}, {L"Gamma", 2, 0xF03} };
        RegistryUpdate base = r.Update(full);
        AppId gamma = base.observationIds[2];
        AppSnapshot noGamma;
        noGamma.apps = { {L"Alpha", 1, 0xF01}, {L"Beta", 1, 0xF02} };
        RegistryUpdate miss1 = r.Update(noGamma);
        CHECK(r.FindById(gamma) && !r.FindById(gamma)->present && r.FindById(gamma)->absentGenerations == 1, "registry2: absent 1 round increments counter");
        CHECK(miss1.liveOrder.size() == 2, "registry2: absent app not in liveOrder");
        RegistryUpdate back1 = r.Update(full);
        CHECK(back1.observationIds[2] == gamma && r.FindById(gamma)->present && r.FindById(gamma)->absentGenerations == 0, "registry2: reappear after 1 round keeps id and resets counter");
        r.Update(noGamma);
        r.Update(noGamma);
        CHECK(r.FindById(gamma) && !r.FindById(gamma)->present && r.FindById(gamma)->absentGenerations == 2, "registry2: absent 2 rounds counter=2");
        RegistryUpdate back2 = r.Update(full);
        CHECK(back2.observationIds[2] == gamma && r.FindById(gamma)->present && r.FindById(gamma)->absentGenerations == 0, "registry2: reappear after 2 rounds keeps id and resets counter");
    }
    // 4) Clear then rescan does not reuse old runtime state (renames/absent state gone).
    {
        AppRegistry r;
        AppSnapshot s;
        s.apps = { {L"Orig", 1, 0x111} };
        r.Update(s);
        AppSnapshot renamed;
        renamed.apps = { {L"Renamed", 1, 0x111} };
        r.Update(renamed);
        r.Update(AppSnapshot{});
        r.Clear();
        AppSnapshot fresh;
        fresh.apps = { {L"Orig", 1, 0x222}, {L"New", 2, 0x223} };
        RegistryUpdate u = r.Update(fresh);
        CHECK(u.anyChange && r.All().size() == 2 && r.PresentCount() == 2, "registry2: rescan after Clear starts fresh");
        CHECK(r.FindById(1) && r.FindById(1)->name == L"Orig" && r.FindById(1)->absentGenerations == 0, "registry2: Clear resets old rename/absent state");
    }
    // 5) observationIds align 1:1 with input observations (duplicates included).
    {
        AppRegistry r;
        AppSnapshot s;
        s.apps = { {L"Same", 1, 0x201}, {L"Same", 2, 0x202}, {L"Zero", -1, 0}, {L"Same", 1, 0x203} };
        RegistryUpdate u = r.Update(s);
        bool aligned = u.observationIds.size() == s.apps.size();
        std::set<AppId> ids;
        for (size_t i = 0; aligned && i < s.apps.size(); i++) {
            AppEntry const* e = r.FindById(u.observationIds[i]);
            if (!e || e->name != s.apps[i].name || e->nativeCat != s.apps[i].nativeCat) aligned = false;
            ids.insert(u.observationIds[i]);
        }
        CHECK(aligned, "registry2: observationIds align with every input observation");
        CHECK(ids.size() == s.apps.size(), "registry2: duplicate names yield distinct observation ids");
    }
    // 6) Same-name apps in different native categories: explicit config semantics and
    //    per-entry native fallback (config keyed by display name still applies to both).
    {
        AppRegistry r;
        AppSnapshot s;
        s.apps = { {L"Dup", 1, 0x301}, {L"Dup", 2, 0x302} };
        RegistryUpdate u = r.Update(s);
        std::vector<AppEntry const*> all = r.FindAllByName(L"Dup");
        CHECK(all.size() == 2 && u.observationIds[0] != u.observationIds[1], "registry2: same-name cross-cat apps get distinct ids");
        CHECK(all.size() == 2 && all[0]->nativeCat == 1 && all[1]->nativeCat == 2, "registry2: same-name cross-cat entries keep separate nativeCat");
        Config cExplicit;
        cExplicit.appDest[L"Dup"] = L"custom:c1";
        ConfigCreateCustom(cExplicit, L"c1", L"CatOne");
        CHECK(all.size() == 2 && EffectiveDestKey(cExplicit, *all[0]) == L"custom:c1" && EffectiveDestKey(cExplicit, *all[1]) == L"custom:c1", "registry2: explicit name-keyed appDest applies to all same-name instances");
        Config cMember;
        ConfigCreateCustom(cMember, L"c1", L"CatOne");
        cMember.customs[0].apps = { L"Dup" };
        CHECK(all.size() == 2 && EffectiveDestKey(cMember, *all[0]) == L"custom:c1" && EffectiveDestKey(cMember, *all[1]) == L"custom:c1", "registry2: name-keyed custom membership applies to all same-name instances");
        Config cPlain;
        CHECK(all.size() == 2 && EffectiveDestKey(cPlain, *all[0]) == L"cat:1" && EffectiveDestKey(cPlain, *all[1]) == L"cat:2", "registry2: no explicit config -> per-entry nativeCat fallback");
        CHECK(EffectiveDestByName(cPlain, r, L"Dup") == L"cat:1", "registry2: name-only compatibility path uses first present instance");
    }
}

static AppRegistry MakeRegistry(std::vector<AppObservation> const& apps) {
    AppRegistry reg;
    AppSnapshot s;
    s.apps = apps;
    reg.Update(s);
    return reg;
}

static void TestCategoryModel() {
    Config cfg;
    ConfigCreateCustom(cfg, L"c1", L"MyCat");
    CustomCategory& c1 = cfg.customs.back();
    c1.apps = { L"AppB", L"AppA" };
    cfg.appDest[L"AppC"] = L"none";
    cfg.renames[L"cat:2"] = L"Renamed2";
    cfg.icons[L"custom:c1"] = { L"", L"\uE721" };

    AppRegistry reg = MakeRegistry({ {L"AppA", 1, 0x11}, {L"AppB", 1, 0x12}, {L"AppC", 2, 0x13}, {L"AppD", 2, 0x14}, {L"Loose", -1, 0x15} });
    std::vector<AppEntry const*> entries = reg.PresentEntries();
    CHECK(entries.size() == 5, "model: registry has five apps");

    AppEntry const* eA = reg.FindByNameFirst(L"AppA");
    AppEntry const* eC = reg.FindByNameFirst(L"AppC");
    AppEntry const* eD = reg.FindByNameFirst(L"AppD");
    AppEntry const* eLoose = reg.FindByNameFirst(L"Loose");
    CHECK(eA && EffectiveDestKey(cfg, *eA) == L"custom:c1", "model: custom membership wins over native");
    CHECK(eC && EffectiveDestKey(cfg, *eC) == L"none", "model: appDest none hides app");
    CHECK(eD && EffectiveDestKey(cfg, *eD) == L"cat:2", "model: default destination is native category");
    CHECK(eLoose && EffectiveDestKey(cfg, *eLoose).empty(), "model: app without native category has no destination");
    CHECK(EffectiveDestByName(cfg, reg, L"AppA") == L"custom:c1", "model: dest by name via registry");
    CHECK(EffectiveDestByName(cfg, reg, L"Unknown") .empty(), "model: dest by name unknown app empty");
    cfg.appDest[L"Unknown"] = L"cat:2";
    CHECK(EffectiveDestByName(cfg, reg, L"Unknown") == L"cat:2", "model: dest by name falls back to appDest");
    cfg.appDest.erase(L"Unknown");

    CHECK(DisplayNameForGroup(cfg, L"custom:c1", L"Native") == L"MyCat", "model: custom display name");
    CHECK(DisplayNameForGroup(cfg, L"cat:2", L"Native2") == L"Renamed2", "model: renamed display name");
    CHECK(DisplayNameForGroup(cfg, L"cat:1", L"Native1") == L"Native1", "model: native fallback name");

    std::vector<NativeGroupSnapshot> groups = {
        {1, L"Cat1", { reg.FindByNameFirst(L"AppA")->id, reg.FindByNameFirst(L"AppB")->id }},
        {2, L"Cat2", { reg.FindByNameFirst(L"AppC")->id, reg.FindByNameFirst(L"AppD")->id }},
    };
    DesiredState d = BuildDesiredState(cfg, reg, groups);
    CHECK(d.nativeGroups.size() == 2 && d.customGroups.size() == 1, "model: group plan counts");
    CHECK(d.nativeGroups[0].key == L"cat:1" && d.nativeGroups[0].appIds.empty(), "model: cat:1 loses apps moved to custom");
    CHECK(d.nativeGroups[1].key == L"cat:2" && d.nativeGroups[1].name == L"Renamed2", "model: cat:2 renamed plan");
    CHECK(d.nativeGroups[1].appIds.size() == 1 && d.nativeGroups[1].appIds[0] == reg.FindByNameFirst(L"AppD")->id, "model: cat:2 keeps only AppD (AppC hidden)");
    CHECK(d.nativeChanges, "model: native changes detected");
    CHECK(d.customGroups[0].key == L"custom:c1" && d.customGroups[0].isCustom, "model: custom plan key");
    CHECK(d.customGroups[0].appIds.size() == 2, "model: custom gets both members");
    CHECK(d.customGroups[0].appIds[0] == reg.FindByNameFirst(L"AppB")->id && d.customGroups[0].appIds[1] == reg.FindByNameFirst(L"AppA")->id, "model: custom order follows config apps order");
    CHECK(d.dirtyKeys.count(L"cat:1") && d.dirtyKeys.count(L"custom:c1") && d.dirtyKeys.count(L"cat:2"), "model: dirty keys include affected groups");
    CHECK(!d.dirtyKeys.count(L"none"), "model: hidden marker never a group key");

    // Idempotence: applying the desired state makes native groups stable.
    std::vector<NativeGroupSnapshot> applied = {
        {1, L"Cat1", d.nativeGroups[0].appIds },
        {2, L"Cat2", d.nativeGroups[1].appIds },
    };
    DesiredState d2 = BuildDesiredState(cfg, reg, applied);
    CHECK(!d2.nativeChanges, "model: desired state stable after apply");

    CHECK(AppListsEqual({1, 2}, {1, 2}), "model: AppListsEqual same");
    CHECK(!AppListsEqual({1, 2}, {2, 1}), "model: AppListsEqual order matters");
    CHECK(!AppListsEqual({1}, {1, 2}), "model: AppListsEqual size matters");

    // Config mutation helpers.
    Config m;
    ConfigCreateCustom(m, L"c1", L"One");
    ConfigCreateCustom(m, L"c2", L"Two");
    AppRegistry mreg = MakeRegistry({ {L"Alpha", 1, 0x21}, {L"Beta", 2, 0x22} });
    ConfigAddAppToCategory(m, mreg, L"Alpha", L"custom:c1");
    CHECK(m.appDest[L"Alpha"] == L"custom:c1" && m.customs[0].apps.size() == 1 && m.customs[0].apps[0] == L"Alpha", "model: add app to custom");
    ConfigAddAppToCategory(m, mreg, L"Alpha", L"custom:c2");
    CHECK(m.customs[0].apps.empty() && m.customs[1].apps.size() == 1 && m.appDest[L"Alpha"] == L"custom:c2", "model: move app between customs");
    ConfigAddAppToCategory(m, mreg, L"Alpha", L"cat:1");
    CHECK(m.appDest.count(L"Alpha") == 0 && m.customs[1].apps.empty(), "model: move back to own native category clears override");
    ConfigAddAppToCategory(m, mreg, L"Beta", L"cat:1");
    CHECK(m.appDest[L"Beta"] == L"cat:1", "model: move to foreign native category sets override");
    ConfigRemoveAppFromCategory(m, L"Beta", L"cat:1");
    CHECK(m.appDest[L"Beta"] == L"none", "model: remove from native hides app");
    ConfigAddAppToCategory(m, mreg, L"Alpha", L"custom:c1");
    ConfigRemoveAppFromCategory(m, L"Alpha", L"custom:c1");
    CHECK(m.customs[0].apps.empty() && m.appDest.count(L"Alpha") == 0, "model: remove from custom clears membership and override");

    Config del;
    ConfigCreateCustom(del, L"d1", L"Del");
    del.customs[0].apps = { L"X" };
    del.appDest[L"X"] = L"custom:d1";
    del.icons[L"custom:d1"] = { L"", L"A" };
    ConfigDeleteCustom(del, L"custom:d1");
    CHECK(del.customs.empty() && del.appDest.empty() && del.icons.empty(), "model: delete custom cleans references");
    ConfigDeleteCustom(del, L"cat:1");
    CHECK(del.customs.empty(), "model: delete native key is a no-op");

    Config rn;
    ConfigCreateCustom(rn, L"r1", L"R");
    rn.customs[0].apps = { L"Old", L"Keep", L"Old" };
    rn.appDest[L"Old"] = L"custom:r1";
    rn.appDest[L"New"] = L"cat:2";
    ConfigMigrateAppRename(rn, L"Old", L"New");
    CHECK(rn.appDest[L"New"] == L"cat:2" && rn.appDest.count(L"Old") == 0, "model: rename migrates override without clobbering existing target");
    CHECK(rn.customs[0].apps.size() == 2 && rn.customs[0].apps[0] == L"New" && rn.customs[0].apps[1] == L"Keep", "model: rename updates and dedups memberships");
    ConfigMigrateAppRename(rn, L"New", L"New");
    CHECK(rn.appDest[L"New"] == L"cat:2", "model: rename to same name is no-op");
    ConfigMigrateAppRename(rn, L"Keep", L"Fresh");
    CHECK(rn.appDest.count(L"Fresh") == 0 && rn.customs[0].apps[1] == L"Fresh", "model: rename without override only updates memberships");

    Config pr;
    ConfigCreateCustom(pr, L"p1", L"P");
    pr.customs[0].apps = { L"Live", L"Gone1", L"Gone2" };
    pr.appDest[L"Live"] = L"custom:p1";
    pr.appDest[L"Gone1"] = L"cat:1";
    size_t removed = PruneConfigReferences(pr, { L"Live" });
    CHECK(removed == 3, "model: prune counts removed references");
    CHECK(pr.customs[0].apps.size() == 1 && pr.customs[0].apps[0] == L"Live", "model: prune keeps live membership");
    CHECK(pr.appDest.size() == 1 && pr.appDest.count(L"Live") == 1, "model: prune keeps live override");
}

static void TestCategoryModelIntegration() {
    // ---- Model basics: create / rename / delete / duplicate add-remove / order ----
    Config c;
    ConfigCreateCustom(c, L"k1", L"First");
    ConfigCreateCustom(c, L"k2", L"Second");
    CHECK(c.customs.size() == 2 && c.customs[0].id == L"k1" && c.customs[1].name == L"Second", "cm: create custom preserves order and fields");
    c.customs[0].name = L"FirstRenamed";
    CHECK(DisplayNameForGroup(c, L"custom:k1", L"F") == L"FirstRenamed", "cm: renamed custom reflected by display name");
    CHECK(DisplayNameForGroup(c, L"custom:unknown", L"F") == L"F", "cm: unknown custom key falls back to native name");
    ConfigDeleteCustom(c, L"custom:k1");
    CHECK(c.customs.size() == 1 && c.customs[0].id == L"k2", "cm: delete custom removes only target");

    AppRegistry r0 = MakeRegistry({ {L"Alpha", 1, 0x31}, {L"Beta", 1, 0x32} });
    Config m;
    ConfigCreateCustom(m, L"c1", L"One");
    ConfigAddAppToCategory(m, r0, L"Alpha", L"custom:c1");
    ConfigAddAppToCategory(m, r0, L"Alpha", L"custom:c1");
    CHECK(m.customs[0].apps.size() == 1 && m.appDest[L"Alpha"] == L"custom:c1", "cm: duplicate add is idempotent");
    ConfigRemoveAppFromCategory(m, L"Alpha", L"custom:c1");
    ConfigRemoveAppFromCategory(m, L"Alpha", L"custom:c1");
    CHECK(m.customs[0].apps.empty() && m.appDest.count(L"Alpha") == 0, "cm: duplicate remove is idempotent");
    ConfigDeleteCustom(m, L"custom:missing");
    ConfigDeleteCustom(m, L"cat:1");
    CHECK(m.customs.size() == 1 && m.appDest.empty(), "cm: delete unknown/invalid key is a no-op");

    Config dc;
    ConfigCreateCustom(dc, L"a", L"A");
    ConfigCreateCustom(dc, L"b", L"B");
    dc.customs[0].apps = { L"P" };
    dc.appDest[L"P"] = L"custom:a";
    dc.icons[L"custom:a"] = { L"", L"x" };
    ConfigDeleteCustom(dc, L"custom:a");
    CHECK(dc.customs.size() == 1 && dc.customs[0].id == L"b", "cm: delete keeps remaining custom order");
    CHECK(dc.appDest.empty() && dc.icons.empty(), "cm: delete custom removes appDest and icon refs");

    // ---- AppRegistry integration: AppId membership and order ----
    AppRegistry reg;
    AppSnapshot s1; s1.apps = { {L"One", 1, 0x41}, {L"Two", 1, 0x42}, {L"Three", 2, 0x43} };
    RegistryUpdate u1 = reg.Update(s1);
    AppId idOne = u1.observationIds[0], idTwo = u1.observationIds[1], idThree = u1.observationIds[2];
    CHECK(idOne && idTwo && idThree && idOne != idTwo && idTwo != idThree, "cm: distinct app ids assigned");
    Config cfg1;
    ConfigCreateCustom(cfg1, L"x", L"X");
    cfg1.customs[0].apps = { L"Three", L"One" };
    std::vector<NativeGroupSnapshot> gs1 = { {1, L"N1", {}}, {2, L"N2", {}} };
    DesiredState d1 = BuildDesiredState(cfg1, reg, gs1);
    CHECK(d1.nativeGroups.size() == 2 && d1.customGroups.size() == 1, "cm: plan counts");
    CHECK(d1.nativeGroups[0].appIds.size() == 1 && d1.nativeGroups[0].appIds[0] == idTwo, "cm: native plan uses AppId membership and present order");
    CHECK(d1.nativeGroups[1].appIds.empty(), "cm: app moved to custom leaves native plan");
    CHECK(d1.customGroups[0].appIds.size() == 2 && d1.customGroups[0].appIds[0] == idThree && d1.customGroups[0].appIds[1] == idOne, "cm: custom plan order follows config apps order");
    CHECK(d1.dirtyKeys.count(L"cat:2") && d1.dirtyKeys.count(L"custom:x") && d1.dirtyKeys.count(L"cat:1"), "cm: dirty keys cover moved app and custom");
    CHECK(d1.nativeChanges, "cm: empty native current list differs from desired");
    DesiredState d1b = BuildDesiredState(cfg1, reg, gs1);
    CHECK(AppListsEqual(d1b.nativeGroups[0].appIds, d1.nativeGroups[0].appIds) && AppListsEqual(d1b.customGroups[0].appIds, d1.customGroups[0].appIds) && d1b.dirtyKeys == d1.dirtyKeys, "cm: repeated computation is deterministic");
    CHECK(reg.PresentOrder().size() == 3 && cfg1.customs[0].apps.size() == 2, "cm: computation does not mutate registry/config");

    // ---- VM rebuild keeps identity and classification ----
    AppSnapshot s2; s2.apps = { {L"One", 1, 0x51}, {L"Two", 1, 0x52}, {L"Three", 2, 0x53} };
    RegistryUpdate u2 = reg.Update(s2);
    CHECK(u2.observationIds[0] == idOne && u2.observationIds[1] == idTwo && u2.observationIds[2] == idThree, "cm: VM rebuild keeps AppIds");
    std::vector<NativeGroupSnapshot> gs2 = { {1, L"N1", {idTwo}}, {2, L"N2", {}} };
    DesiredState d2 = BuildDesiredState(cfg1, reg, gs2);
    CHECK(!d2.nativeChanges, "cm: classification stable after VM rebuild");
    CHECK(d2.customGroups[0].appIds.size() == 2 && d2.customGroups[0].appIds[0] == idThree && d2.customGroups[0].appIds[1] == idOne, "cm: custom membership unchanged after VM rebuild");

    // ---- Absent then recovered ----
    AppSnapshot s3; s3.apps = { {L"Two", 1, 0x52}, {L"Three", 2, 0x53} };
    RegistryUpdate u3 = reg.Update(s3);
    CHECK(reg.FindById(idOne) && !reg.FindById(idOne)->present, "cm: absent app kept during grace generations");
    CHECK(reg.PresentOrder().size() == 2, "cm: absent app leaves present order");
    DesiredState d3 = BuildDesiredState(cfg1, reg, { {1, L"N1", {u3.observationIds[0]}}, {2, L"N2", {u3.observationIds[1]}} });
    CHECK(d3.customGroups[0].appIds.size() == 1 && d3.customGroups[0].appIds[0] == idThree, "cm: absent app excluded from custom plan");
    CHECK(d3.nativeGroups[0].appIds.size() == 1 && d3.nativeGroups[0].appIds[0] == u3.observationIds[0], "cm: absent app excluded from native plan");
    AppSnapshot s4; s4.apps = { {L"One", 1, 0x61}, {L"Two", 1, 0x62}, {L"Three", 2, 0x63} };
    RegistryUpdate u4 = reg.Update(s4);
    CHECK(u4.observationIds[0] == idOne && reg.FindById(idOne)->absentGenerations == 0, "cm: recovered app keeps AppId and resets absence");
    DesiredState d4 = BuildDesiredState(cfg1, reg, { {1, L"N1", {u4.observationIds[1]}}, {2, L"N2", {}} });
    CHECK(d4.customGroups[0].appIds.size() == 2 && d4.customGroups[0].appIds[0] == idThree && d4.customGroups[0].appIds[1] == idOne, "cm: recovered app returns to custom plan in order");

    // ---- Duplicate display names, different native categories ----
    AppRegistry dreg;
    AppSnapshot ds; ds.apps = { {L"Dup", 1, 0x71}, {L"Dup", 2, 0x72} };
    RegistryUpdate du = dreg.Update(ds);
    AppId dup1 = du.observationIds[0], dup2 = du.observationIds[1];
    CHECK(dup1 && dup2 && dup1 != dup2, "cm: duplicate names get distinct AppIds");
    Config nocfg;
    DesiredState ddup = BuildDesiredState(nocfg, dreg, { {1, L"N1", {}}, {2, L"N2", {}} });
    CHECK(ddup.nativeGroups[0].appIds.size() == 1 && ddup.nativeGroups[0].appIds[0] == dup1, "cm: dup instance 1 stays in its native group");
    CHECK(ddup.nativeGroups[1].appIds.size() == 1 && ddup.nativeGroups[1].appIds[0] == dup2, "cm: dup instance 2 stays in its native group");
    Config dcfg2;
    ConfigCreateCustom(dcfg2, L"both", L"Both");
    dcfg2.customs[0].apps = { L"Dup" };
    DesiredState ddup2 = BuildDesiredState(dcfg2, dreg, { {1, L"N1", {}}, {2, L"N2", {}} });
    CHECK(ddup2.customGroups[0].appIds.size() == 2 && ddup2.nativeGroups[0].appIds.empty() && ddup2.nativeGroups[1].appIds.empty(), "cm: name-keyed custom membership applies to all same-name instances");
    Config dcfg3;
    dcfg3.appDest[L"Dup"] = L"cat:1";
    CHECK(EffectiveDestKey(dcfg3, *dreg.FindById(dup1)) == L"cat:1" && EffectiveDestKey(dcfg3, *dreg.FindById(dup2)) == L"cat:1", "cm: explicit appDest applies to all same-name instances");
    DesiredState ddup3 = BuildDesiredState(dcfg3, dreg, { {1, L"N1", {}}, {2, L"N2", {}} });
    CHECK(ddup3.nativeGroups[0].appIds.size() == 2 && ddup3.nativeGroups[0].appIds[0] == dup1 && ddup3.nativeGroups[0].appIds[1] == dup2 && ddup3.nativeGroups[1].appIds.empty(), "cm: name-keyed native override gathers all same-name instances in present order");

    // ---- Name compatibility must only use a PRESENT instance ----
    AppRegistry preg;
    AppSnapshot ps1; ps1.apps = { {L"Dup", 1, 0x81}, {L"Dup", 2, 0x82} };
    RegistryUpdate pu1 = preg.Update(ps1);
    AppId p1 = pu1.observationIds[0], p2 = pu1.observationIds[1];
    AppSnapshot ps2; ps2.apps = { {L"Dup", 2, 0x82} };
    RegistryUpdate pu2 = preg.Update(ps2);
    CHECK(!preg.FindById(p1)->present && preg.FindById(p2)->present && pu2.observationIds[0] == p2, "cm: first duplicate becomes absent");
    Config pcfg;
    CHECK(EffectiveDestByName(pcfg, preg, L"Dup") == L"cat:2", "cm: name compatibility uses first PRESENT same-name instance");
    ConfigAddAppToCategory(pcfg, preg, L"Dup", L"cat:2");
    CHECK(pcfg.appDest.count(L"Dup") == 0, "cm: add-to-native checks present instance native category");
    Config pfix;
    pfix.appDest[L"Dup"] = L"cat:2";
    ConfigAddAppToCategory(pfix, preg, L"Dup", L"cat:1");
    CHECK(pfix.appDest[L"Dup"] == L"cat:1", "cm: add-to-foreign-native sets override based on present instance");

    // ---- Empty / invalid / duplicate inputs; incomplete snapshot leaves state untouched ----
    Config empty;
    AppRegistry ereg;
    DesiredState ed = BuildDesiredState(empty, ereg, {});
    CHECK(ed.nativeGroups.empty() && ed.customGroups.empty() && !ed.nativeChanges && ed.dirtyKeys.empty(), "cm: empty input yields empty state");
    Config keepCfg;
    ConfigCreateCustom(keepCfg, L"kc", L"Keep");
    keepCfg.customs[0].apps = { L"One" };
    AppRegistry kreg = MakeRegistry({ {L"One", 1, 0x91} });
    AppRegistry kregBefore = kreg;
    DesiredState kd = BuildDesiredState(keepCfg, kreg, {});
    CHECK(kd.nativeGroups.empty() && kd.customGroups.size() == 1 && kd.customGroups[0].appIds.size() == 1, "cm: no native groups leaves custom plan intact");
    CHECK(kreg.PresentOrder() == kregBefore.PresentOrder() && keepCfg.customs[0].apps.size() == 1, "cm: desired-state computation never mutates inputs");

    AppRegistry ireg = MakeRegistry({ {L"P", 1, 0xA1}, {L"Q", 1, 0xA2} });
    AppId ip = ireg.FindByNameFirst(L"P")->id;
    AppId iq = ireg.FindByNameFirst(L"Q")->id;
    Config icfg;
    DesiredState idup = BuildDesiredState(icfg, ireg, { {1, L"N1", {ip, ip}} });
    CHECK(idup.nativeGroups.size() == 1 && idup.nativeGroups[0].appIds.size() == 2 && idup.nativeGroups[0].appIds[0] == ip && idup.nativeGroups[0].appIds[1] == iq, "cm: duplicate AppId in snapshot never duplicates plan entries");
    CHECK(idup.nativeChanges, "cm: duplicate AppId snapshot differs from unique desired list");
    DesiredState iinv = BuildDesiredState(icfg, ireg, { {1, L"N1", {999999, ip, iq}} });
    CHECK(iinv.nativeGroups[0].appIds.size() == 2 && iinv.nativeGroups[0].appIds[0] == ip && iinv.nativeGroups[0].appIds[1] == iq, "cm: unknown AppId ignored in plan");
    CHECK(iinv.nativeChanges, "cm: unknown AppId marks current list mismatch");
    CHECK(ireg.FindById(999999) == nullptr, "cm: invalid AppId not resolvable");
    DesiredState iunk = BuildDesiredState(icfg, ireg, { {9, L"Unknown", {}} });
    CHECK(iunk.customGroups.empty() && iunk.nativeGroups.size() == 1 && iunk.nativeGroups[0].key == L"cat:9", "cm: snapshot only plans supplied native groups");

    // ---- Stale / malformed config references are normalized ----
    Config sc;
    ConfigCreateCustom(sc, L"real", L"Real");
    AppRegistry sreg = MakeRegistry({ {L"S", 2, 0xB1} });
    AppEntry const* se = sreg.FindByNameFirst(L"S");
    sc.appDest[L"S"] = L"custom:missing";
    CHECK(EffectiveDestKey(sc, *se) == L"cat:2", "cm: invalid custom appDest falls back to native category");
    sc.customs[0].apps = { L"S" };
    CHECK(EffectiveDestKey(sc, *se) == L"custom:real", "cm: invalid appDest falls through to valid custom membership");
    sc.customs[0].apps.clear();
    sc.appDest[L"S"] = L"cat:-1";
    CHECK(EffectiveDestKey(sc, *se) == L"cat:2", "cm: malformed cat key falls back to native category");
    sc.appDest[L"S"] = L"cat:01";
    CHECK(EffectiveDestKey(sc, *se) == L"cat:2", "cm: non-canonical cat key rejected");
    sc.appDest[L"S"] = L"none";
    CHECK(EffectiveDestKey(sc, *se) == L"none", "cm: none destination preserved");
    sc.appDest[L"S"] = L"cat:2";
    CHECK(EffectiveDestKey(sc, *se) == L"cat:2", "cm: canonical cat key honored");
    sc.appDest.clear();
    sc.appDest[L"S"] = L"";
    CHECK(EffectiveDestKey(sc, *se) == L"cat:2", "cm: empty appDest falls back to native category");

    Config nc;
    ConfigCreateCustom(nc, L"nc", L"NC");
    nc.customs[0].apps = { L"Ghost" };
    nc.appDest[L"Ghost"] = L"custom:missing";
    CHECK(EffectiveDestByName(nc, ereg, L"Ghost") == L"custom:nc", "cm: name dest skips invalid appDest and uses custom membership");
    Config nabsent;
    nabsent.appDest[L"Ghost"] = L"cat:2";
    CHECK(EffectiveDestByName(nabsent, ereg, L"Ghost") == L"cat:2", "cm: name dest falls back to explicit appDest when no present instance");
    CHECK(EffectiveDestByName(Config{}, preg, L"Nonexistent").empty(), "cm: unknown name dest is empty");

    // ---- Moves and custom group ordering ----
    Config oc;
    ConfigCreateCustom(oc, L"first", L"First");
    ConfigCreateCustom(oc, L"second", L"Second");
    AppRegistry oreg = MakeRegistry({ {L"M", 1, 0xC1} });
    AppId mid = oreg.PresentOrder()[0];
    oc.customs[1].apps = { L"M" };
    oc.appDest[L"M"] = L"custom:second";
    DesiredState od = BuildDesiredState(oc, oreg, { {1, L"N1", {}} });
    CHECK(od.customGroups.size() == 2 && od.customGroups[0].key == L"custom:first" && od.customGroups[1].key == L"custom:second", "cm: custom plan order follows config");
    CHECK(od.customGroups[0].appIds.empty() && od.customGroups[1].appIds.size() == 1 && od.customGroups[1].appIds[0] == mid, "cm: member placed only in targeted custom");
    CHECK(od.dirtyKeys.count(L"custom:first") && od.dirtyKeys.count(L"custom:second") && od.dirtyKeys.count(L"cat:1"), "cm: all customs and moved native marked dirty");
    Config mv;
    ConfigCreateCustom(mv, L"m1", L"M1");
    ConfigCreateCustom(mv, L"m2", L"M2");
    ConfigAddAppToCategory(mv, oreg, L"M", L"custom:m1");
    ConfigAddAppToCategory(mv, oreg, L"M", L"custom:m2");
    DesiredState md = BuildDesiredState(mv, oreg, { {1, L"N1", {}} });
    CHECK(md.customGroups[0].appIds.empty() && md.customGroups[1].appIds.size() == 1 && md.customGroups[1].appIds[0] == mid, "cm: moved app appears only in destination custom");
    ConfigAddAppToCategory(mv, oreg, L"M", L"cat:1");
    CHECK(mv.appDest.count(L"M") == 0 && mv.customs[0].apps.empty() && mv.customs[1].apps.empty(), "cm: move back to own native clears config overrides");
    DesiredState mback = BuildDesiredState(mv, oreg, { {1, L"N1", {}} });
    CHECK(mback.nativeGroups[0].appIds.size() == 1 && mback.nativeGroups[0].appIds[0] == mid, "cm: moved-back app returns to native plan");
}

static void TestCardLayout() {
    using w11card::SeqItem;
    auto T = [](AppId id) { SeqItem s; s.kind = SeqItem::Kind::Tile; s.appId = id; return s; };
    auto N = [](uint32_t h) { SeqItem s; s.kind = SeqItem::Kind::Nested; s.opaqueId = h; return s; };
    auto eq = [](std::vector<SeqItem> const& a, std::vector<SeqItem> const& b) { return a == b; };

    // Only regular apps: desired order is used, compact slots.
    {
        auto eff = w11card::MergeDesiredItems({}, {1, 2, 3});
        CHECK(eff.size() == 3 && eq(eff, {T(1), T(2), T(3)}), "card: only apps follow desired order");
        auto plan = w11card::PlanCardLayout({}, {1, 2, 3}, true);
        CHECK(!plan.overflow && eq(plan.topSlots, {T(1), T(2), T(3)}) && plan.overflowItems.empty(), "card: 3 apps fill 3 slots without overflow");
        auto plan4 = w11card::PlanCardLayout({}, {1, 2, 3, 4}, true);
        CHECK(!plan4.overflow && plan4.topSlots.size() == 4, "card: 4 apps fill 4 slots without overflow");
    }
    // Overflow stack on >4 effective items, capped at 4 stack items.
    {
        auto p5 = w11card::PlanCardLayout({}, {1, 2, 3, 4, 5}, true);
        CHECK(p5.overflow && eq(p5.topSlots, {T(1), T(2), T(3)}) && eq(p5.overflowItems, {T(4), T(5)}), "card: 5 apps use 3 slots + stack(2)");
        auto p9 = w11card::PlanCardLayout({}, {1, 2, 3, 4, 5, 6, 7, 8, 9}, true);
        CHECK(p9.overflow && p9.topSlots.size() == 3 && p9.overflowItems.size() == 4 && eq(p9.overflowItems, {T(4), T(5), T(6), T(7)}), "card: overflow stack caps at 4 items");
        auto p5n = w11card::PlanCardLayout({}, {1, 2, 3, 4, 5}, false);
        CHECK(!p5n.overflow && p5n.topSlots.size() == 4 && p5n.overflowItems.empty(), "card: no native stack -> 4 tiles fallback");
    }
    // Nested item at first / middle / end positions.
    {
        auto f = w11card::MergeDesiredItems({N(9), T(1), T(2)}, {1, 2});
        CHECK(eq(f, {N(9), T(1), T(2)}), "card: nested at first stays first");
        auto m = w11card::MergeDesiredItems({T(1), N(9), T(2)}, {1, 2});
        CHECK(eq(m, {T(1), N(9), T(2)}), "card: nested in middle keeps position");
        auto l = w11card::MergeDesiredItems({T(1), T(2), N(9)}, {1, 2});
        CHECK(eq(l, {T(1), T(2), N(9)}), "card: nested at end stays last");
    }
    // Multiple / mixed nested items preserve order and compact layout.
    {
        auto eff = w11card::MergeDesiredItems({N(1), T(1), N(2), T(2), N(3)}, {1, 2});
        CHECK(eq(eff, {N(1), T(1), N(2), T(2), N(3)}), "card: multiple nested items keep gaps");
        auto plan = w11card::PlanCardLayout({N(1), T(1), N(2), T(2), N(3)}, {1, 2}, true);
        CHECK(plan.overflow && plan.topSlots.size() == 3 && eq(plan.topSlots, {N(1), T(1), N(2)}) && eq(plan.overflowItems, {T(2), N(3)}), "card: nested items count toward card slots");
    }
    // Removing / adding nested items compacts / reflows without holes.
    {
        auto removed = w11card::MergeDesiredItems({T(1), T(2)}, {1, 2});
        CHECK(eq(removed, {T(1), T(2)}), "card: removed nested leaves compact apps");
        auto added = w11card::MergeDesiredItems({T(1), N(5), T(2)}, {1, 2});
        CHECK(eq(added, {T(1), N(5), T(2)}), "card: added nested inserted in its gap");
        auto shrunk = w11card::MergeDesiredItems({T(1), N(5), T(2)}, {1});
        CHECK(eq(shrunk, {T(1), N(5)}), "card: moved-out tile removed, nested remains without hole");
    }
    // Moved-out / moved-in apps around nested items, ordering and dedup.
    {
        auto out = w11card::MergeDesiredItems({T(1), N(1), T(2), N(2), T(3)}, {1, 3});
        CHECK(eq(out, {T(1), N(1), N(2), T(3)}), "card: removed middle tile compacts while nested stays");
        auto in = w11card::MergeDesiredItems({T(1), N(1), T(2)}, {1, 3, 2});
        CHECK(eq(in, {T(1), N(1), T(3), T(2)}), "card: desired tile order enforced, nested keeps gap");
        auto dedup = w11card::MergeDesiredItems({T(1)}, {1, 2, 1, 0, 2});
        CHECK(eq(dedup, {T(1), T(2)}), "card: desired AppIds deduplicated and zero ignored");
        auto stale = w11card::MergeDesiredItems({T(7), T(1), N(4)}, {1, 2});
        CHECK(eq(stale, {T(1), N(4), T(2)}), "card: stale tile dropped, new tile added");
    }
    // Nested inside old overflow / idempotence / 4-item boundary.
    {
        auto ov = w11card::PlanCardLayout({T(1), T(2), T(3), N(8), T(4)}, {1, 2, 3, 4}, true);
        CHECK(ov.overflow && eq(ov.topSlots, {T(1), T(2), T(3)}) && eq(ov.overflowItems, {N(8), T(4)}), "card: nested in overflow stays visible in stack");
        auto eff = w11card::MergeDesiredItems({T(1), N(2), T(3)}, {1, 3});
        auto again = w11card::MergeDesiredItems(eff, {1, 3});
        CHECK(eq(again, eff), "card: merge idempotent");
        auto p4 = w11card::PlanCardLayout({N(1), T(1), N(2), T(2)}, {1, 2}, true);
        CHECK(!p4.overflow && p4.topSlots.size() == 4 && eq(p4.topSlots, {N(1), T(1), N(2), T(2)}) && p4.overflowItems.empty(), "card: <=4 effective items drop overflow");
        auto empty = w11card::PlanCardLayout({}, {}, true);
        CHECK(empty.topSlots.empty() && !empty.overflow && empty.overflowItems.empty(), "card: empty input yields empty layout");
    }
    // Group Apps merge: suite first/middle preserved while tiles move.
    {
        auto merged = w11card::MergeDesiredItems({N(1), T(1), N(2), T(2), T(3)}, {2, 3});
        CHECK(eq(merged, {N(1), N(2), T(2), T(3)}), "card: group merge keeps nested order when tiles removed");
        auto movedIn = w11card::MergeDesiredItems({T(1), N(1), T(2)}, {1, 2, 3});
        CHECK(eq(movedIn, {T(1), N(1), T(2), T(3)}), "card: group merge appends moved-in tile after existing gaps");
    }
}

static void TestStartMenuClasses() {
    CHECK(w11sm::IsTileClass(L"StartMenu.AllAppsTileViewModel"), "sm: regular app tile class recognized");
    CHECK(w11sm::IsTileClass(L"StartMenu.AllAppsSuiteTileViewModel"), "sm: suite tile class recognized");
    CHECK(!w11sm::IsTileClass(L"StartMenu.AllAppsSuiteViewModel"), "sm: raw suite container is not an app tile");
    CHECK(!w11sm::IsTileClass(L"Windows.Foundation.Collections.IObservableVector`1<StartMenu.IAllAppsItemViewModel>"), "sm: nested vector is not a tile");
    CHECK(w11sm::IsOverflowStackClass(L"Windows.Foundation.Collections.IObservableVector`1<StartMenu.IAllAppsItemViewModel>"), "sm: overflow stack class recognized");
    CHECK(!w11sm::IsOverflowStackClass(L"StartMenu.AllAppsTileViewModel"), "sm: app tile is not overflow stack");
    CHECK(!w11sm::IsOverflowStackClass(L"StartMenu.AllAppsSuiteTileViewModel"), "sm: suite tile is not overflow stack");
    CHECK(!w11sm::IsOverflowStackClass(L""), "sm: empty class is not overflow stack");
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

    using w11policy::PendingCleanupAction;
    CHECK(w11policy::DecidePendingCleanup(WAIT_OBJECT_0, false) == PendingCleanupAction::WaitFinished, "cleanup: WAIT_OBJECT_0 + alive -> free + close");
    CHECK(w11policy::DecidePendingCleanup(WAIT_TIMEOUT, false) == PendingCleanupAction::Retain, "cleanup: WAIT_TIMEOUT + alive -> retain record");
    CHECK(w11policy::DecidePendingCleanup(WAIT_FAILED, false) == PendingCleanupAction::Retain, "cleanup: WAIT_FAILED + alive -> retain record (never drop)");
    CHECK(w11policy::DecidePendingCleanup(0x1234, false) == PendingCleanupAction::Retain, "cleanup: unexpected wait + alive -> retain record");
    CHECK(w11policy::DecidePendingCleanup(WAIT_FAILED, true) == PendingCleanupAction::DropProcessGone, "cleanup: WAIT_FAILED + process gone -> drop record");
    CHECK(w11policy::DecidePendingCleanup(WAIT_TIMEOUT, true) == PendingCleanupAction::DropProcessGone, "cleanup: WAIT_TIMEOUT + process gone -> drop record");
    CHECK(w11policy::ShouldRetainAfterWait(WAIT_TIMEOUT) && w11policy::ShouldRetainAfterWait(WAIT_FAILED) && !w11policy::ShouldRetainAfterWait(WAIT_OBJECT_0), "inject wait retains pending on timeout/failure");

    using w11policy::WatcherStartup;
    CHECK(w11policy::DecideWatcherStartup(nullptr, 0) == WatcherStartup::ExitMutexError, "watcher mutex: NULL handle -> error exit");
    CHECK(w11policy::DecideWatcherStartup(nullptr, ERROR_ACCESS_DENIED) == WatcherStartup::ExitMutexError, "watcher mutex: NULL handle with last error -> error exit");
    CHECK(w11policy::DecideWatcherStartup((void*)1, ERROR_ALREADY_EXISTS) == WatcherStartup::ExitAlreadyRunning, "watcher mutex: existing mutex -> normal exit");
    CHECK(w11policy::DecideWatcherStartup((void*)1, 0) == WatcherStartup::Run, "watcher mutex: created -> run");
    CHECK(w11policy::DecideWatcherStartup((void*)1, ERROR_ACCESS_DENIED) == WatcherStartup::Run, "watcher mutex: created with stale last-error cleared -> run");

    CHECK(wcslen(w11rva::kSupportedStartMenuVersion) > 0, "rva supported version set");
    CHECK(w11rva::RVA_GET_DISPLAYNAME == 0x054460 && w11rva::RVA_CATEGORIZED_GROUPS == 0x2D4150, "rva constants match verified build");
    CHECK(w11rva::SIG_GET_DISPLAYNAME[0] == 0x40 && w11rva::SIG_CATEGORIZED_GROUPS[0] == 0x40, "rva signatures present");
}

static void TestLifecycleCore() {
    using namespace w11life;
    LifecycleCore c;
    CHECK(c.Current() == State::Unloaded, "lifecycle initial Unloaded");
    CHECK(c.BeginInitialize(), "lifecycle BeginInitialize from Unloaded");
    CHECK(!c.BeginInitialize(), "lifecycle double Initialize refused while Initializing");
    c.MarkRunning();
    CHECK(c.Current() == State::Running, "lifecycle Running");
    CHECK(!c.BeginInitialize(), "lifecycle Initialize refused while Running");
    CHECK(c.BeginUninstall(), "lifecycle BeginUninstall from Running");
    CHECK(c.Current() == State::Stopping, "lifecycle Stopping");
    CHECK(!c.BeginInitialize(), "lifecycle Initialize refused while Stopping");
    // Timeout: worker still alive -> Failed, handle retained; re-init refused; retry succeeds.
    CHECK(!c.CompleteUninstall(false, true, true), "lifecycle timeout -> incomplete");
    CHECK(c.Current() == State::Failed, "lifecycle timeout -> Failed");
    CHECK(!c.BeginInitialize(), "lifecycle Initialize refused while Failed");
    CHECK(c.BeginUninstall(), "lifecycle retry BeginUninstall from Failed");
    CHECK(c.Current() == State::Stopping, "lifecycle retry -> Stopping");
    CHECK(!c.CompleteUninstall(true, false, false), "lifecycle hooks busy -> Failed");
    CHECK(c.Current() == State::Failed, "lifecycle hooks busy -> Failed");
    CHECK(c.BeginUninstall(), "lifecycle second retry");
    CHECK(c.CompleteUninstall(true, true, true), "lifecycle retry completes");
    CHECK(c.Current() == State::Stopped, "lifecycle Stopped");
    CHECK(c.BeginInitialize(), "lifecycle re-init allowed from Stopped");
    // Repeated uninstall on Stopped is a no-op; PlanUninstall marks alreadyDone.
    LifecycleCore c2;
    CHECK(c2.BeginInitialize(), "lifecycle c2 init");
    c2.WorkerCrashed();
    CHECK(c2.Current() == State::Failed, "lifecycle worker crash -> Failed");
    CHECK(!PlanUninstall(State::Stopped).signalStop && PlanUninstall(State::Stopped).alreadyDone, "lifecycle PlanUninstall Stopped idempotent");
    CHECK(PlanUninstall(State::Failed).waitWorker && PlanUninstall(State::Failed).finalize, "lifecycle PlanUninstall Failed retries wait+finalize");
    CHECK(PlanUninstall(State::Running).signalStop && PlanUninstall(State::Running).waitWorker, "lifecycle PlanUninstall Running stops worker");
    CHECK(CanInitialize(State::Unloaded) && CanInitialize(State::Stopped) && !CanInitialize(State::Stopping) && !CanInitialize(State::Failed), "lifecycle CanInitialize rules");
}

static void TestPerfStats() {
    std::vector<uint32_t> empty;
    CHECK(w11perf::PercentileUs(empty, 0.50) == 0, "perf percentile empty -> 0");
    CHECK(w11perf::PercentileUs(empty, 0.99) == 0, "perf percentile empty p99 -> 0");
    std::vector<uint32_t> one{42};
    CHECK(w11perf::PercentileUs(one, 0.50) == 42, "perf percentile single p50");
    CHECK(w11perf::PercentileUs(one, 0.95) == 42, "perf percentile single p95");
    CHECK(w11perf::PercentileUs(one, 0.99) == 42, "perf percentile single p99");
    std::vector<uint32_t> hundred;
    for (uint32_t i = 1; i <= 100; i++) hundred.push_back(i);
    // Input order must not matter.
    std::vector<uint32_t> shuffled;
    for (int i = 100; i >= 1; i--) shuffled.push_back((uint32_t)i);
    CHECK(w11perf::PercentileUs(hundred, 0.50) == 50, "perf percentile 1..100 p50 nearest-rank");
    CHECK(w11perf::PercentileUs(hundred, 0.95) == 95, "perf percentile 1..100 p95 nearest-rank");
    CHECK(w11perf::PercentileUs(hundred, 0.99) == 99, "perf percentile 1..100 p99 nearest-rank");
    CHECK(w11perf::PercentileUs(shuffled, 0.50) == 50, "perf percentile order independent");
    CHECK(w11perf::PercentileUs(hundred, 0.0) == 1, "perf percentile p0 clamps to min");
    CHECK(w11perf::PercentileUs(hundred, 1.0) == 100, "perf percentile p1 clamps to max");
    std::vector<uint32_t> four{4, 1, 3, 2};
    CHECK(w11perf::PercentileUs(four, 0.50) == 2, "perf percentile 4 samples p50");
    CHECK(w11perf::PercentileUs(four, 0.95) == 4, "perf percentile 4 samples p95");
}

// ---- Stage 7.1: nested category tree model + schema v3 persistence ----
static bool ValidateTreeDepthOk(Config const& cfg);
static void TestCategoryTree() {
    Config cfg;
    // create root / child / grandchild
    CHECK(CreateCustomUnder(cfg, L"c1", L"A", L"").ok, "tree: create root");
    CHECK(CreateCustomUnder(cfg, L"c2", L"B", L"custom:c1").ok, "tree: create child");
    CHECK(CreateCustomUnder(cfg, L"c3", L"C", L"custom:c2").ok, "tree: create grandchild");
    CHECK(ParentKeyOf(cfg, L"custom:c2") == L"custom:c1", "tree: parent of child");
    CHECK(ParentKeyOf(cfg, L"custom:c1").empty(), "tree: root parent empty");
    CHECK(CategoryDepthOf(cfg, L"custom:c1") == 1, "tree: root depth 1");
    CHECK(CategoryDepthOf(cfg, L"custom:c3") == 3, "tree: grandchild depth 3");
    auto kids = ChildKeysOf(cfg, L"custom:c1");
    CHECK(kids.size() == 1 && kids[0] == L"custom:c2", "tree: children of A");
    auto path = PathKeysOf(cfg, L"custom:c3");
    CHECK(path.size() == 3 && path[0] == L"custom:c1" && path[1] == L"custom:c2" && path[2] == L"custom:c3", "tree: path keys");
    CHECK(IsDescendantOf(cfg, L"custom:c3", L"custom:c1"), "tree: descendant relation");
    CHECK(!IsDescendantOf(cfg, L"custom:c1", L"custom:c3"), "tree: reverse not descendant");
    CHECK(!IsDescendantOf(cfg, L"custom:c1", L"custom:c1"), "tree: self not descendant");

    // creation validation
    CHECK(!CreateCustomUnder(cfg, L"c1", L"Dup", L"").ok, "tree: duplicate id rejected");
    CHECK(!CreateCustomUnder(cfg, L"cX", L"", L"").ok, "tree: empty name rejected");
    CHECK(!CreateCustomUnder(cfg, L"cY", L"Y", L"custom:nope").ok, "tree: missing parent rejected");
    CHECK(!CreateCustomUnder(cfg, L"cZ", L"Z", L"cat:01").ok, "tree: malformed parent rejected");
    CHECK(CreateCustomUnder(cfg, L"c4", L"N", L"cat:16").ok, "tree: child under native category allowed");
    CHECK(CategoryDepthOf(cfg, L"custom:c4") == 2, "tree: native-child depth 2");
    CHECK(cfg.customs.size() == 4, "tree: failed creates did not add nodes");

    // rename keeps identity/parent
    CHECK(RenameCustom(cfg, L"custom:c2", L"B2").ok, "tree: rename child");
    CHECK(ParentKeyOf(cfg, L"custom:c2") == L"custom:c1", "tree: rename keeps parent");
    CHECK(RenameCustom(cfg, L"custom:c2", L"B").ok, "tree: rename back");
    CHECK(!RenameCustom(cfg, L"custom:nope", L"X").ok, "tree: rename missing rejected");
    CHECK(!RenameCustom(cfg, L"custom:c2", L"").ok, "tree: rename empty rejected");

    // move validation (atomic: failed move leaves parent untouched)
    CHECK(!MoveCustom(cfg, L"custom:c1", L"custom:c1").ok, "tree: move into self rejected");
    CHECK(!MoveCustom(cfg, L"custom:c1", L"custom:c3").ok, "tree: move into own descendant rejected");
    CHECK(ParentKeyOf(cfg, L"custom:c1").empty(), "tree: rejected move did not change parent");
    CHECK(!MoveCustom(cfg, L"custom:nope", L"").ok, "tree: move missing rejected");
    CHECK(MoveCustom(cfg, L"custom:c3", L"").ok, "tree: move grandchild to root");
    CHECK(ParentKeyOf(cfg, L"custom:c3").empty() && ChildKeysOf(cfg, L"custom:c2").empty(), "tree: moved node detached from old parent");
    CHECK(IsDescendantOf(cfg, L"custom:c2", L"custom:c1"), "tree: other nodes untouched by move");
    CHECK(MoveCustom(cfg, L"custom:c3", L"custom:c2").ok, "tree: move back under grandparent");

    // same display name under different parents stays distinct
    CHECK(CreateCustomUnder(cfg, L"c5", L"B", L"").ok, "tree: same name under another parent allowed");
    CHECK(ParentKeyOf(cfg, L"custom:c5").empty(), "tree: homonym root parent");
    CHECK(ParentKeyOf(cfg, L"custom:c2") == L"custom:c1", "tree: homonym child parent");
    CHECK(UniqueSiblingName(cfg, L"custom:c1", L"B") == L"B 2", "tree: unique sibling name numbering");
    CHECK(UniqueSiblingName(cfg, L"custom:c1", L"Fresh") == L"Fresh", "tree: unique sibling name unmodified");

    // depth limit
    Config deep;
    std::wstring prev;
    bool chainOk = true;
    for (int i = 0; i < (int)kMaxCategoryDepth; i++) {
        std::wstring id = L"d" + std::to_wstring(i);
        TreeResult r = CreateCustomUnder(deep, id, L"N" + std::to_wstring(i), prev);
        if (!r.ok) { chainOk = false; break; }
        prev = L"custom:" + id;
    }
    CHECK(chainOk, "tree: chain up to max depth created");
    CHECK(CategoryDepthOf(deep, prev) == kMaxCategoryDepth, "tree: deepest node at max depth");
    CHECK(!CreateCustomUnder(deep, L"toobig", L"X", prev).ok, "tree: node beyond max depth rejected");
    CHECK(!MoveCustom(deep, L"custom:d0", prev).ok, "tree: move under too-deep target rejected");

    // ListCategoryTargets: ordered, labelled with path, subtree exclusion
    std::vector<std::pair<std::wstring, std::wstring>> natives = {{L"cat:16", L"娱乐"}};
    auto targets = ListCategoryTargets(cfg, natives, L"");
    bool sawNative = false, sawPathB = false, sawUnderNative = false;
    for (auto const& t : targets) {
        if (t.key == L"cat:16" && t.isNative && t.depth == 0) sawNative = true;
        if (t.key == L"custom:c2" && t.label == L"A / B") sawPathB = true;
        if (t.key == L"custom:c4" && t.label == L"娱乐 / N" && t.depth == 1) sawUnderNative = true;
    }
    CHECK(sawNative && sawPathB && sawUnderNative, "tree: move targets carry path labels");
    auto excl = ListCategoryTargets(cfg, natives, L"custom:c1");
    for (auto const& t : excl) {
        CHECK(t.key != L"custom:c1" && t.key != L"custom:c2" && t.key != L"custom:c3", "tree: excluded subtree absent from targets");
    }
    CHECK(excl.size() == targets.size() - 3, "tree: exclusion removes exactly the subtree");

    // delete (promote): children lifted, direct apps move to parent, subtree kept
    {
        Config d;
        CreateCustomUnder(d, L"p1", L"Parent", L"");
        CreateCustomUnder(d, L"p2", L"Mid", L"custom:p1");
        CreateCustomUnder(d, L"p3", L"Leaf", L"custom:p2");
        d.customs[1].apps.push_back(L"AppM");
        d.appDest[L"AppM"] = L"custom:p2";
        d.icons[L"custom:p2"] = {L"", L"\uE721"};
        CHECK(DeleteCustom(d, L"custom:p2", false).ok, "tree: promote delete ok");
        CHECK(d.customs.size() == 2, "tree: promote delete removes only target");
        CHECK(ParentKeyOf(d, L"custom:p3") == L"custom:p1", "tree: promote lifts children to parent");
        CHECK(ParentKeyOf(d, L"custom:p1").empty(), "tree: promote keeps grandparent");
        // app moved into custom parent
        auto* pc = FindCustomIn(d, L"custom:p1");
        CHECK(pc && std::find(pc->apps.begin(), pc->apps.end(), L"AppM") != pc->apps.end(), "tree: app moves into custom parent");
        CHECK(d.appDest[L"AppM"] == L"custom:p1", "tree: appDest follows app to custom parent");
        CHECK(d.icons.count(L"custom:p2") == 0, "tree: deleted node icon removed");

        // promote with native parent
        Config d2;
        CreateCustomUnder(d2, L"n1", L"UnderNative", L"cat:13");
        CreateCustomUnder(d2, L"n2", L"Child", L"custom:n1");
        d2.customs[0].apps.push_back(L"AppN");
        d2.appDest[L"AppN"] = L"custom:n1";
        CHECK(DeleteCustom(d2, L"custom:n1", false).ok, "tree: promote delete under native ok");
        CHECK(ParentKeyOf(d2, L"custom:n2") == L"cat:13", "tree: native parent promoted children");
        CHECK(d2.appDest[L"AppN"] == L"cat:13", "tree: app override retargeted to native parent");

        // promote at root: app returns to native (override dropped)
        Config d3;
        CreateCustomUnder(d3, L"r1", L"Root", L"");
        d3.customs[0].apps.push_back(L"AppR");
        d3.appDest[L"AppR"] = L"custom:r1";
        CHECK(DeleteCustom(d3, L"custom:r1", false).ok, "tree: promote delete at root ok");
        CHECK(d3.appDest.count(L"AppR") == 0, "tree: root promote restores app to native");
        CHECK(!DeleteCustom(d3, L"custom:r1", false).ok, "tree: delete missing rejected");

        // recursive delete: whole subtree removed, apps restored, icons cleared
        Config d4;
        CreateCustomUnder(d4, L"x1", L"X", L"");
        CreateCustomUnder(d4, L"x2", L"X2", L"custom:x1");
        CreateCustomUnder(d4, L"x3", L"X3", L"custom:x2");
        CreateCustomUnder(d4, L"y1", L"Y", L"");
        CreateCustomUnder(d4, L"y2", L"Y2", L"custom:y1");
        d4.customs[1].apps = {L"App2"};
        d4.customs[2].apps = {L"App3"};
        d4.appDest[L"App2"] = L"custom:x2";
        d4.appDest[L"App3"] = L"custom:x3";
        d4.appDest[L"AppY"] = L"custom:y2";
        d4.icons[L"custom:x2"] = {L"", L"\uE721"};
        d4.icons[L"custom:x3"] = {L"", L"\uE722"};
        d4.icons[L"custom:y2"] = {L"", L"\uE723"};
        CHECK(DeleteCustom(d4, L"custom:x1", true).ok, "tree: recursive delete ok");
        CHECK(d4.customs.size() == 2, "tree: recursive delete removes whole subtree only");
        CHECK(FindCustomIn(d4, L"custom:x2") == nullptr && FindCustomIn(d4, L"custom:x3") == nullptr, "tree: all descendants removed");
        CHECK(FindCustomIn(d4, L"custom:y2") != nullptr, "tree: unrelated subtree untouched");
        CHECK(d4.appDest.count(L"App2") == 0 && d4.appDest.count(L"App3") == 0, "tree: apps freed by recursive delete");
        CHECK(d4.appDest[L"AppY"] == L"custom:y2", "tree: unrelated appDest untouched");
        CHECK(d4.icons.count(L"custom:x2") == 0 && d4.icons.count(L"custom:x3") == 0, "tree: recursive delete clears subtree icons");
        CHECK(d4.icons.count(L"custom:y2") == 1, "tree: unrelated icon untouched");
    }

    // RestoreAppToNative removes every membership reference
    {
        Config r;
        CreateCustomUnder(r, L"s1", L"S1", L"");
        CreateCustomUnder(r, L"s2", L"S2", L"custom:s1");
        r.customs[0].apps = {L"AppS", L"Other"};
        r.customs[1].apps = {L"AppS"};
        r.appDest[L"AppS"] = L"custom:s2";
        CHECK(RestoreAppToNative(r, L"AppS").ok, "tree: restore app to native ok");
        CHECK(r.appDest.count(L"AppS") == 0, "tree: restore clears appDest");
        CHECK(std::find(r.customs[0].apps.begin(), r.customs[0].apps.end(), L"AppS") == r.customs[0].apps.end(), "tree: restore removes parent membership");
        CHECK(r.customs[1].apps.empty(), "tree: restore removes nested membership");
        CHECK(r.customs[0].apps.size() == 1 && r.customs[0].apps[0] == L"Other", "tree: restore keeps other apps");
    }

    // Normalize: malformed / dangling / self / cycle / depth -> root, appDest pruned
    {
        Config bad;
        CustomCategory a; a.id = L"a"; a.name = L"A"; a.parent = L"custom:missing";
        CustomCategory b; b.id = L"b"; b.name = L"B"; b.parent = L"custom:c";
        CustomCategory c; c.id = L"c"; c.name = L"C"; c.parent = L"custom:b"; // b<->c cycle
        CustomCategory d; d.id = L"d"; d.name = L"D"; d.parent = L"custom:d"; // self
        CustomCategory e; e.id = L"e"; e.name = L"E"; e.parent = L"cat:01";  // malformed
        CustomCategory f; f.id = L"f"; f.name = L"F"; f.parent = L"custom:a"; // valid-looking
        bad.customs = {a, b, c, d, e, f};
        bad.appDest[L"App1"] = L"custom:ghost";
        bad.appDest[L"App2"] = L"cat:16";
        bad.appDest[L"App3"] = L"none";
        auto warns = NormalizeCategoryTree(bad);
        CHECK(!warns.empty(), "tree: normalize reports repairs");
        CHECK(ParentKeyOf(bad, L"custom:a").empty(), "tree: dangling parent -> root");
        CHECK(ParentKeyOf(bad, L"custom:d").empty(), "tree: self parent -> root");
        CHECK(ParentKeyOf(bad, L"custom:e").empty(), "tree: malformed parent -> root");
        CHECK(ParentKeyOf(bad, L"custom:b").empty() || ParentKeyOf(bad, L"custom:c").empty(), "tree: cycle broken");
        bool cycleFree = true;
        for (auto const& n : bad.customs) {
            std::wstring cur = CustomKey(n.id);
            for (size_t step = 0; step < bad.customs.size() + 2; step++) {
                auto const* x = FindCustomIn(bad, cur);
                if (!x || x->parent.empty()) break;
                if (x->parent == CustomKey(n.id)) { cycleFree = false; break; }
                cur = x->parent;
            }
        }
        CHECK(cycleFree, "tree: normalized tree has no cycles");
        CHECK(ValidateTreeDepthOk(bad), "tree: normalized tree within depth limit");
        CHECK(bad.appDest.count(L"App1") == 0, "tree: appDest to missing node dropped");
        CHECK(bad.appDest[L"App2"] == L"cat:16", "tree: native appDest kept");
        CHECK(bad.appDest[L"App3"] == L"none", "tree: none appDest kept");
        // idempotent
        CHECK(NormalizeCategoryTree(bad).empty(), "tree: second normalize is a no-op");
    }
}

// helper used by TestCategoryTree's depth assertion
static bool ValidateTreeDepthOk(Config const& cfg) {
    for (auto const& c : cfg.customs) {
        size_t d = CategoryDepthOf(cfg, CustomKey(c.id));
        if (d == 0 || d > kMaxCategoryDepth) return false;
    }
    return true;
}

static void TestCategoryTreePersistence() {
    std::wstring cf = TempFile(L"tree.json");
    DeleteFileW((cf + L".v2.bak").c_str());
    WriteFileUtf8(cf, "{\"version\": 2, \"customs\": [{\"id\": \"c1\", \"name\": \"A\", \"apps\": [\"App1\"]}], \"appDest\": {\"App1\": \"custom:c1\"}}");
    g_cfgPath = cf;
    {
        std::lock_guard<std::recursive_mutex> lk(g_cfgMu);
        CHECK(LoadConfigLocked() == ConfigLoadStatus::Migrated, "treefile: v2 file -> Migrated");
        CHECK(g_cfg.customs.size() == 1 && g_cfg.customs[0].parent.empty(), "treefile: v2 node parent defaults to root");
        CHECK(g_cfg.appDest[L"App1"] == L"custom:c1", "treefile: v2 appDest preserved");
        CHECK(FileExistsW(cf + L".v2.bak"), "treefile: v2 pre-migration backup created");
        CHECK(CreateCustomUnder(g_cfg, L"c2", L"B", L"custom:c1").ok, "treefile: create child");
        CHECK(CreateCustomUnder(g_cfg, L"c3", L"C", L"custom:c2").ok, "treefile: create grandchild");
        std::string ser = SerializeConfigLocked();
        CHECK(ser.find("\"version\": 3") != std::string::npos, "treefile: serialized version 3");
        CHECK(ser.find("\"parent\": \"custom:c1\"") != std::string::npos, "treefile: parent field serialized");
        CHECK(ser.find("\"parent\": \"\"") != std::string::npos, "treefile: root parent serialized as empty string");
        WriteFileUtf8(cf, ser);
        CHECK(LoadConfigLocked() == ConfigLoadStatus::Loaded, "treefile: reload serialized -> Loaded");
        CHECK(g_cfg.customs.size() == 3, "treefile: reload keeps all nodes");
        CHECK(ParentKeyOf(g_cfg, L"custom:c2") == L"custom:c1", "treefile: reload keeps child parent");
        CHECK(ParentKeyOf(g_cfg, L"custom:c3") == L"custom:c2", "treefile: reload keeps grandchild parent");
        CHECK(ParentKeyOf(g_cfg, L"custom:c1").empty(), "treefile: reload keeps root parent empty");
        CHECK(g_cfg.appDest[L"App1"] == L"custom:c1", "treefile: reload keeps appDest");
        CHECK(g_cfg.customs[0].apps.size() == 1 && g_cfg.customs[0].apps[0] == L"App1", "treefile: reload keeps apps");

        // v3 file with cyclic/dangling parents is repaired on load
        WriteFileUtf8(cf, "{\"version\": 3, \"customs\": ["
                          "{\"id\": \"p\", \"name\": \"P\", \"parent\": \"custom:q\", \"apps\": []},"
                          "{\"id\": \"q\", \"name\": \"Q\", \"parent\": \"custom:p\", \"apps\": []},"
                          "{\"id\": \"z\", \"name\": \"Z\", \"parent\": \"custom:gone\", \"apps\": []}]}");
        CHECK(LoadConfigLocked() == ConfigLoadStatus::Loaded, "treefile: broken v3 still loads");
        CHECK(g_cfg.customs.size() == 3, "treefile: broken v3 keeps all nodes");
        CHECK(ValidateTreeDepthOk(g_cfg), "treefile: broken v3 nodes have valid depth");
        bool anyCycle = false;
        for (auto const& n : g_cfg.customs) {
            if (IsDescendantOf(g_cfg, n.parent, CustomKey(n.id))) anyCycle = true;
        }
        CHECK(!anyCycle, "treefile: broken v3 cycle repaired on load");
    }
    DeleteFileW((cf + L".v2.bak").c_str());
    DeleteFileW(cf.c_str());
    g_cfgPath.clear();
}


// ---- Stage 7.2-C1: panel navigation state (view-only) ----
static void TestPanelNav() {
    Config cfg;
    CreateCustomUnder(cfg, L"a", L"A", L"");
    CreateCustomUnder(cfg, L"a1", L"A1", L"custom:a");
    CreateCustomUnder(cfg, L"a11", L"A11", L"custom:a1");
    CreateCustomUnder(cfg, L"b", L"B", L"");

    // existence / classification
    CHECK(PanelCategoryExists(cfg, L"custom:a"), "nav: existing custom key");
    CHECK(PanelCategoryExists(cfg, L"cat:16"), "nav: native key accepted");
    CHECK(!PanelCategoryExists(cfg, L"custom:zz"), "nav: missing custom key rejected");
    CHECK(!PanelCategoryExists(cfg, L"cat:01"), "nav: malformed native key rejected");
    CHECK(!PanelCategoryExists(cfg, L""), "nav: empty key rejected");

    // start
    PanelNav nav;
    unsigned long long g0 = nav.gen;
    CHECK(!PanelNavStart(nav, cfg, L"custom:zz"), "nav: start on missing key rejected");
    CHECK(!nav.active && nav.stack.empty() && nav.gen == g0, "nav: rejected start leaves state untouched");
    CHECK(PanelNavStart(nav, cfg, L"custom:a"), "nav: start on root category");
    CHECK(nav.active && nav.rootKey == L"custom:a", "nav: rootKey recorded");
    CHECK(PanelNavCurrent(nav) == L"custom:a" && PanelNavDepth(nav) == 1, "nav: initial depth 1");
    CHECK(!PanelNavCanGoBack(nav), "nav: cannot go back at depth 1");
    CHECK(nav.gen > g0, "nav: start bumps generation");

    // push validation (only direct children of the displayed node)
    {
        PanelNav idle;
        CHECK(!PanelNavPush(idle, cfg, L"custom:a1"), "nav: push before start rejected (inactive)");
    }
    CHECK(!PanelNavPush(nav, cfg, L"custom:a"), "nav: push current itself rejected");
    CHECK(!PanelNavPush(nav, cfg, L"custom:b"), "nav: push sibling/non-child rejected");
    CHECK(!PanelNavPush(nav, cfg, L"custom:a11"), "nav: push grandchild rejected");
    CHECK(!PanelNavPush(nav, cfg, L"custom:zz"), "nav: push missing rejected");
    CHECK(PanelNavCurrent(nav) == L"custom:a", "nav: rejected pushes did not move");
    CHECK(PanelNavPush(nav, cfg, L"custom:a1"), "nav: push direct child");
    CHECK(PanelNavCurrent(nav) == L"custom:a1" && PanelNavDepth(nav) == 2 && PanelNavCanGoBack(nav), "nav: depth 2 after push");
    CHECK(PanelNavPush(nav, cfg, L"custom:a11"), "nav: push grandchild from child");
    CHECK(PanelNavCurrent(nav) == L"custom:a11" && PanelNavDepth(nav) == 3, "nav: depth 3");

    // menu context capture / stale rejection
    PanelMenuCtx c11 = PanelNavCaptureMenu(nav);
    CHECK(c11.valid && c11.key == L"custom:a11", "nav: menu ctx captures current key");
    CHECK(PanelNavMenuStillValid(nav, cfg, c11), "nav: fresh menu ctx valid");
    CHECK(PanelNavBack(nav, cfg), "nav: back from depth 3");
    CHECK(PanelNavCurrent(nav) == L"custom:a1", "nav: back lands on parent");
    CHECK(!PanelNavMenuStillValid(nav, cfg, c11), "nav: stale ctx invalid after navigation");
    PanelMenuCtx c1 = PanelNavCaptureMenu(nav);
    CHECK(PanelNavMenuStillValid(nav, cfg, c1), "nav: fresh ctx at depth 2 valid");
    // config change without navigation does not make a ctx silently point elsewhere
    {
        Config tmp = cfg;
        tmp.customs.erase(std::remove_if(tmp.customs.begin(), tmp.customs.end(),
                                         [](CustomCategory const& c) { return c.id == L"a1"; }), tmp.customs.end());
        CHECK(!PanelNavMenuStillValid(nav, tmp, c1), "nav: ctx invalid when its category vanished");
    }

    // back / root / bounds
    CHECK(PanelNavBack(nav, cfg), "nav: back to root");
    CHECK(PanelNavCurrent(nav) == L"custom:a" && PanelNavDepth(nav) == 1 && nav.active, "nav: at root depth 1");
    unsigned long long gBefore = nav.gen;
    CHECK(!PanelNavBack(nav, cfg), "nav: back at root rejected");
    CHECK(nav.gen == gBefore && PanelNavCurrent(nav) == L"custom:a", "nav: rejected back leaves state untouched");

    // parent resolution for "new subcategory"
    std::wstring parent;
    {
        PanelNav inactive;
        CHECK(PanelNavParentForCreate(inactive, cfg, parent) && parent.empty(), "nav: root view creates at root");
    }
    CHECK(PanelNavParentForCreate(nav, cfg, parent) && parent == L"custom:a", "nav: active root panel creates under it");
    PanelNav deep;
    PanelNavStart(deep, cfg, L"custom:a");
    PanelNavPush(deep, cfg, L"custom:a1");
    PanelNavPush(deep, cfg, L"custom:a11");
    CHECK(PanelNavParentForCreate(deep, cfg, parent) && parent == L"custom:a11", "nav: deep panel creates under displayed node");
    // invalid/vanished current must be rejected, never fall back to root
    PanelNav broken;
    broken.active = true; broken.stack = {L"custom:ghost"};
    parent = L"should-not-change";
    CHECK(!PanelNavParentForCreate(broken, cfg, parent), "nav: invalid current rejected (no root fallback)");
    CHECK(parent == L"should-not-change", "nav: rejected parent resolution does not modify output");
    // explicit card target
    CHECK(PanelNavParentForCard(cfg, L"custom:a1", parent) && parent == L"custom:a1", "nav: card-target parent");
    CHECK(!PanelNavParentForCard(cfg, L"custom:ghost", parent), "nav: missing card target rejected");
    CHECK(!PanelNavParentForCard(cfg, L"", parent), "nav: empty card target rejected");

    // reconcile after delete: walk back to surviving ancestor
    {
        PanelNav r;
        PanelNavStart(r, cfg, L"custom:a");
        PanelNavPush(r, cfg, L"custom:a1");
        PanelNavPush(r, cfg, L"custom:a11");
        Config c2 = cfg;
        c2.customs.erase(std::remove_if(c2.customs.begin(), c2.customs.end(),
                                        [](CustomCategory const& c) { return c.id == L"a11"; }), c2.customs.end());
        PanelNavReconcile(r, c2);
        CHECK(r.active && PanelNavCurrent(r) == L"custom:a1" && PanelNavDepth(r) == 2, "nav: reconcile after child deleted falls to parent");
        Config c3 = c2;
        c3.customs.erase(std::remove_if(c3.customs.begin(), c3.customs.end(),
                                        [](CustomCategory const& c) { return c.id == L"a1"; }), c3.customs.end());
        PanelNavReconcile(r, c3);
        CHECK(r.active && PanelNavCurrent(r) == L"custom:a" && PanelNavDepth(r) == 1, "nav: reconcile after parent deleted falls to root of session");
        Config c4 = c3;
        c4.customs.erase(std::remove_if(c4.customs.begin(), c4.customs.end(),
                                        [](CustomCategory const& c) { return c.id == L"a"; }), c4.customs.end());
        PanelNavReconcile(r, c4);
        CHECK(!r.active && r.stack.empty() && r.rootKey.empty(), "nav: reconcile after session root deleted -> inactive");
    }

    // reconcile after move: chain follows real parents, root follows new chain
    {
        PanelNav r;
        PanelNavStart(r, cfg, L"custom:a");
        PanelNavPush(r, cfg, L"custom:a1");
        Config c2 = cfg;
        for (auto& c : c2.customs) if (c.id == L"a1") c.parent = L"custom:b";
        PanelNavReconcile(r, c2);
        CHECK(r.active && PanelNavCurrent(r) == L"custom:a1", "nav: moved node stays current");
        CHECK(r.stack.size() == 2 && r.stack[0] == L"custom:b" && r.stack[1] == L"custom:a1", "nav: stack rebuilt along new parent chain");
        CHECK(r.rootKey == L"custom:b", "nav: rootKey follows new chain");
    }

    // reconcile is idempotent when nothing changed; rename keeps navigation
    {
        PanelNav r;
        PanelNavStart(r, cfg, L"custom:a");
        PanelNavPush(r, cfg, L"custom:a1");
        unsigned long long gg = r.gen;
        PanelNavReconcile(r, cfg);
        CHECK(r.gen == gg && PanelNavCurrent(r) == L"custom:a1", "nav: reconcile no-op when consistent");
        Config c2 = cfg;
        for (auto& c : c2.customs) if (c.id == L"a1") c.name = L"Renamed";
        PanelNavReconcile(r, c2);
        CHECK(r.gen == gg && PanelNavCurrent(r) == L"custom:a1", "nav: rename keeps navigation");
    }

    // reset clears everything
    PanelNavReset(deep);
    CHECK(!deep.active && deep.stack.empty() && deep.rootKey.empty(), "nav: reset clears state");
}

int main() {
    TestJson();
    TestJsonStrict();
    TestFileUtils();
    TestConfig();
    TestConfigStatuses();
    TestAppRegistry();
    TestCategoryModel();
    TestCategoryModelIntegration();
    TestCategoryTree();
    TestCategoryTreePersistence();
    TestPanelNav();
    TestCardLayout();
    TestStartMenuClasses();
    TestImageLimits();
    TestCryptoAndPolicy();
    TestLifecycleCore();
    TestPerfStats();
    printf("UNIT_TESTS pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
