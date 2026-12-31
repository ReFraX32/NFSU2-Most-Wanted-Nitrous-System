#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

// ============================================================================
// SPEED2.EXE (Need for Speed: Underground 2) static addresses.
// Recovered by static reverse engineering and cross-checked against multiple
// call sites in the game itself. RVAs are relative to the SPEED2.EXE module
// base (image base 0x400000).
//
// Racer roster (global array, RVA 0x49CCF8):
//   roster[i]           DWORD  car entity pointer for racer slot i
// Built by FUN_005f0d20, which sorts racers by type (local-player class first,
// so roster[0] is the local player's entity) and writes each entity's short
// slot index at entity+0x08.
//
// Car entity (the object in the roster; the CarState sub-structure is embedded
// at entity+0x40, so CarState+0x414..0x420 == entity+0x454..0x460):
//   +0x14        ptr    racer info; (int at racerinfo+4) is the racer type
//   +0x430       float  display speed in m/s - the exact value the HUD
//                        speedometer multiplies by 3.6 (km/h) or 2.237 (mph)
//                        before rounding for the digital readout
//   +0x454       int    nitrous capacity in fixed-point units
//                        (0x7FFFFFFF sentinel = no nitrous / infinite)
//   +0x458       int    nitrous drain per tick while boosting
//   +0x45C       int    nitrous current amount in fixed-point units
//   +0x460       int    boost-active reference (nonzero while boosting)
// Fixed-point scale in the game code is 0.00025 (4000 units = 1 second of
// boost); the game reads/writes these ints through fild/fistp.
//
// Gameplay Options UI (UI_Options.fng & UI_PauseOptions.fng):
//   Both menus build polymorphic 0x54-byte OptionWidget objects using
//   operator new (RVA 0x175620) and ctor (RVA 0x11E230), assign a vtable
//   (e.g. Rearview Mirror at RVA 0x391C48, 18 dwords), and append them via:
//     Main Menu  (UI_Options.fng, 12 slots):      RVA 0x14EF30 (Save @ 0x0B7598)
//     Pause Menu (UI_PauseOptions.fng, 11 slots): RVA 0x14F170 (Save @ 0x0C3C4F)
//   Widget fields:
//     +0x2C  FEObject*  option name text (OPTION_NAME_%d)
//     +0x30  FEObject*  option value text (OPTION_DATA_%d)
//
// Other globals:
//   RVA 0x4384B8  int    pause flag (1 = paused), see FUN_0052cdd0/FUN_0050c680
//   RVA 0x49E7E6  byte   metric units option (nonzero = HUD shows km/h)
// ============================================================================
namespace game {
    constexpr uintptr_t RACER_ROSTER        = 0x49CCF8;
    constexpr uintptr_t PAUSE_FLAG          = 0x4384B8;

    constexpr intptr_t  ENT_RACER_INFO      = 0x14;
    constexpr intptr_t  ENT_SPEED_MS        = 0x430;
    constexpr intptr_t  ENT_NITRO_MAX       = 0x454;
    constexpr intptr_t  ENT_NITRO_CURRENT   = 0x45C;
    constexpr intptr_t  ENT_NITRO_BOOSTED   = 0x460;

    constexpr int NITRO_NO_SENTINEL = 0x7FFFFFFF;
    constexpr int MAX_RACERS = 22;  // roster parallel arrays are 0x58 (22 slots) apart

    // Frontend Gameplay Options helpers (RVAs from 0x400000)
    constexpr uintptr_t FN_GAME_NEW         = 0x175620; // __cdecl void*(size_t)
    constexpr uintptr_t FN_WIDGET_CTOR      = 0x11E230; // __thiscall void*(self, p1, p2, p3, p4, flag)
    constexpr uintptr_t FN_ADD_OPTION_MM    = 0x14EF30; // __thiscall int(screen, widget, arrowStyle)
    constexpr uintptr_t FN_ADD_OPTION_PM    = 0x14F170; // __thiscall int(screen, widget, enabled)
    constexpr uintptr_t FN_FENG_SET_LANG    = 0x10C900; // __cdecl void(feObj, hash)
    constexpr uintptr_t FN_GET_LOCAL_STR    = 0x0FF9D0; // edx=hash -> eax=const char*
    constexpr uintptr_t VTBL_REARVIEW       = 0x391C48; // 18-entry template vtable

