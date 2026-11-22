// ConvictionAttachments - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, the Ubisoft Connect
// 2015 Conviction_game.exe; retail 1.04 is not mapped yet and is left alone).
//
// Take an attachment you bought off at a weapon stash, and put it back on. In the normal game every
// attachment you bought for a gun type is always on (the stash box says "Equipped" and has no button).
// With this plugin, on a weapon's upgrade page at a stash:
//   - an attachment you own shows an UNEQUIP button; pressing it (or the ToggleKey) takes it off,
//   - a removed one shows an EQUIP button (no price: it stays bought) and puts it back on.
// The choice is per gun type and attachment, kept in ConvictionAttachments.removed next to the INI, and
// applies everywhere the game gives you that gun type (map start, respawn, checkpoints, pickups).
//
// How the game does it (Ubisoft Connect addresses; thiscall, ecx = the weapon unless noted):
//   0x53F4A6  ApplyProfileUpgrades(pawn, removeLocked): for each supported upgrade class (+0xD90 / +0xD94)
//             asks the P.E.C. inventory (vtable +0x88, call at 0x53F518) whether (weapon type +0x7F4,
//             upgrade type [class+0x1C0]+0x7DC) is locked. Unlocked and not attached: spawn (0x53F374).
//             Locked and removeLocked: detach and destroy the instances (+0xDA0 / +0xDA4).
//             Every give (GiveTo 0x53FCD3, inventory 0x5AA443) and the stash rack (0x77A341, with
//             removeLocked = 1) go through it; a gun taken from the stash copies the rack's
//             attachments (0x77A979). So the plugin answers "locked" there for removed attachments
//             (a 6-byte call hook at 0x53F518) and the game does the rest.
//   0x77AA4F  Armory page (UEPLArmoryPage) HUD data: per upgrade box a state byte at data +0xD8 + i
//             (0 = for sale, 2 = owned / "Equipped"); calls 0x785D40, 0x787476 hooked. The plugin writes
//             1 (owned, not equipped) for removed ones. The HUD glue shows state 1 with an "Equip"
//             button in other modes and "Sell" in weapon mode (0xD9D073), and owned weapon upgrades with
//             no button (0xD9D124): both jumps are patched so weapon mode gets "Equip" / "Unequip".
//   0x76A2D5  The stash's "Upgrade" input: call 0x784D4D (can buy?). For an owned upgrade the game
//             does nothing there; the plugin toggles it instead and reports the input handled.
// Actor changes are done on the next engine tick (UGameEngine vtable +0x5C, chained): the stash rack is
// refreshed with the game's own 0x77A341, carried guns of that type get the one attachment detached
// (as 0x53F4A6 does) or spawned (as buying does, 0x77C2CF).
//
// Co-op / online: attachments change damage and noise, and the partner's machine would not know the
// choice, so in a networked session the plugin does nothing (every bought attachment is on, as normal).
//
// Every address is checked against its expected bytes first; on any mismatch nothing is patched.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <share.h>
#include "scc.h"

using scc::g_log;
using scc::g_pid;
using scc::IsGameProcess;
using scc::OpenLog;
using scc::Log;
using scc::ParseKey;
using scc::GameIsForeground;
using scc::CheckBytes;