    constexpr uintptr_t MM_SAVE_ADD_CALL    = 0x0B7598; // E8 93 79 09 00 -> call 0x54EF30
    constexpr uintptr_t PM_SAVE_ADD_CALL    = 0x0C3C4F; // E8 1C B5 08 00 -> call 0x54F170

    constexpr size_t    WIDGET_SIZE         = 0x54;
    constexpr size_t    VTBL_COUNT          = 18;
    constexpr intptr_t  WIDGET_OFF_LABEL    = 0x2C;
    constexpr intptr_t  WIDGET_OFF_VALUE    = 0x30;

    constexpr uint32_t  MSG_OPT_RIGHT       = 0x9120409E;
    constexpr uint32_t  MSG_OPT_LEFT        = 0xB5971BF1;
    constexpr uint32_t  HASH_ON             = 0x0000063C;
    constexpr uint32_t  HASH_OFF            = 0x0000CCFA;

    // Custom bStringHash keys (verified non-colliding with English.bin)
    constexpr uint32_t  HASH_MW_NITROUS     = 0x8F664BA8; // "MW_NITROUS_OPT"
    constexpr uint32_t  HASH_DOUBLE_NITROUS = 0x67121CFF; // "DOUBLE_NITROUS_OPT"
    constexpr uint32_t  HASH_FAST_REFILL    = 0xE2D8BDBC; // "FAST_REFILL_OPT"

    static bool Readable(const void* p, size_t len) {
        return p != nullptr && !IsBadReadPtr(p, len);
    }

    static bool IsGamePaused(uintptr_t base) {
        const int* flag = reinterpret_cast<const int*>(base + PAUSE_FLAG);
        return Readable(flag, 4) && *flag == 1;
    }

    // Resolves the local player's car entity for this frame, or 0.
    // The roster builder puts the local-player class (type 1) racer first.
    static uintptr_t FindPlayerEntity(uintptr_t base) {
        uintptr_t roster = base + RACER_ROSTER;
        if (!Readable(reinterpret_cast<const void*>(roster), 4)) return 0;

        uintptr_t ent = *reinterpret_cast<uintptr_t*>(roster);
        if (ent == 0) return 0;
        if (!Readable(reinterpret_cast<const void*>(ent + ENT_NITRO_CURRENT), 0x10)) return 0;

        // Sanity: the player's racer info should report the local-player type.
        if (Readable(reinterpret_cast<const void*>(ent + ENT_RACER_INFO), 8)) {
            uintptr_t info = *reinterpret_cast<uintptr_t*>(ent + ENT_RACER_INFO);
            if (info != 0 && Readable(reinterpret_cast<const void*>(info + 4), 4) &&
                *reinterpret_cast<int*>(info + 4) != 1) {
                return 0;
            }
        }
        return ent;
    }
}

static uintptr_t g_gameBase = 0;
static std::wstring g_iniPath;
static std::atomic<bool> g_modEnabled{ true };
static std::atomic<bool> g_doubleNitrous{ false };
static std::atomic<bool> g_fastRefill{ false };

static void SaveBoolSetting(const wchar_t* key, bool value) {
    if (g_iniPath.empty()) return;
    WritePrivateProfileStringW(L"Settings", key, value ? L"1" : L"0", g_iniPath.c_str());
}

static void LoadConfig(const std::wstring& iniPath) {
    wchar_t buffer[16] = { 0 };

    DWORD attrs = GetFileAttributesW(iniPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        FILE* f;
        _wfopen_s(&f, iniPath.c_str(), L"w, ccs=UTF-8");
        if (f) {
            fwprintf(f,
                L"; NFSU2 Most Wanted Nitrous System Configuration\n"
                L"; ================================================\n"
                L"\n"
                L"[Settings]\n"
                L"\n"
                L"Enabled       = 1    ; Enables or disables the Most Wanted nitrous refill system. (0 = Off, 1 = On)\n"
                L"DoubleNitrous = 0    ; Doubles maximum nitrous capacity for longer use (refills both bars). (0 = Off, 1 = On)\n"
                L"FastRefill    = 0    ; Speeds up nitrous refill and shortens cooldown after use.            (0 = Off, 1 = On)\n"
            );
            fclose(f);
        }
        else {
            g_modEnabled.store(true);
            g_doubleNitrous.store(false);
            g_fastRefill.store(false);
            return;
        }
    }

    GetPrivateProfileStringW(L"Settings", L"Enabled", L"1", buffer, 16, iniPath.c_str());
    g_modEnabled.store(wcstol(buffer, nullptr, 10) != 0);

    GetPrivateProfileStringW(L"Settings", L"DoubleNitrous", L"0", buffer, 16, iniPath.c_str());
    g_doubleNitrous.store(wcstol(buffer, nullptr, 10) != 0);

    GetPrivateProfileStringW(L"Settings", L"FastRefill", L"0", buffer, 16, iniPath.c_str());
    g_fastRefill.store(wcstol(buffer, nullptr, 10) != 0);
}

// ============================================================================
// Native SPEED2.EXE Options -> Gameplay integration (Main Menu & Pause Menu)
// ============================================================================
using GameNewFn        = void*(__cdecl*)(size_t);
using WidgetCtorFn     = void*(__thiscall*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, int);
using AddOptionFn      = int(__thiscall*)(uintptr_t, void*, int);
using BaseActFn        = void(__thiscall*)(uintptr_t, uint32_t);
using DrawFn           = void(__thiscall*)(uintptr_t);
using FEngSetLangFn    = void(__cdecl*)(void*, uint32_t);

static const char g_strMwNitrous[]     = "MW Nitrous";
static const char g_strDoubleNitrous[] = "Double Nitrous";
static const char g_strFastRefill[]    = "Fast Refill";
static uintptr_t g_origGetLocalStr     = 0;

static void* g_vtEnabled[game::VTBL_COUNT]       = {};
static void* g_vtDoubleNitrous[game::VTBL_COUNT] = {};
static void* g_vtFastRefill[game::VTBL_COUNT]    = {};

// Hook on GetLocalizedString (RVA 0x0FF9D0): edx = hash -> eax = const char*.
// Preserves all registers except eax/ecx, matching the original function.
static __declspec(naked) void GetLocalizedStrHook() {
    __asm {
        cmp edx, 0x8F664BA8
        jne check_double
        lea eax, g_strMwNitrous
        ret
    check_double:
        cmp edx, 0x67121CFF
        jne check_fast
        lea eax, g_strDoubleNitrous
        ret
    check_fast:
        cmp edx, 0xE2D8BDBC
        jne call_orig
        lea eax, g_strFastRefill
        ret
    call_orig:
        jmp dword ptr [g_origGetLocalStr]
    }
}

static void DrawToggleWidget(uintptr_t self, uint32_t labelHash, bool value) {
    void* objLabel = *reinterpret_cast<void**>(self + game::WIDGET_OFF_LABEL);
    void* objValue = *reinterpret_cast<void**>(self + game::WIDGET_OFF_VALUE);

    auto setLang = reinterpret_cast<FEngSetLangFn>(g_gameBase + game::FN_FENG_SET_LANG);
    setLang(objLabel, labelHash);
    setLang(objValue, value ? game::HASH_ON : game::HASH_OFF);
}

static void HandleToggleWidgetAct(uintptr_t self, uint32_t msg,
                                  std::atomic<bool>& setting, const wchar_t* iniKey) {
    if (msg == game::MSG_OPT_RIGHT || msg == game::MSG_OPT_LEFT) {
        const bool newVal = !setting.load();
        setting.store(newVal);
        SaveBoolSetting(iniKey, newVal);
    }

    auto vtbl = *reinterpret_cast<void***>(self);
    auto baseAct = reinterpret_cast<BaseActFn>(vtbl[16]); // +0x40
    auto draw    = reinterpret_cast<DrawFn>(vtbl[3]);     // +0x0C
    baseAct(self, msg);
    draw(self);
}

static void __fastcall Enabled_Draw(uintptr_t self, int /*edx*/) {
    DrawToggleWidget(self, game::HASH_MW_NITROUS, g_modEnabled.load());
}
static void __fastcall Enabled_Act(uintptr_t self, int /*edx*/, uint32_t /*arg1*/, uint32_t msg) {
    HandleToggleWidgetAct(self, msg, g_modEnabled, L"Enabled");
}

static void __fastcall DoubleNitrous_Draw(uintptr_t self, int /*edx*/) {
    DrawToggleWidget(self, game::HASH_DOUBLE_NITROUS, g_doubleNitrous.load());
}
static void __fastcall DoubleNitrous_Act(uintptr_t self, int /*edx*/, uint32_t /*arg1*/, uint32_t msg) {
    HandleToggleWidgetAct(self, msg, g_doubleNitrous, L"DoubleNitrous");
}