namespace {

// ---------------------------------------------------------------------------------------------
// Game addresses: scc::VA(retail 1.04, Ubisoft Connect 2015); retail is not mapped (0).
// ---------------------------------------------------------------------------------------------
const DWORD VT_GameEngine = scc::VA(0, 0x010B8044);
constexpr DWORD SLOT_Tick = 0x5C;
const DWORD FN_Tick = scc::VA(0, 0x0079F601);
const DWORD G_NetSession = scc::VA(0, 0x0142F084);       // != 0: networked lockstep session

const DWORD SITE_LockQuery = scc::VA(0, 0x0053F518);     // FF 92 88 00 00 00: call [edx+0x88] in ApplyProfileUpgrades
const DWORD SITE_Build1 = scc::VA(0, 0x00785D40);        // E8 -> 0x77AA4F
const DWORD SITE_Build2 = scc::VA(0, 0x00787476);        // E8 -> 0x77AA4F
const DWORD FN_BuildHud = scc::VA(0, 0x0077AA4F);        // thiscall(page, data), ret 4
const DWORD SITE_UpgradeInput = scc::VA(0, 0x0076A2D5);  // E8 -> 0x784D4D (ecx = rack object)
const DWORD FN_CanUpgrade = scc::VA(0, 0x00784D4D);      // thiscall(rack) -> int
const DWORD PATCH_SellJump = scc::VA(0, 0x00D9D073);     // 75 12: weapon mode, state 1 -> "Sell"
const DWORD PATCH_NoButtonJump = scc::VA(0, 0x00D9D124); // 75 15: weapon mode, state 2 -> no button

const DWORD FN_GetPecInventory = scc::VA(0, 0x005190B1); // thiscall(controller) -> inventory
const DWORD FN_FindWeaponUpgrade = scc::VA(0, 0x004F03C5);  // thiscall(inv, weaponType, upgradeType) -> record
const DWORD FN_RackApply = scc::VA(0, 0x0077A341);       // thiscall(page, weapon), ret 4: ApplyProfileUpgrades(.., 1)
const DWORD FN_HasUpgrade = scc::VA(0, 0x0053F409);      // thiscall(weapon, class) -> nonzero if attached
const DWORD FN_SpawnUpgrade = scc::VA(0, 0x0053F374);    // thiscall(weapon, index), ret 4

// Armory page (UEPLArmoryPage): +0x30 the user (controller; its +0x5F0 is the pawn), +0x68 the item on
// the page, +0x70 the selected upgrade box.
constexpr DWORD PG_User = 0x30, PG_Item = 0x68, PG_Sel = 0x70, PG_Rack = 0x34, PG_RackSel = 0x5C;
constexpr DWORD USER_Pawn = 0x5F0;
constexpr DWORD RACK_Page = 0x390;                       // rack object -> its armory page
constexpr DWORD HUD_State = 0xD8;                        // data: 3 upgrade box state bytes
constexpr DWORD W_IsWeapon = 0x574, W_Type = 0x7F4, W_Supported = 0xD90, W_SupportedCount = 0xD94;
constexpr DWORD W_Upgrades = 0xDA0, W_UpgradeCount = 0xDA4, W_Level = 0x134;
constexpr DWORD CLS_Default = 0x1C0, UPG_Type = 0x7DC, UPG_Class = 0x24;
constexpr DWORD P_Inventory = 0x11F4, INV_Weapons = 0x48;
constexpr DWORD REC_Flags = 8;                           // weapon-upgrade record: bit 0 = bought

struct Sig {
    DWORD va;
    const char* hex;
    const char* what;
};
const Sig kSigs[] = {
    {FN_Tick, "55 8D 6C 24 8C 81 EC 0C 01 00 00 53 56 57 33 FF", "UGameEngine::Tick"},
    {scc::VA(0, 0x0053F503), "0F B6 80 DC 07 00 00 8B 4D F8 8B 11 50 0F B6 86 F4 07 00 00 50 FF 92 88 00 00 00 57 8B CE 89 45 08",
     "ApplyProfileUpgrades: lock query"},
    {scc::VA(0, 0x0053F536), "39 4D 08 74 63 39 8E A4 0D 00 00 89 4D 08 7E 64 8B 86 A0 0D 00 00 8B 4D 08 8B 1C 88 85 DB 74 30 39 7B 24 75 2B 8B 03 56 8B CB FF 90 D0 06 00 00 8B 8E 34 01 00 00 8B 01 6A 01 6A 00 53 FF 90 98 00 00 00",
     "ApplyProfileUpgrades: detach locked"},
    {FN_BuildHud, "55 8D AC 24 58 FF FF FF 81 EC 28 01 00 00", "armory page HUD data"},
    {scc::VA(0, 0x0077AC94), "8B C8 E8 2A 57 D7 FF 85 C0 8B 4D A0 74 28 8A 50 08 80 E2 01 02 D2 88 94 0E D8 00 00 00", "HUD data: upgrade box state"},
    {SITE_Build1, "E8 0A 4D FF FF", "HUD data call 1"},
    {SITE_Build2, "E8 D4 35 FF FF", "HUD data call 2"},
    {scc::VA(0, 0x0076A2D3), "8B CF E8 73 AA 01 00 85 C0 0F 84 43", "stash Upgrade input: can buy"},
    {FN_CanUpgrade, "8B 89 90 03 00 00 85 C9 74 05 E9 3B 78 FF FF", "rack -> page can buy"},
    {scc::VA(0, 0x00D9D065), "3C 01 0F 85 B1 00 00 00 39 9E 24 01 00 00 75 12", "HUD glue: state 1 button"},
    {scc::VA(0, 0x00D9D11E), "39 9E 24 01 00 00 75 15 39 9E 28 01 00 00 75 0D", "HUD glue: state 2 button"},
    {FN_GetPecInventory, "E8 76 FF FF FF 85 C0 74 0B 8B 10 8B C8 FF 52 5C 85 C0 75 02 33 C0 C3", "P.E.C. inventory of controller"},
    {FN_FindWeaponUpgrade, "56 8B B1 9C 00 00 00 33 C0 85 F6 57 7E 23 8B 89 98 00 00 00 8B D1 0F B6 7A 01", "find weapon upgrade record"},
    {FN_RackApply, "83 3D 38 32 3A 01 00 75 21 8B 41 30 85 C0 74 1A 8B 4C 24 04 F6 81 74 05 00 00 04 74 0D 6A 01 FF B0 F0 05 00 00 E8 3B 51 DC FF",
     "stash rack: apply profile"},
    {FN_HasUpgrade, "FF 74 24 04 E8 4C E9 FF FF F7 D8 1B C0 F7 D8", "weapon has upgrade class"},
    {FN_SpawnUpgrade, "55 8B EC 8B 45 08 83 EC 0C 53 8B D9 8B 8B 94 0D", "spawn upgrade at index"},
    // buy: carried guns of the same type get the upgrade (inventory +0x48, two slots, pawn = user +0x5F0)
    {scc::VA(0, 0x0077C297), "8B 46 30 8B 80 F0 05 00 00 85 C0 74 48 8B 80 F4 11 00 00 33 C9 83 C0 48", "buy: carried guns"},
};

// ---------------------------------------------------------------------------------------------
// Config, removed list
// ---------------------------------------------------------------------------------------------
struct Config {
    bool enabled = true;
    int key = VK_DELETE;
    bool log = true;
};
Config g_cfg;
char g_dir[MAX_PATH];
char g_listPath[MAX_PATH];

struct Removed {
    BYTE wt, ut;
};
Removed g_removed[256];
volatile LONG g_nRemoved = 0;
CRITICAL_SECTION g_listLock;

void LoadConfig() {
    char ini[MAX_PATH], buf[64];
    snprintf(ini, sizeof(ini), "%s\\ConvictionAttachments.ini", g_dir);
    g_cfg.enabled = GetPrivateProfileIntA("Attachments", "Enabled", 1, ini) != 0;
    GetPrivateProfileStringA("Attachments", "ToggleKey", "Delete", buf, sizeof(buf), ini);
    g_cfg.key = ParseKey(buf);
    g_cfg.log = GetPrivateProfileIntA("Attachments", "Log", 1, ini) != 0;
}

// One "weaponType upgradeType" pair per line.
void LoadList() {
    EnterCriticalSection(&g_listLock);
    LONG n = 0;
    if (FILE* f = _fsopen(g_listPath, "r", _SH_DENYNO)) {
        char line[64];
        while (n < 256 && fgets(line, sizeof(line), f)) {
            unsigned a, b;
            if (sscanf(line, "%u %u", &a, &b) == 2 && a < 256 && b < 256) g_removed[n++] = {(BYTE)a, (BYTE)b};
        }
        fclose(f);
    }
    g_nRemoved = n;
    LeaveCriticalSection(&g_listLock);
}

void SaveList() {
    char tmp[MAX_PATH];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_listPath);
    FILE* f = _fsopen(tmp, "w", _SH_DENYWR);
    if (!f) {
        Log("Could not write %s", tmp);
        return;
    }
    fputs("# ConvictionAttachments: attachments taken off (weapon type, upgrade type). Delete a line to put it back.\n", f);
    for (LONG i = 0; i < g_nRemoved; ++i) fprintf(f, "%u %u\n", g_removed[i].wt, g_removed[i].ut);
    fclose(f);
    if (!MoveFileExA(tmp, g_listPath, MOVEFILE_REPLACE_EXISTING)) Log("Could not replace %s", g_listPath);
}