static void __fastcall FastRefill_Draw(uintptr_t self, int /*edx*/) {
    DrawToggleWidget(self, game::HASH_FAST_REFILL, g_fastRefill.load());
}
static void __fastcall FastRefill_Act(uintptr_t self, int /*edx*/, uint32_t /*arg1*/, uint32_t msg) {
    HandleToggleWidgetAct(self, msg, g_fastRefill, L"FastRefill");
}

static void* CreateToggleWidget(uintptr_t screen, void** vtbl) {
    auto gameNew = reinterpret_cast<GameNewFn>(g_gameBase + game::FN_GAME_NEW);
    auto ctor    = reinterpret_cast<WidgetCtorFn>(g_gameBase + game::FN_WIDGET_CTOR);

    void* widget = gameNew(game::WIDGET_SIZE);
    if (widget == nullptr) return nullptr;

    ctor(widget, screen + 0xFC, screen + 0x10C, screen + 0x114, screen + 0x11C, 1);
    *reinterpret_cast<void***>(widget) = vtbl;
    return widget;
}

static void AppendCustomOptions(uintptr_t screen, AddOptionFn addFn) {
    void** vtables[3] = { g_vtEnabled, g_vtDoubleNitrous, g_vtFastRefill };
    for (void** vtbl : vtables) {
        void* widget = CreateToggleWidget(screen, vtbl);
        if (widget != nullptr) {
            addFn(screen, widget, 1);
        }
    }
}

static int __fastcall AddOptionsThenSave_MM(uintptr_t screen, int /*edx*/, void* saveWidget, int arrowStyle) {
    auto addMM = reinterpret_cast<AddOptionFn>(g_gameBase + game::FN_ADD_OPTION_MM);
    AppendCustomOptions(screen, addMM);
    return addMM(screen, saveWidget, arrowStyle);
}

static int __fastcall AddOptionsThenSave_PM(uintptr_t screen, int /*edx*/, void* saveWidget, int enabled) {
    auto addPM = reinterpret_cast<AddOptionFn>(g_gameBase + game::FN_ADD_OPTION_PM);
    AppendCustomOptions(screen, addPM);
    return addPM(screen, saveWidget, enabled);
}

static bool WriteBytes(uintptr_t addr, const void* bytes, size_t len) {
    DWORD oldProtect = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(addr), len, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(addr), bytes, len);
    VirtualProtect(reinterpret_cast<void*>(addr), len, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(addr), len);
    return true;
}

static bool PatchRelCall(uintptr_t callSite, const void* target) {
    uint8_t patch[5];
    patch[0] = 0xE8;
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(target) - (callSite + 5));
    std::memcpy(patch + 1, &rel, sizeof(rel));
    return WriteBytes(callSite, patch, sizeof(patch));
}

static bool MatchesBytes(uintptr_t addr, const uint8_t* expected, size_t len) {
    return game::Readable(reinterpret_cast<const void*>(addr), len) &&
           std::memcmp(reinterpret_cast<const void*>(addr), expected, len) == 0;
}

static void InitWidgetVtable(void** dst, const void* const* src, void* actFn, void* drawFn) {
    std::memcpy(dst, src, sizeof(void*) * game::VTBL_COUNT);
    dst[1] = actFn;  // +0x04
    dst[3] = drawFn; // +0x0C
}

static bool InstallGetLocalStrHook(uintptr_t base) {
    const uintptr_t target = base + game::FN_GET_LOCAL_STR;
    const uint8_t expected[7] = { 0x53, 0x8B, 0x1D, 0xD8, 0x83, 0x83, 0x00 };

    if (MatchesBytes(target, expected, sizeof(expected))) {
        uint8_t* tramp = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (tramp == nullptr) return false;

        std::memcpy(tramp, expected, sizeof(expected));
        tramp[7] = 0xE9;
        const int32_t backRel = static_cast<int32_t>((target + 7) - (reinterpret_cast<uintptr_t>(tramp) + 12));
        std::memcpy(tramp + 8, &backRel, sizeof(backRel));
        FlushInstructionCache(GetCurrentProcess(), tramp, 12);

        g_origGetLocalStr = reinterpret_cast<uintptr_t>(tramp);

        uint8_t patch[7] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90 };
        const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&GetLocalizedStrHook) - (target + 5));
        std::memcpy(patch + 1, &rel, sizeof(rel));
        return WriteBytes(target, patch, sizeof(patch));
    }

    // If another mod already placed a rel32 jmp at 0x4FF9D0, chain to it.
    if (game::Readable(reinterpret_cast<const void*>(target), 5) &&
        *reinterpret_cast<const uint8_t*>(target) == 0xE9) {
        const int32_t existingRel = *reinterpret_cast<const int32_t*>(target + 1);
        g_origGetLocalStr = (target + 5) + existingRel;

        uint8_t patch[5] = { 0xE9, 0, 0, 0, 0 };
        const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&GetLocalizedStrHook) - (target + 5));
        std::memcpy(patch + 1, &rel, sizeof(rel));
        return WriteBytes(target, patch, sizeof(patch));
    }

    return false;
}

static void InstallMenuHooks(uintptr_t base) {
    g_gameBase = base;

    if (!InstallGetLocalStrHook(base)) return;

    const void* const* srcVtbl = reinterpret_cast<const void* const*>(base + game::VTBL_REARVIEW);
    if (!game::Readable(srcVtbl, sizeof(void*) * game::VTBL_COUNT)) return;

    InitWidgetVtable(g_vtEnabled, srcVtbl,
                     reinterpret_cast<void*>(&Enabled_Act),
                     reinterpret_cast<void*>(&Enabled_Draw));
    InitWidgetVtable(g_vtDoubleNitrous, srcVtbl,
                     reinterpret_cast<void*>(&DoubleNitrous_Act),
                     reinterpret_cast<void*>(&DoubleNitrous_Draw));
    InitWidgetVtable(g_vtFastRefill, srcVtbl,
                     reinterpret_cast<void*>(&FastRefill_Act),
                     reinterpret_cast<void*>(&FastRefill_Draw));

    // Main Menu -> Options -> Gameplay (insert right before Save)
    const uint8_t expectedMmCall[5] = { 0xE8, 0x93, 0x79, 0x09, 0x00 };
    const uintptr_t mmCall = base + game::MM_SAVE_ADD_CALL;
    if (MatchesBytes(mmCall, expectedMmCall, sizeof(expectedMmCall))) {
        PatchRelCall(mmCall, reinterpret_cast<const void*>(&AddOptionsThenSave_MM));
    }

    // Pause Menu (mid-race / free-roam) -> Options -> Gameplay (insert right before Save)
    const uint8_t expectedPmCall[5] = { 0xE8, 0x1C, 0xB5, 0x08, 0x00 };
    const uintptr_t pmCall = base + game::PM_SAVE_ADD_CALL;
    if (MatchesBytes(pmCall, expectedPmCall, sizeof(expectedPmCall))) {
        PatchRelCall(pmCall, reinterpret_cast<const void*>(&AddOptionsThenSave_PM));
    }
}