bool IsRemoved(BYTE wt, BYTE ut) {
    for (LONG i = 0; i < g_nRemoved; ++i)
        if (g_removed[i].wt == wt && g_removed[i].ut == ut) return true;
    return false;
}

// Flips the pair; returns true if it is removed now.
bool FlipRemoved(BYTE wt, BYTE ut) {
    EnterCriticalSection(&g_listLock);
    bool now;
    LONG i = 0;
    while (i < g_nRemoved && !(g_removed[i].wt == wt && g_removed[i].ut == ut)) ++i;
    if (i < g_nRemoved) {
        g_removed[i] = g_removed[g_nRemoved - 1];
        --g_nRemoved;
        now = false;
    } else {
        if (g_nRemoved < 256) g_removed[g_nRemoved++] = {wt, ut};
        now = true;
    }
    SaveList();
    LeaveCriticalSection(&g_listLock);
    return now;
}

inline DWORD& U32(BYTE* p, DWORD off) { return *reinterpret_cast<DWORD*>(p + off); }
inline BYTE* PTR(BYTE* p, DWORD off) { return reinterpret_cast<BYTE*>(U32(p, off)); }

bool Networked() {
    __try {
        return *reinterpret_cast<volatile DWORD*>(G_NetSession) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

bool Active() { return g_cfg.enabled && !Networked(); }

bool IsWeapon(BYTE* w) { return w && (U32(w, W_IsWeapon) & 4); }

BYTE UpgradeTypeOf(BYTE* cls) { return PTR(cls, CLS_Default)[UPG_Type]; }

using PtrFn = BYTE*(__fastcall*)(BYTE* self, void*);
using FindFn = BYTE*(__fastcall*)(BYTE* self, void*, int wt, int ut);
using QueryFn = int(__fastcall*)(BYTE* self, void*, int wt, int ut);
using BuildFn = void(__fastcall*)(BYTE* page, void*, BYTE* data);
using IntFn = int(__fastcall*)(BYTE* self, void*);
using ArgFn = int(__fastcall*)(BYTE* self, void*, void* a);
using DetachFn = void(__fastcall*)(BYTE* inst, void*, BYTE* weapon);
using DestroyFn = int(__fastcall*)(BYTE* level, void*, BYTE* actor, int a, int b);
using TickFn = void(__fastcall*)(BYTE* eng, void*, float dt);

// The weapon an armory page shows: its item, else the rack slot (as 0x77AA4F picks it).
BYTE* PageWeapon(BYTE* page) {
    BYTE* w = PTR(page, PG_Item);
    if (!w) {
        int sel = static_cast<int>(U32(page, PG_RackSel));
        BYTE* rack = PTR(page, PG_Rack);
        w = sel >= 0 && rack ? PTR(rack, sel * 0x48 + 4) : nullptr;
    }
    return IsWeapon(w) ? w : nullptr;
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------
void* g_nextQuery = nullptr;  // another mod's stub at 0x53F518, or null (the vtable call)

// Replaces "call [edx+0x88]" in ApplyProfileUpgrades: ecx = P.E.C. inventory, (weaponType, upgradeType).
int __fastcall Hook_LockQuery(BYTE* inv, void* edx, int wt, int ut) {
    int locked = g_nextQuery ? reinterpret_cast<QueryFn>(g_nextQuery)(inv, edx, wt, ut)
                             : reinterpret_cast<QueryFn>((*reinterpret_cast<DWORD**>(inv))[0x88 / 4])(inv, edx, wt, ut);
    static bool seen = false;
    if (!seen) {
        seen = true;
        Log("First lock query from ApplyProfileUpgrades (inventory %p, weapon type %d, upgrade type %d)", inv, wt, ut);
    }
    if (!locked && Active() && IsRemoved(static_cast<BYTE>(wt), static_cast<BYTE>(ut))) {
        static int lines = 0;
        if (lines < 40 && ++lines) Log("Weapon type %d upgrade type %d: taken off, not attached%s", wt, ut, lines == 40 ? " (no more of these lines)" : "");
        return 1;
    }
    return locked;
}

BYTE* volatile g_lastPage = nullptr;  // armory page whose HUD data was built last, and when
volatile DWORD g_lastPageAt = 0;
void* g_nextBuild1 = nullptr;
void* g_nextBuild2 = nullptr;

void FixHud(BYTE* page, BYTE* data) {
    g_lastPage = page;
    g_lastPageAt = GetTickCount();
    if (!Active()) return;
    __try {
        BYTE* w = PageWeapon(page);
        if (!w) return;
        int n = static_cast<int>(U32(w, W_SupportedCount));
        BYTE** cls = reinterpret_cast<BYTE**>(PTR(w, W_Supported));
        BYTE wt = w[W_Type];
        BYTE before[3] = {data[HUD_State], data[HUD_State + 1], data[HUD_State + 2]};
        for (int i = 0; i < n && i < 3; ++i)
            if (data[HUD_State + i] == 2 && IsRemoved(wt, UpgradeTypeOf(cls[i]))) data[HUD_State + i] = 1;
        static BYTE* seenPage = nullptr;
        static BYTE* seenWeapon = nullptr;
        if (page != seenPage || w != seenWeapon) {
            seenPage = page;
            seenWeapon = w;
            Log("Stash page %p, weapon %p (type %u, %d upgrade slot(s)): box states %u %u %u -> %u %u %u", page, w, wt, n,
                before[0], before[1], before[2], data[HUD_State], data[HUD_State + 1], data[HUD_State + 2]);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall Hook_Build1(BYTE* page, void* edx, BYTE* data) {
    reinterpret_cast<BuildFn>(g_nextBuild1)(page, edx, data);
    FixHud(page, data);
}
void __fastcall Hook_Build2(BYTE* page, void* edx, BYTE* data) {
    reinterpret_cast<BuildFn>(g_nextBuild2)(page, edx, data);
    FixHud(page, data);
}

// A toggle waiting for the engine tick: the page, its weapon, the class and its index.
struct Pending {
    BYTE* page;
    BYTE* weapon;
    BYTE* cls;
    int index;
    BYTE wt, ut;
    bool removed;
};
Pending g_pending[8];
volatile LONG g_nPending = 0;

// The selected box of the page, if it is an attachment the player bought: flips it and queues the
// actor change. Game thread.
bool ToggleSelected(BYTE* page, const char* how) {
    BYTE* w = PTR(page, PG_Item);
    if (!IsWeapon(w)) return false;
    int idx = static_cast<int>(U32(page, PG_Sel));
    int n = static_cast<int>(U32(w, W_SupportedCount));
    if (idx < 0 || idx >= n) return false;
    BYTE* cls = reinterpret_cast<BYTE**>(PTR(w, W_Supported))[idx];
    BYTE wt = w[W_Type], ut = UpgradeTypeOf(cls);
    BYTE* user = PTR(page, PG_User);
    BYTE* inv = user ? reinterpret_cast<PtrFn>(FN_GetPecInventory)(user, nullptr) : nullptr;
    BYTE* rec = inv ? reinterpret_cast<FindFn>(FN_FindWeaponUpgrade)(inv, nullptr, wt, ut) : nullptr;
    if (!rec || !(rec[REC_Flags] & 1)) return false;  // not bought: the game's own buy
    bool removed = FlipRemoved(wt, ut);
    Log("%s: weapon type %u upgrade type %u (box %d) %s", how, wt, ut, idx, removed ? "taken off" : "put back on");
    if (g_cfg.log && g_log) fflush(g_log);
    if (g_nPending < 8) g_pending[g_nPending++] = {page, w, cls, idx, wt, ut, removed};
    return true;
}

void* g_nextCanUpgrade = nullptr;

// The stash's "Upgrade" input: ecx = the rack object. 0 = nothing to buy (the input counts as handled).
int __fastcall Hook_CanUpgrade(BYTE* rack, void* edx) {
    static bool seen = false;
    if (!seen) {
        seen = true;
        Log("First Upgrade input at a stash (rack %p)", rack);
    }
    if (Active()) {
        __try {
            BYTE* page = PTR(rack, RACK_Page);
            if (page && ToggleSelected(page, "Upgrade input")) return 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log("Upgrade input: fault, left to the game");
        }
    }
    return reinterpret_cast<IntFn>(g_nextCanUpgrade)(rack, edx);
}

// Takes every instance of cls off the weapon, as ApplyProfileUpgrades does for a locked one.
int Detach(BYTE* w, BYTE* cls) {
    int done = 0;
    for (int k = 0; k < static_cast<int>(U32(w, W_UpgradeCount)); ++k) {
        BYTE** inst = reinterpret_cast<BYTE**>(PTR(w, W_Upgrades));  // re-read each pass, as the game does
        BYTE* u = inst[k];
        if (!u || PTR(u, UPG_Class) != cls) continue;
        reinterpret_cast<DetachFn>((*reinterpret_cast<DWORD**>(u))[0x6D0 / 4])(u, nullptr, w);
        BYTE* level = PTR(w, W_Level);
        reinterpret_cast<DestroyFn>((*reinterpret_cast<DWORD**>(level))[0x98 / 4])(level, nullptr, u, 0, 1);
        reinterpret_cast<BYTE**>(PTR(w, W_Upgrades))[k] = nullptr;
        ++done;
    }
    return done;
}

void ApplyPending(const Pending& p) {
    // The stash rack: the game's own refresh (ApplyProfileUpgrades with removeLocked = 1).
    __try {
        if (PTR(p.page, PG_Item) == p.weapon) reinterpret_cast<ArgFn>(FN_RackApply)(p.page, nullptr, p.weapon);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("Rack refresh faulted");
    }
    // The guns you carry of that type (as buying does for "on").
    __try {
        BYTE* user = PTR(p.page, PG_User);
        BYTE* pawn = user ? PTR(user, USER_Pawn) : nullptr;
        BYTE* inv = pawn ? PTR(pawn, P_Inventory) : nullptr;
        for (int s = 0; inv && s < 2; ++s) {
            BYTE* g = PTR(inv, INV_Weapons + 4 * s);
            if (!g || g == p.weapon || g[W_Type] != p.wt) continue;
            if (p.removed) {
                Log("  carried gun %p: %d instance(s) taken off", g, Detach(g, p.cls));
            } else if (!reinterpret_cast<ArgFn>(FN_HasUpgrade)(g, nullptr, p.cls)) {
                reinterpret_cast<ArgFn>(FN_SpawnUpgrade)(g, nullptr, reinterpret_cast<void*>(static_cast<INT_PTR>(p.index)));
                Log("  carried gun %p: put back on", g);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("Carried guns: fault");
    }
}

// HUD glue patches: weapon mode gets "Equip" (state 1) and "Unequip" (state 2) buttons.
struct CodePatch {
    DWORD va;
    BYTE orig[2], repl[2];
    bool on, bad;
};
CodePatch g_glue[2] = {{PATCH_SellJump, {0x75, 0x12}, {0x90, 0x90}, false, false},
                       {PATCH_NoButtonJump, {0x75, 0x15}, {0x90, 0x90}, false, false}};

void SetGlue(bool want) {
    for (CodePatch& p : g_glue) {
        if (p.on == want || p.bad) continue;
        const BYTE* from = want ? p.orig : p.repl;
        if (memcmp(reinterpret_cast<const void*>(p.va), from, 2) != 0 ||
            !scc::WriteCodeAtomic(p.va, want ? p.repl : p.orig, 2)) {
            p.bad = true;
            Log("HUD button patch %08lX: unexpected bytes or write failed, left alone", p.va);
            continue;
        }
        p.on = want;
    }
}

TickFn g_origTick = nullptr;
bool g_keyWas = false;
bool g_tickSeen = false;

void Tick() {
    bool active = Active();
    SetGlue(active);
    // ToggleKey while an armory page is up (its HUD data was built in the last half second).
    bool down = g_cfg.key && GameIsForeground() && (GetAsyncKeyState(g_cfg.key) & 0x8000);
    if (down && !g_keyWas && active) {
        BYTE* page = g_lastPage;
        DWORD age = GetTickCount() - g_lastPageAt;
        if (!page || age >= 500) Log("Toggle key: no stash page up (last one %lu ms ago)", page ? age : 0ul);
        if (page && age < 500) {
            __try {
                if (!ToggleSelected(page, "Toggle key")) Log("Toggle key: the selected box is not an attachment you bought");
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                Log("Toggle key: fault");
            }
        }
    }
    g_keyWas = down;
    LONG n = g_nPending;
    for (LONG i = 0; i < n; ++i) ApplyPending(g_pending[i]);
    g_nPending = 0;
}

void __fastcall Hook_Tick(BYTE* eng, void* edx, float dt) {
    if (!g_tickSeen) {
        g_tickSeen = true;
        Log("Engine tick running");
    }
    __try {
        Tick();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_origTick(eng, edx, dt);
}

bool Install() {
    int build = scc::GameBuild();
    Log("Game build: %s", scc::BuildName(build));
    if (build != scc::BUILD_UBI2015) {
        Log("Only the Ubisoft Connect build is mapped; nothing was changed");
        return false;
    }
    bool ok = true;
    for (const Sig& s : kSigs)
        if (!CheckBytes(s.va, s.hex)) {
            Log("Signature mismatch at %08lX (%s)", s.va, s.what);
            ok = false;
        }
    const DWORD* vt = reinterpret_cast<const DWORD*>(VT_GameEngine);
    DWORD tick = vt[SLOT_Tick / 4];
    if (tick != FN_Tick && tick >= 0x400000 && tick < 0x1600000) {
        Log("UGameEngine::Tick slot holds %08lX, expected %08lX", tick, FN_Tick);
        ok = false;
    }
    if (!ok) return false;

    static const BYTE kQuery[6] = {0xFF, 0x92, 0x88, 0x00, 0x00, 0x00};
    int r1 = scc::ChainCall6(reinterpret_cast<BYTE*>(SITE_LockQuery), kQuery, reinterpret_cast<void*>(&Hook_LockQuery), &g_nextQuery);
    int r2 = scc::ChainCall5(SITE_Build1, FN_BuildHud, reinterpret_cast<void*>(&Hook_Build1), &g_nextBuild1);
    int r3 = scc::ChainCall5(SITE_Build2, FN_BuildHud, reinterpret_cast<void*>(&Hook_Build2), &g_nextBuild2);
    int r4 = scc::ChainCall5(SITE_UpgradeInput, FN_CanUpgrade, reinterpret_cast<void*>(&Hook_CanUpgrade), &g_nextCanUpgrade);
    Log("Hooks: lock query %d, HUD data %d / %d, Upgrade input %d (1 = hooked)", r1, r2, r3, r4);
    if (r1 <= 0) {
        Log("Lock query site not hooked: nothing can be taken off");
        return false;
    }
    g_origTick = reinterpret_cast<TickFn>(tick);
    if (tick != FN_Tick) Log("UGameEngine::Tick already wrapped by another plugin (%08lX): chaining", tick);
    return scc::PatchSlot(VT_GameEngine, SLOT_Tick, reinterpret_cast<void*>(&Hook_Tick));
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    if (!IsGameProcess()) return TRUE;

    InitializeCriticalSection(&g_listLock);
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    snprintf(g_listPath, sizeof(g_listPath), "%s\\ConvictionAttachments.removed", g_dir);
    LoadConfig();
    if (g_cfg.log) g_log = OpenLog(g_dir, "ConvictionAttachments");
    g_pid = GetCurrentProcessId();
    LoadList();
    Log("ConvictionAttachments loaded: Enabled=%d ToggleKey=0x%X, %ld attachment(s) taken off", g_cfg.enabled, g_cfg.key,
        static_cast<long>(g_nRemoved));
    if (!Install()) return TRUE;
    Log("Hooks installed");
    return TRUE;
}

// Re-reads the INI and the removed list (Conviction.Sync calls it on the game thread). Returns 1.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;
    LoadConfig();
    LoadList();
    Log("Settings reloaded: Enabled=%d ToggleKey=0x%X, %ld attachment(s) taken off", g_cfg.enabled, g_cfg.key,
        static_cast<long>(g_nRemoved));
    return 1;
}