static void NitrousUpdaterThread(uintptr_t gameBase) {
    const int updateIntervalMs = 25;
    // The game freezes for roughly half a second right after unpausing.
    // Refilling during that freeze shows up as an instant nitrous jump,
    // so hold the refill for 1s total after unpausing.
    const DWORD unpauseBufferMs = 1000;

    int lastNitroValue = -1;
    ULONGLONG lastDecreaseTime = 0;

    ULONGLONG lastUpdateTime = GetTickCount64();
    ULONGLONG gameTime = 0;
    bool wasGamePaused = false;
    ULONGLONG unpauseTime = 0;

    while (true) {
        ULONGLONG now = GetTickCount64();
        ULONGLONG elapsedTime = now - lastUpdateTime;

        if (elapsedTime < updateIntervalMs) {
            Sleep(static_cast<DWORD>(updateIntervalMs - elapsedTime));
            continue;
        }

        bool isGamePaused = game::IsGamePaused(gameBase);

        if (wasGamePaused && !isGamePaused) {
            unpauseTime = now;
        }

        if (!isGamePaused) {
            if (!wasGamePaused) {
                gameTime += elapsedTime;
            }
        }

        lastUpdateTime = now;
        wasGamePaused = isGamePaused;

        if (isGamePaused) {
            Sleep(updateIntervalMs);
            continue;
        }

        if (!g_modEnabled.load()) {
            lastNitroValue = -1;
            lastDecreaseTime = gameTime;
            Sleep(updateIntervalMs);
            continue;
        }

        if ((now - unpauseTime) < unpauseBufferMs) {
            Sleep(updateIntervalMs);
            continue;
        }

        uintptr_t ent = game::FindPlayerEntity(gameBase);
        if (ent == 0) {
            lastNitroValue = -1;
            Sleep(updateIntervalMs);
            continue;
        }

        const int maxNitro = *reinterpret_cast<int*>(ent + game::ENT_NITRO_MAX);
        if (maxNitro <= 0 || maxNitro == game::NITRO_NO_SENTINEL) {
            // No nitrous equipped on this car.
            lastNitroValue = -1;
            Sleep(updateIntervalMs);
            continue;
        }

        const uintptr_t nitroAddr = ent + game::ENT_NITRO_CURRENT;
        int currentValue = *reinterpret_cast<int*>(nitroAddr);
        // Allow up to 2x capacity: the DoubleNitrous option overfills past the
        // normal max (the game bleeds the overfill back down itself).
        if (currentValue < 0 || currentValue > maxNitro * 2) {
            lastNitroValue = -1;
            Sleep(updateIntervalMs);
            continue;
        }

        // The game drains this field while boosting; treat any drop (or an
        // active boost, flagged by the game at +0x460) as nitrous usage and
        // restart the refill cooldown.
        const bool boosting = *reinterpret_cast<int*>(ent + game::ENT_NITRO_BOOSTED) != 0;
        if (boosting || (lastNitroValue >= 0 && currentValue < lastNitroValue)) {
            lastDecreaseTime = gameTime;
        }
        lastNitroValue = currentValue;

        const bool fastRefill = g_fastRefill.load();
        const bool doubleNitrous = g_doubleNitrous.load();
        const DWORD cooldownMs = fastRefill ? 1000 : 2000;

        // Speed converted to mph. The tuning thresholds below (50-100) were
        // authored for mph, so always use the mph scale regardless of what
        // the HUD displays (the game's km/h option only affects the readout).
        const float speedMs = *reinterpret_cast<float*>(ent + game::ENT_SPEED_MS);
        const int carSpeed = static_cast<int>(speedMs * 2.237f);

        int minSpeed = fastRefill ? 20 : 50;
        int maxSpeed = fastRefill ? 140 : 100;
        double minTime = fastRefill ? 35.0 : 50.0;
        double maxTime = fastRefill ? 15.0 : 30.0;

        if (carSpeed < minSpeed) {
            Sleep(updateIntervalMs);
            continue;
        }

        int clampedSpeed = std::max(minSpeed, std::min(carSpeed, maxSpeed));
        double t = (clampedSpeed - minSpeed) / static_cast<double>(maxSpeed - minSpeed);
        double refillTime = minTime + t * (maxTime - minTime);

        // Scale by the real elapsed time so a full bar takes refillTime
        // seconds regardless of how often the update loop actually runs
        // (Sleep granularity makes it ~32 Hz instead of a nominal 40 Hz).
        double dtSec = elapsedTime / 1000.0;
        if (dtSec > 0.25) dtSec = 0.25;  // ignore huge gaps (loading, stalls)
        int refillIncrement = static_cast<int>(maxNitro * dtSec / refillTime);
        if (refillIncrement < 1) refillIncrement = 1;
        int actualMax = doubleNitrous ? maxNitro * 2 : maxNitro;

        if ((gameTime - lastDecreaseTime) >= cooldownMs && currentValue < actualMax) {
            *reinterpret_cast<int*>(nitroAddr) = std::min(currentValue + refillIncrement, actualMax);
        }

        Sleep(updateIntervalMs);
    }
}

static DWORD WINAPI MainThread(HMODULE hModule) {
    wchar_t iniPath[MAX_PATH];
    GetModuleFileNameW(hModule, iniPath, MAX_PATH);
    wchar_t* lastSlash = wcsrchr(iniPath, L'\\');
    if (lastSlash != nullptr) {
        *lastSlash = 0;
    }
    wcscat_s(iniPath, L"\\NFSU2MostWantedNitrousSystem.ini");
    g_iniPath = iniPath;

    LoadConfig(g_iniPath);

    HMODULE hGame = GetModuleHandleW(L"SPEED2.exe");
    if (hGame == nullptr) {
        // Ultimate ASI Loader may run us before SPEED2.exe is mapped under that name.
        hGame = GetModuleHandleW(nullptr);
    }
    uintptr_t gameBase = reinterpret_cast<uintptr_t>(hGame);
    if (gameBase == 0) return 0;

    InstallMenuHooks(gameBase);

    std::thread updater(NitrousUpdaterThread, gameBase);
    updater.detach();
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, (LPTHREAD_START_ROUTINE)MainThread, hModule, 0, nullptr);
    }
    return TRUE;
}
