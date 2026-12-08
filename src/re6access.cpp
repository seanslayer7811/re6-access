// RE6 Access: speaks Resident Evil 6 text through NVDA (SAPI fallback) and plays item sounds.
// Loaded as a dinput8.dll proxy next to BH6.exe. It never changes game input or game settings;
// it only reads the text, prompts and menus the game shows, and the items lying around the player.
#include <windows.h>
#include <psapi.h>
#include <cstdlib>
#include <intrin.h>
#include <sapi.h>
#include <mmsystem.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

#define VERSION "0.51"

static HMODULE self;
static std::wstring dllDir, dataDir;
static std::mutex lock;
static HANDLE wake;

// ---------- logging ----------
static std::mutex logLock;
static void Log(const std::string& line) {
    std::lock_guard<std::mutex> guard(logLock);
    HANDLE f = CreateFileW((dataDir + L"re6access.log").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    char stamp[32]; wsprintfA(stamp, "%010u ", (unsigned)GetTickCount());
    std::string s = stamp + line + "\r\n"; DWORD w; WriteFile(f, s.data(), (DWORD)s.size(), &w, nullptr); CloseHandle(f);
}
// Each game start begins a new log; the last two sessions are kept as re6access-previous.log and
// re6access-previous2.log, so a crash's log survives the restart after it.
static void RotateLogs() {
    std::wstring cur = dataDir + L"re6access.log", p1 = dataDir + L"re6access-previous.log", p2 = dataDir + L"re6access-previous2.log";
    MoveFileExW(p1.c_str(), p2.c_str(), MOVEFILE_REPLACE_EXISTING);
    MoveFileExW(cur.c_str(), p1.c_str(), MOVEFILE_REPLACE_EXISTING);
}
// A crash is logged with the code and the module and offset it happened in. No lock: the crash may be on a
// thread that holds logLock.
static void CrashLog(const char* text) {
    HANDLE f = CreateFileW((dataDir + L"re6access.log").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    char s[400]; wsprintfA(s, "%010u %s\r\n", (unsigned)GetTickCount(), text); DWORD w; WriteFile(f, s, lstrlenA(s), &w, nullptr); CloseHandle(f);
}
static LPTOP_LEVEL_EXCEPTION_FILTER previousFilter;
static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* e) {
    static volatile LONG once; if (InterlockedExchange(&once, 1)) return previousFilter ? previousFilter(e) : EXCEPTION_CONTINUE_SEARCH;
    void* at = e->ExceptionRecord->ExceptionAddress; HMODULE m = nullptr; char mod[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)at, &m) && m) {
        GetModuleFileNameA(m, mod, MAX_PATH); char* slash = strrchr(mod, '\\'); if (slash) memmove(mod, slash + 1, strlen(slash));
    }
    char s[400]; wsprintfA(s, "CRASH code=%08X at %08X (%s+%X) thread=%u", e->ExceptionRecord->ExceptionCode, (DWORD)at, mod, (DWORD)at - (DWORD)m, GetCurrentThreadId());
    CrashLog(s);
    if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->NumberParameters >= 2) {
        wsprintfA(s, "CRASH %s address %08X", e->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading", (DWORD)e->ExceptionRecord->ExceptionInformation[1]); CrashLog(s);
    }
    CONTEXT* c = e->ContextRecord;
    wsprintfA(s, "CRASH eax=%08X ebx=%08X ecx=%08X edx=%08X esi=%08X edi=%08X ebp=%08X esp=%08X", c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp); CrashLog(s);
    // Return addresses on the stack that fall inside this mod: the calls that led here.
    HMODULE selfMod = nullptr; GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)&CrashLog, &selfMod);
    MODULEINFO mi{}; std::string trail;
    if (selfMod && GetModuleInformation(GetCurrentProcess(), selfMod, &mi, sizeof mi)) {
        DWORD lo = (DWORD)mi.lpBaseOfDll, hi = lo + mi.SizeOfImage; int found = 0;
        for (DWORD* sp = (DWORD*)c->Esp; found < 12 && sp < (DWORD*)c->Esp + 2048; sp++) {
            if (IsBadReadPtr(sp, 4)) break;
            if (*sp >= lo && *sp < hi) { char b[16]; wsprintfA(b, " +%X", *sp - lo); trail += b; found++; }
        }
    }
    CrashLog(("CRASH mod return addresses:" + (trail.empty() ? std::string(" none") : trail)).c_str());
    return previousFilter ? previousFilter(e) : EXCEPTION_CONTINUE_SEARCH;
}
// sprintf_s and friends call this on a bad argument (a buffer too small) and then end the game with
// 0xC0000409. Logged instead, and the call returns an error and the game goes on.
static void __cdecl InvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    static volatile LONG count; if (InterlockedIncrement(&count) <= 20) CrashLog("CRASH avoided: bad argument to a C library call in the mod (string too long for its buffer)");
}
static void InstallCrashLogging() {
    LPTOP_LEVEL_EXCEPTION_FILTER prev = SetUnhandledExceptionFilter(CrashFilter);
    if (prev != CrashFilter) previousFilter = prev;
    _set_invalid_parameter_handler(InvalidParameter);
}
static std::wstring Wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0'); MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n); return w;
}

struct Vec3 { float x, y, z; };
static float Flat(const Vec3& a, const Vec3& b) { float x = a.x - b.x, z = a.z - b.z; return sqrtf(x * x + z * z); }
static float Dist(const Vec3& a, const Vec3& b) { float x = a.x - b.x, y = a.y - b.y, z = a.z - b.z; return sqrtf(x * x + y * y + z * z); }
static void* volatile goalUnit; // the game's objective HUD unit (uIdGoal): where the player and camera are read from

// ---------- text cleanup ----------
// GMD strings carry markup such as <COL RED> or <ICON 3>; speech wants plain words.
std::string CleanText(const std::string& in) {
    std::string out; bool tag = false;
    for (size_t i = 0; i < in.size(); i++) {
        char c = in[i];
        if (c == '<') { tag = true; continue; }
        if (tag) { if (c == '>') { tag = false; if (!out.empty() && out.back() != ' ') out += ' '; } continue; }
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c == ' ' && (out.empty() || out.back() == ' ')) continue;
        out += c;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}
// Subtitles start with the speaker's tag: "<CHAR 0>Dammit, it's locked." (0 Leon, 1 Helena, 12, 32 and so
// on for the others). They aren't read unless turned on: [Speech] Subtitles=1 in re6access.ini.
static std::atomic<bool> readSubtitles{ false };
static bool IsSubtitle(const std::string& text) {
    size_t i = 0; while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) i++;
    return !text.compare(i, 6, "<CHAR ");
}

// ---------- speech ----------
static std::wstring pendingSpeech;
static bool pendingInterrupt;
static bool Foreground() { DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid); return pid == GetCurrentProcessId(); }
static void Speak(const std::string& utf8, bool interrupt = true) {
    if (utf8.empty()) return;
    { std::lock_guard<std::mutex> guard(lock); if (interrupt || pendingSpeech.empty()) { pendingSpeech = Wide(utf8); pendingInterrupt = interrupt; } else { pendingSpeech += L", " + Wide(utf8); pendingInterrupt = pendingInterrupt || interrupt; } }
    SetEvent(wake);
}
// Speech speed, 10 to 100 with 50 as the screen reader's own speed: [Speech] Speed in re6access.ini. NVDA
// gets it through SSML (nvdaController_speakSsml, NVDA 2024.1 and later), as a prosody rate of twice the
// number in percent; the Windows voice through ISpVoice::SetRate, -8 to 10. At 50 NVDA gets plain text.
static std::atomic<int> speechSpeed{ 50 };
static std::wstring XmlEscape(const std::wstring& s) {
    std::wstring o; o.reserve(s.size());
    for (wchar_t c : s) { if (c == L'&') o += L"&amp;"; else if (c == L'<') o += L"&lt;"; else if (c == L'>') o += L"&gt;"; else if (c == L'"') o += L"&quot;"; else o += c; }
    return o;
}
static std::wstring SpeedSsml(const std::wstring& text, int speed) {
    return L"<speak><prosody rate=\"" + std::to_wstring(speed * 2) + L"%\">" + XmlEscape(text) + L"</prosody></speak>";
}
static DWORD WINAPI SpeechWorker(void*) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HMODULE nvda = LoadLibraryW((dllDir + L"nvdaControllerClient.dll").c_str());
    using SpeakFn = long(WINAPI*)(const wchar_t*); using VoidFn = long(WINAPI*)();
    using SsmlFn = long(WINAPI*)(const wchar_t*, int symbolLevel, int priority, unsigned char async); // -1 unchanged, 0 normal
    auto ssml = nvda ? (SsmlFn)GetProcAddress(nvda, "nvdaController_speakSsml") : nullptr;
    int sapiRate = 0;
    auto speak = nvda ? (SpeakFn)GetProcAddress(nvda, "nvdaController_speakText") : nullptr;
    auto cancel = nvda ? (VoidFn)GetProcAddress(nvda, "nvdaController_cancelSpeech") : nullptr;
    auto running = nvda ? (VoidFn)GetProcAddress(nvda, "nvdaController_testIfRunning") : nullptr;
    ISpVoice* voice = nullptr;
    CoCreateInstance(CLSID_SpVoice, nullptr, CLSCTX_ALL, IID_ISpVoice, (void**)&voice);
    Log(speak ? "NVDA client loaded" : "NVDA client missing, SAPI only");
    for (;;) {
        WaitForSingleObject(wake, INFINITE);
        std::wstring text; bool interrupt;
        { std::lock_guard<std::mutex> guard(lock); text.swap(pendingSpeech); interrupt = pendingInterrupt; }
        if (text.empty()) continue;
        { int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0, nullptr, nullptr); std::string u(n, '\0');
          WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), &u[0], n, nullptr, nullptr); Log(std::string("SPOKEN") + (interrupt ? "! " : " ") + u); }
        int speed = speechSpeed;
        if (speak && (!running || running() == 0)) {
            if (interrupt && cancel) cancel();
            if (speed != 50 && ssml && ssml(SpeedSsml(text, speed).c_str(), -1, 0, 1) == 0) continue; // an older NVDA refuses: plain text
            if (speak(text.c_str()) == 0) continue;
        }
        if (voice) {
            int rate = (speed - 50) / 5; rate = rate < -8 ? -8 : rate > 10 ? 10 : rate;
            if (rate != sapiRate) { voice->SetRate(rate); sapiRate = rate; }
            voice->Speak(text.c_str(), SPF_ASYNC | SPF_IS_NOT_XML | (interrupt ? SPF_PURGEBEFORESPEAK : 0), nullptr);
        }
    }
}

// ---------- text hooks ----------
// cGUIInstMessage / cGUIInstText setMessage (vtable +0x4C, 4 args) and setMessageEx (+0x50, 5 args).
struct HookSite { DWORD addr; int kind; const char* name; void* hook; void* trampoline; };
static const BYTE kPrologue[6] = { 0x83, 0xEC, 0x6C, 0x56, 0x8B, 0xF1 }; // sub esp,6Ch; push esi; mov esi,ecx

struct TextEvent { DWORD tick; void* inst; void* caller; int site; std::string text; };
static std::deque<TextEvent> events;
static std::atomic<DWORD> lastNavTick{ 0 };
static std::atomic<int> lastNavKey{ 0 };

static void CopyText(const char* text, std::string& out) {
    __try { for (int i = 0; i < 1024 && text[i]; i++) out += text[i]; } __except (EXCEPTION_EXECUTE_HANDLER) { out = "<bad pointer>"; }
}
static void Record(int site, void* inst, const char* text, void* caller) {
    if (!text) return;
    TextEvent e{ GetTickCount(), inst, caller, site, {} };
    CopyText(text, e.text);
    { std::lock_guard<std::mutex> guard(lock); if (events.size() < 4096) events.push_back(std::move(e)); }
}

using Set4 = void(__thiscall*)(void*, const char*, int, int, int);
using Set5 = void(__thiscall*)(void*, const char*, int, int, int, int);
static HookSite sites[4];
// 011B18F0 is a thin setText wrapper with no frame of its own; its caller's return address sits just above our args.
static void* OuterCaller(void* ret, const char** args) { return (DWORD)ret == 0x011B1908 ? ((void**)args)[4] : ret; }
#define DEF4(i) static void __fastcall Hook##i(void* t, void*, const char* s, int a, int b, int c) { Record(i, t, s, OuterCaller(_ReturnAddress(), &s)); ((Set4)sites[i].trampoline)(t, s, a, b, c); }
#define DEF5(i) static void __fastcall Hook##i(void* t, void*, const char* s, int a, int b, int c, int d) { Record(i, t, s, OuterCaller(_ReturnAddress(), &s)); ((Set5)sites[i].trampoline)(t, s, a, b, c, d); }
DEF4(0) DEF5(1) DEF4(2) DEF5(3)

static bool InstallHook(HookSite& h) {
    BYTE* target = (BYTE*)h.addr;
    if (memcmp(target, kPrologue, 6) != 0) return false;
    BYTE* tramp = (BYTE*)VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return false;
    memcpy(tramp, target, 6); tramp[6] = 0xE9; *(DWORD*)(tramp + 7) = (DWORD)(target + 6) - (DWORD)(tramp + 11);
    h.trampoline = tramp;
    DWORD old; VirtualProtect(target, 6, PAGE_EXECUTE_READWRITE, &old);
    target[0] = 0xE9; *(DWORD*)(target + 1) = (DWORD)h.hook - (DWORD)(target + 5); target[5] = 0x90;
    VirtualProtect(target, 6, old, &old); FlushInstructionCache(GetCurrentProcess(), target, 6);
    return true;
}

// ---------- quick time events ----------
// sActionButton::request (004E7DA0) creates every button prompt and QTE and returns its unit. a3 is the
// player slot, a6 packs kind (high byte) and action (low byte). Creating a unit doesn't put it on screen:
// each frame the unit's update (00CFF045) sets byte +5 while the prompt is live and accumulates live time
// in +5Ch. So the unit is watched and spoken the moment +5 turns on, which is when a timed press counts.
// The constructor (00CFEA00) may rewrite kind (+24h) and action (+2Ch), so those are read from the unit.
// Names in [QTE] in re6access.ini, keyed by the a6 code in hex (e.g. 0413=Mash A), override the button.
static const BYTE kRequestPrologue[2] = { 0x56, 0xE8 }; // push esi; call 004E7D20
static void* requestTramp;
static std::wstring iniPath;
struct QteEvent { DWORD tick, player, code, a4, a5, a7, owner, caller; BYTE* unit; };
static std::deque<QteEvent> qteEvents;
typedef void* (__thiscall* RequestFn)(void*, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD);
static HANDLE qteWake;
static void* __fastcall RequestHook(void* self, void*, DWORD a1, DWORD a2, DWORD a3, DWORD a4, DWORD a5, DWORD a6, DWORD a7, DWORD a8, DWORD a9, DWORD a10,
    DWORD a11, DWORD a12, DWORD a13, DWORD a14, DWORD a15, DWORD a16, DWORD a17, DWORD a18, DWORD a19, DWORD a20, DWORD a21) {
    void* unit = ((RequestFn)requestTramp)(self, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16, a17, a18, a19, a20, a21);
    { std::lock_guard<std::mutex> guard(lock); if (qteEvents.size() < 256) qteEvents.push_back({ GetTickCount(), a3, a6, a4, a5, a7, a1, (DWORD)_ReturnAddress(), (BYTE*)unit }); }
    SetEvent(qteWake);
    return unit;
}
static bool InstallRequestHook() {
    BYTE* target = (BYTE*)0x004E7DA0;
    if (memcmp(target, kRequestPrologue, 2) != 0) return false;
    DWORD callee = (DWORD)(target + 6) + *(DWORD*)(target + 2);
    if (callee != 0x004E7D20) return false;
    BYTE* tramp = (BYTE*)VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return false;
    tramp[0] = 0x56; tramp[1] = 0xE8; *(DWORD*)(tramp + 2) = callee - (DWORD)(tramp + 6);
    tramp[6] = 0xE9; *(DWORD*)(tramp + 7) = (DWORD)(target + 6) - (DWORD)(tramp + 11);
    requestTramp = tramp;
    DWORD old; VirtualProtect(target, 6, PAGE_EXECUTE_READWRITE, &old);
    target[0] = 0xE9; *(DWORD*)(target + 1) = (DWORD)RequestHook - (DWORD)(target + 5); target[5] = 0x90;
    VirtualProtect(target, 6, old, &old); FlushInstructionCache(GetCurrentProcess(), target, 6);
    return true;
}
// The low byte of the code is an action id. 00CFE850 remaps a few ids by control type (22h melee, 23h and
// 25h), then 0150F430 gives the button mask. Masks use the PlayStation 3 pad layout: Triangle 1000h, Circle
// 2000h, Cross 4000h, Square 8000h, L2 100h, R2 200h, L1 400h, R1 800h, and the left stick in the high
// word (up 10000h, right 20000h, down 40000h, left 80000h; F0000h is rotate). Checked against the
// Prologue: the wake-up mash (action 11h, 4000h) is A, and the spinning ring (action 1, 8000h) is X.
// The control type: the game asks 00553810 for the player's own (the session manager's 90h-byte record per
// slot at +118h, used while the slot's bit in +5A8h is set and +5B0h + 4*slot is 0, else 0), and only
// without a player falls back to the save slot's +64h.
static DWORD QteAction(DWORD action, int player = 0) {
    DWORD type = 0;
    __try {
        BYTE* mgr = *(BYTE**)0x017C549C; if (mgr) { DWORD slot = *(DWORD*)(mgr + 0x20); if (slot < 4) type = *(DWORD*)(mgr + 0x64 + slot * 0xFDD8); }
        BYTE* ses = *(BYTE**)0x017C5454;
        if (player >= 0 && ses) {
            type = 0;
            if (player < 8 && (*(DWORD*)(ses + 0x5A8) & (1u << player)) && *(DWORD*)(ses + 0x5B0 + player * 4) == 0) type = *(DWORD*)(ses + 0x118 + player * 0x90);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (action == 0x22) action = type == 1 ? 1 : 6;
    else if (action == 0x23) action = type == 1 ? 0x1C : 0x21;
    else if (action == 0x25) action = type == 1 ? 5 : 1;
    return action;
}
static DWORD QteMask(DWORD action, int player = 0) {
    action = QteAction(action, player);
    if (action >= 0x27) return 0;
    __try { return ((const DWORD*)0x0150F430)[action]; } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
// The icon the game draws for an action, from its byte table at 0150F4CC, read by the prompt's HUD unit at
// 004E6BB9: 40h-47h one button, 31h-36h two buttons together, 61h-64h mash the button, 11h and 12h rotate
// the stick, 13h shake it, 71h-74h push it one way, FFh none. So "Mash A" and "Press LB and RB together"
// are said where the sighted player sees those icons. The table's start is checked at load; on another
// build the words come from the mask alone.
static const BYTE kIconTableStart[23] = { 0xFF, 0x40, 0x46, 0x47, 0x41, 0x42, 0x43, 0x44, 0x45, 0x32, 0x33, 0x34, 0x31, 0x35, 0x36, 0x61, 0x64, 0x62, 0x63, 0x11, 0x12, 0x13, 0x39 };
static bool iconTableOk;
static bool CheckIconTable() { __try { return memcmp((const void*)0x0150F4CC, kIconTableStart, sizeof kIconTableStart) == 0; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
static int QteIcon(DWORD action, int player = 0) {
    if (!iconTableOk) return -1;
    action = QteAction(action, player);
    if (action >= 0x27) return -1;
    __try { return ((const BYTE*)0x0150F4CC)[action]; } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
// Button names follow the controller that is plugged in: the game sees every pad as an Xbox pad through
// XInput, but a PlayStation or Nintendo pad has other labels in the same places. ButtonNames in
// re6access.ini (auto, xbox, playstation, nintendo) overrides the detection.
enum PadStyle { PadXbox, PadPlayStation, PadNintendo };
static std::atomic<int> padStyle{ PadXbox };
static int forcedPadStyle = -1;
static int DetectPadStyle() {
    if (forcedPadStyle >= 0) return forcedPadStyle;
    UINT n = 0;
    if (GetRawInputDeviceList(nullptr, &n, sizeof(RAWINPUTDEVICELIST)) != 0 || !n) return PadXbox;
    std::vector<RAWINPUTDEVICELIST> list(n);
    n = GetRawInputDeviceList(list.data(), &n, sizeof(RAWINPUTDEVICELIST));
    if (n == (UINT)-1) return PadXbox;
    int style = PadXbox;
    for (UINT i = 0; i < n; i++) {
        if (list[i].dwType != RIM_TYPEHID) continue;
        RID_DEVICE_INFO info{}; info.cbSize = sizeof info; UINT size = sizeof info;
        if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICEINFO, &info, &size) == (UINT)-1) continue;
        if (info.hid.usUsagePage != 1 || (info.hid.usUsage != 4 && info.hid.usUsage != 5)) continue; // joystick or gamepad
        if (info.hid.dwVendorId == 0x054C) return PadPlayStation;
        if (info.hid.dwVendorId == 0x057E) style = PadNintendo;
    }
    return style;
}
// icon: the game's icon for the prompt (QteIcon), or -1 to go by the mask alone.
static std::string QteButtons(DWORD mask, int icon = -1) {
    switch (mask & 0xFFFF0000) {
    case 0xF0000: return "Rotate left stick";
    case 0xA0000: return "Shake left stick left and right";
    case 0x50000: return "Shake left stick up and down";
    case 0x10000: return "Left stick up";
    case 0x20000: return "Left stick right";
    case 0x40000: return "Left stick down";
    case 0x80000: return "Left stick left";
    }
    // Pad positions in the game's mask: bottom, right, left, top face buttons, then L1, R1, L2, R2.
    static const DWORD bits[8] = { 0x4000, 0x2000, 0x8000, 0x1000, 0x400, 0x800, 0x100, 0x200 };
    static const char* names[3][8] = {
        { "A", "B", "X", "Y", "LB", "RB", "LT", "RT" },
        { "Cross", "Circle", "Square", "Triangle", "L1", "R1", "L2", "R2" },
        { "B", "A", "Y", "X", "L", "R", "ZL", "ZR" }, // Nintendo labels sit in swapped places
    };
    int style = padStyle;
    std::string s; int n = 0;
    for (int i = 0; i < 8; i++) if (mask & bits[i]) { s += (s.empty() ? "" : " and ") + std::string(names[style][i]); n++; }
    if (s.empty()) return s;
    if (icon >= 0x60 && icon <= 0x6F) return "Mash " + s;
    return "Press " + s + (n > 1 ? " together" : "");
}

// ---------- tones ----------
// Stereo tones placed left or right: pan -1 is hard left, 0 centre, 1 hard right (constant-power pan).
// Each is built into one of a ring of buffers, since PlaySound reads the memory while it plays. PlaySound
// plays one sound at a time, so a minor sound (the item beep) is skipped for 0.4 s after a main one
// (the spinning-ring tone) rather than cutting it off.
static std::vector<BYTE> panRing[8]; static int panNext; static std::mutex soundLock; static DWORD lastMainSound;
// Volumes in percent, 0 to 200, from [Sounds] in re6access.ini: Volume for all the mod's sounds, Tones for
// these tones (the spinning ring, and the item beep when its sound file is missing).
static std::atomic<int> volAll{ 100 }, volTones{ 100 };
static void PlayPanned(float freq, int ms, float pan, float freq2 = 0, bool main = true) {
    std::lock_guard<std::mutex> guard(soundLock);
    DWORD now = GetTickCount();
    if (!main && (LONG)(now - lastMainSound) < 400) return;
    if (main) lastMainSound = now;
    float level = volAll * volTones / 10000.f; if (level <= 0) return;
    pan = pan < -1 ? -1 : pan > 1 ? 1 : pan;
    float angle = (pan + 1) * 3.14159265f / 4, gl = cosf(angle) * 1.25f * level, gr = sinf(angle) * 1.25f * level;
    const int rate = 22050, samples = rate * ms / 1000;
    std::vector<BYTE>& out = panRing[panNext++ % 8];
    out.assign(44 + samples * 4, 0);
    BYTE* w = out.data();
    auto put32 = [&](int at, DWORD v) { memcpy(w + at, &v, 4); };
    auto put16 = [&](int at, WORD v) { memcpy(w + at, &v, 2); };
    memcpy(w, "RIFF", 4); put32(4, (DWORD)out.size() - 8); memcpy(w + 8, "WAVEfmt ", 8);
    put32(16, 16); put16(20, 1); put16(22, 2); put32(24, rate); put32(28, rate * 4); put16(32, 4); put16(34, 16);
    memcpy(w + 36, "data", 4); put32(40, samples * 4);
    float phase = 0;
    for (int i = 0; i < samples; i++) {
        float env = i < 200 ? i / 200.f : i > samples - 400 ? (samples - i) / 400.f : 1.f;
        float f = freq2 && i > samples / 2 ? freq2 : freq;
        phase += 2 * 3.14159265f * f / rate;
        float v = sinf(phase) * 20000 * env;
        short l = (short)fmaxf(-32767, fminf(32767, v * gl)), r = (short)fmaxf(-32767, fminf(32767, v * gr));
        memcpy(w + 44 + i * 4, &l, 2); memcpy(w + 46 + i * 4, &r, 2);
    }
    PlaySoundW((LPCWSTR)out.data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}
static void PlayTone() { PlayPanned(1320, 70, 0); } // spinning ring: centre, it's about timing

// ---------- item sounds ----------
// WAV files in the re6access-sounds folder beside the game; a missing file falls back to a tone. Item
// Nearby has two files: "Item Nearby 2" is the close one (under 5 m). The files are decoded once at start
// (PCM 8 to 32 bit or 32-bit float, any rate, mono or more channels) to 16-bit stereo at 44.1 kHz. The
// silence before each sound is cut off so it lands on time, and each is brought to the same peak.
// [Sounds] in re6access.ini sets Volume=100 for all and a percent per sound (PickUp=60); Enabled=0 goes
// back to the tones. waveOut mixes several open devices, so sounds play over each other and over the tones.
enum Sfx { SfxItemNearby, SfxPickUp, SfxAmmoPickUp, SfxCount };
static const wchar_t* kSfxFiles[SfxCount][2] = {
    { L"Item Nearby.wav", L"Item Nearby 2.wav" }, { L"Pick Up.wav", nullptr }, { L"Ammo Pick Up.wav", nullptr },
};
static const wchar_t* kSfxKeys[SfxCount] = { L"ItemNearby", L"PickUp", L"AmmoPickUp" };
static std::vector<short> sfxData[SfxCount][2]; // interleaved stereo at 44.1 kHz, trimmed and levelled
static std::atomic<int> volEach[SfxCount] = { 100, 100, 100 }; // percent per sound, 0 to 200
static const int kSfxRate = 44100;
// Decodes a RIFF WAVE file into interleaved 16-bit stereo at 44.1 kHz, trimmed and brought to -6 dBFS peak.
// Chunks are walked by size, since the pack's files put JUNK before "fmt " and bext, cue and others after.
static bool DecodeWav(const std::vector<BYTE>& b, std::vector<short>& out) {
    out.clear();
    if (b.size() < 12 || memcmp(b.data(), "RIFF", 4) || memcmp(b.data() + 8, "WAVE", 4)) return false;
    int tag = 0, ch = 0, rate = 0, align = 0, bits = 0; size_t dataAt = 0, dataLen = 0;
    for (size_t p = 12; p + 8 <= b.size();) {
        DWORD sz; memcpy(&sz, b.data() + p + 4, 4);
        if (!memcmp(b.data() + p, "fmt ", 4) && sz >= 16 && p + 8 + 16 <= b.size()) {
            const BYTE* f = b.data() + p + 8;
            tag = f[0] | f[1] << 8; ch = f[2] | f[3] << 8; memcpy(&rate, f + 4, 4); align = f[12] | f[13] << 8; bits = f[14] | f[15] << 8;
            if (tag == 0xFFFE && sz >= 26 && p + 8 + 26 <= b.size()) tag = f[24] | f[25] << 8; // extensible: the sub-format
        } else if (!memcmp(b.data() + p, "data", 4)) { dataAt = p + 8; dataLen = (std::min)((size_t)sz, b.size() - dataAt); }
        p += 8 + (size_t)sz + (sz & 1);
    }
    bool pcm = tag == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32), flt = tag == 3 && bits == 32;
    if (!dataAt || (!pcm && !flt) || ch < 1 || ch > 8 || rate < 8000 || rate > 192000 || align != ch * bits / 8) return false;
    size_t frames = dataLen / align; if (!frames) return false;
    auto sample = [&](size_t i, int c) -> float {
        const BYTE* s = b.data() + dataAt + i * align + c * (bits / 8);
        if (flt) { float v; memcpy(&v, s, 4); return v == v ? v : 0; }
        switch (bits) {
        case 8: return (s[0] - 128) / 128.f;
        case 16: return (short)(s[0] | s[1] << 8) / 32768.f;
        case 24: return ((int)((DWORD)s[0] << 8 | (DWORD)s[1] << 16 | (DWORD)s[2] << 24) >> 8) / 8388608.f;
        default: { int v; memcpy(&v, s, 4); return v / 2147483648.f; }
        }
    };
    std::vector<float> st(frames * 2);
    float peak = 0;
    for (size_t i = 0; i < frames; i++) {
        float l = sample(i, 0), r = ch > 1 ? sample(i, 1) : l;
        st[i * 2] = l; st[i * 2 + 1] = r; peak = (std::max)(peak, (std::max)(fabsf(l), fabsf(r)));
    }
    if (peak <= 0) return false;
    // Trim: from 10 ms before the first sample above -40 dB of the peak, to the last one above -50 dB.
    size_t first = 0, last = frames - 1;
    while (first < frames && fabsf(st[first * 2]) < peak * 0.01f && fabsf(st[first * 2 + 1]) < peak * 0.01f) first++;
    while (last > first && fabsf(st[last * 2]) < peak * 0.003f && fabsf(st[last * 2 + 1]) < peak * 0.003f) last--;
    size_t lead = (size_t)rate / 100; first = first > lead ? first - lead : 0;
    // Resample (linear) to 44.1 kHz and level to -6 dBFS.
    double step = (double)rate / kSfxRate; size_t n = (size_t)((last - first + 1) / step);
    float gain = 0.5f / peak;
    out.resize(n * 2);
    for (size_t i = 0; i < n; i++) {
        double at = first + i * step; size_t k = (size_t)at; float t = (float)(at - k);
        size_t k2 = k + 1 <= last ? k + 1 : k;
        for (int c = 0; c < 2; c++) {
            float v = (st[k * 2 + c] * (1 - t) + st[k2 * 2 + c] * t) * gain;
            out[i * 2 + c] = (short)fmaxf(-32767, fminf(32767, v * 32767));
        }
    }
    return !out.empty();
}
static std::atomic<bool> sfxOn{ true };
static void LoadSounds(const std::wstring& dir, const std::wstring& ini) {
    sfxOn = GetPrivateProfileIntW(L"Sounds", L"Enabled", 1, ini.c_str()) != 0;
    auto percent = [&](const wchar_t* key) { int v = (int)GetPrivateProfileIntW(L"Sounds", key, 100, ini.c_str()); return v < 0 ? 0 : v > 200 ? 200 : v; };
    volAll = percent(L"Volume"); volTones = percent(L"Tones");
    int loaded = 0;
    for (int s = 0; s < SfxCount; s++) {
        volEach[s] = percent(kSfxKeys[s]);
        for (int v = 0; v < 2; v++) {
            if (!kSfxFiles[s][v]) continue;
            std::wstring path = dir + kSfxFiles[s][v];
            HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (f == INVALID_HANDLE_VALUE) continue;
            LARGE_INTEGER size{}; GetFileSizeEx(f, &size);
            std::vector<BYTE> b(size.QuadPart > 0 && size.QuadPart < 64 * 1024 * 1024 ? (size_t)size.QuadPart : 0);
            DWORD got = 0; bool read = !b.empty() && ReadFile(f, b.data(), (DWORD)b.size(), &got, nullptr) && got == b.size();
            CloseHandle(f);
            int len = WideCharToMultiByte(CP_UTF8, 0, kSfxFiles[s][v], -1, nullptr, 0, nullptr, nullptr);
            std::string name(len > 0 ? len - 1 : 0, '\0'); WideCharToMultiByte(CP_UTF8, 0, kSfxFiles[s][v], -1, &name[0], len, nullptr, nullptr);
            if (read && DecodeWav(b, sfxData[s][v])) { loaded++; char m[64]; sprintf_s(m, " %.2f s", sfxData[s][v].size() / 2.0 / kSfxRate); Log("SOUND loaded " + name + m); }
            else Log("SOUND could not read " + name);
        }
    }
    Log("SOUND " + std::to_string(loaded) + " sounds" + (sfxOn ? "" : ", turned off in re6access.ini"));
}
// A few waveOut devices opened on first use; a sound takes a free one, or the one that started longest ago.
struct SfxVoice { HWAVEOUT h; WAVEHDR hdr; std::vector<short> buf; DWORD started; };
static SfxVoice sfxVoices[6]; static std::mutex sfxLock; static unsigned sfxSeed = 12345;
// pan -1 left to 1 right (balance: the far side fades, centre is full on both); rate below 1 plays it lower,
// for "behind you". variant -1 picks at random between the two files.
static bool PlaySfx(int sfx, float pan = 0, float rate = 1, float volume = 1, int variant = -1) {
    if (!sfxOn || sfx < 0 || sfx >= SfxCount) return false;
    if (variant < 0) { sfxSeed = sfxSeed * 1103515245 + 12345; variant = !sfxData[sfx][1].empty() && (sfxSeed >> 16) & 1; }
    if (sfxData[sfx][variant].empty()) variant = 0;
    const std::vector<short>& src = sfxData[sfx][variant];
    if (src.empty()) return false;
    if (volAll <= 0 || volEach[sfx] <= 0) return true; // turned down to nothing: no tone instead either
    std::lock_guard<std::mutex> guard(sfxLock);
    SfxVoice* use = nullptr;
    for (auto& v : sfxVoices) if (!v.h || !(v.hdr.dwFlags & WHDR_PREPARED) || (v.hdr.dwFlags & WHDR_DONE)) { use = &v; break; }
    if (!use) { use = &sfxVoices[0]; for (auto& v : sfxVoices) if ((LONG)(v.started - use->started) < 0) use = &v; }
    if (!use->h) {
        WAVEFORMATEX wf{ WAVE_FORMAT_PCM, 2, kSfxRate, kSfxRate * 4, 4, 16, 0 };
        if (waveOutOpen(&use->h, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) { use->h = nullptr; return false; }
    }
    if (use->hdr.dwFlags & WHDR_PREPARED) { waveOutReset(use->h); waveOutUnprepareHeader(use->h, &use->hdr, sizeof use->hdr); }
    pan = pan < -1 ? -1 : pan > 1 ? 1 : pan;
    float v = volume * volAll / 100.f * volEach[sfx] / 100.f, gl = v * fminf(1, 1 - pan), gr = v * fminf(1, 1 + pan);
    rate = rate < 0.5f ? 0.5f : rate > 2 ? 2 : rate;
    size_t frames = src.size() / 2, n = (size_t)(frames / rate);
    use->buf.resize(n * 2);
    for (size_t i = 0; i < n; i++) {
        float at = i * rate; size_t k = (size_t)at; float t = at - k; size_t k2 = k + 1 < frames ? k + 1 : k;
        float l = src[k * 2] * (1 - t) + src[k2 * 2] * t, r = src[k * 2 + 1] * (1 - t) + src[k2 * 2 + 1] * t;
        use->buf[i * 2] = (short)fmaxf(-32767, fminf(32767, l * gl)); use->buf[i * 2 + 1] = (short)fmaxf(-32767, fminf(32767, r * gr));
    }
    use->hdr = WAVEHDR{}; use->hdr.lpData = (LPSTR)use->buf.data(); use->hdr.dwBufferLength = (DWORD)(use->buf.size() * 2);
    use->started = GetTickCount();
    if (waveOutPrepareHeader(use->h, &use->hdr, sizeof use->hdr) != MMSYSERR_NOERROR) return false;
    if (waveOutWrite(use->h, &use->hdr, sizeof use->hdr) != MMSYSERR_NOERROR) { waveOutUnprepareHeader(use->h, &use->hdr, sizeof use->hdr); return false; }
    if (sfx != SfxItemNearby) { std::lock_guard<std::mutex> g2(soundLock); lastMainSound = use->started; }
    return true;
}

// ---------- spinning QTE ----------
// Kinds 0Dh-0Fh are the ring with a turning needle. 00CFE8D0 marks some of 7 segments as targets (bits in
// +84h) and the kind sets one turn to 3, 2 or 1.5 seconds (+6Ch). 004E8E03 puts the needle at
// frac(+5Ch / +6Ch) * 100, and a press counts while it is inside a marked segment, whose bounds are the
// floats at 017B8D5C + 8*i (start) and 017B8D60 + 8*i (end). A tone plays as the needle enters a target.
struct Spin { float pos, period; DWORD targets; float lo[7], hi[7]; };
static bool ReadSpin(BYTE* u, Spin& s) {
    __try {
        float live = *(float*)(u + 0x5C); s.period = *(float*)(u + 0x6C); s.targets = *(DWORD*)(u + 0x84) & 0x7F;
        if (!(s.period > 0.05f && s.period < 30)) return false;
        float f = live / s.period; s.pos = (f - floorf(f)) * 100;
        for (int i = 0; i < 7; i++) { s.lo[i] = ((float*)0x017B8D5C)[i * 2]; s.hi[i] = ((float*)0x017B8D60)[i * 2]; }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// Called every few ms for a live spinning unit. Plays the tone a little before the needle reaches a target
// so the sound lands as it enters (speech is too slow for a 0.2 second window). Returns the segment cued.
static int SpinCue(BYTE* u, int lastCued) {
    Spin s;
    if (!ReadSpin(u, s) || !s.targets) return -1;
    const float leadMs = 40;
    float lead = leadMs / 1000 / s.period * 100;
    for (int i = 0; i < 7; i++) {
        if (!(s.targets & (1 << i))) continue;
        float lo = s.lo[i] - lead; bool inside = s.pos >= lo && s.pos <= s.hi[i];
        if (lo < 0 && s.pos >= lo + 100) inside = true; // window starts just before the needle wraps
        if (inside) { if (i != lastCued) PlayTone(); return i; }
    }
    return -1;
}

// ---------- prompts: what they belong to ----------
// Reads a unit's kind, action and live flag; false if the memory is gone.
static bool ReadUnit(BYTE* u, DWORD& kind, DWORD& action, bool& live) {
    __try { kind = *(DWORD*)(u + 0x24); action = *(DWORD*)(u + 0x2C); live = u[5] != 0; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// The class name of a game object, from its type (vtable +10h is "mov eax,DTI; ret", name at DTI +4).
static bool ObjectTypeName(BYTE* obj, char* out, int cap) {
    out[0] = 0;
    __try {
        BYTE* get = *(BYTE**)(*(DWORD*)obj + 0x10);
        if (get[0] != 0xB8 || get[5] != 0xC3) return false;
        const char* name = *(const char**)(*(DWORD*)(get + 1) + 4);
        int i = 0; for (; i < cap - 1 && name[i]; i++) out[i] = name[i]; out[i] = 0;
        return i > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; return false; }
}
// A spoken word for what a prompt belongs to, from its owner's class name (e.g. cSmEmDoorAutoAction is a
// door). Empty when the name says nothing useful; the class name is always logged so more can be added.
static std::string OwnerWord(const char* type) {
    static const struct { const char* part; const char* word; } words[] = {
        { "Door", "Door" }, { "Ladder", "Ladder" }, { "Item", "Item" }, { "Box", "Box" }, { "Window", "Window" },
        { "Lever", "Lever" }, { "Switch", "Switch" }, { "Button", "Switch" }, { "Valve", "Valve" }, { "Hatch", "Hatch" },
        { "Rope", "Rope" }, { "Fence", "Fence" }, { "Shutter", "Shutter" }, { "Elevator", "Elevator" }, { "Lift", "Lift" },
    };
    for (auto& w : words) if (strstr(type, w.part)) return w.word;
    return "";
}
// The class's parents, for a word when the class itself is only a number (DTI +10h is the parent).
static bool ParentTypeName(BYTE* obj, int level, char* out, int cap) {
    out[0] = 0;
    __try {
        BYTE* get = *(BYTE**)(*(DWORD*)obj + 0x10);
        if (get[0] != 0xB8 || get[5] != 0xC3) return false;
        BYTE* dti = *(BYTE**)(get + 1);
        for (int k = 0; k < level && dti; k++) dti = *(BYTE**)(dti + 0x10);
        if (!dti) return false;
        const char* name = *(const char**)(dti + 4);
        int i = 0; for (; i < cap - 1 && name[i]; i++) out[i] = name[i]; out[i] = 0;
        return i > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; return false; }
}
// Runs on its own thread every 5 ms: takes new units and speaks each one when it goes live, player slot 0 only.
// A prompt that keeps going live on a loop (the same code and owner three times in 20 s) is something
// the game cycles in the background, not a choice for the player, and is muted until it stops for 30 s.
// QTE rings, which legitimately repeat fast, are never muted.
static std::atomic<DWORD> pickupPromptAt{ 0 }; // the last moment an "Item, press X" prompt was live
static void ProcessQte() {
    struct Repeats { DWORD times[3] = {}; int n = 0; DWORD mutedUntil = 0; };
    static std::unordered_map<unsigned long long, Repeats> repeats;
    struct Watch { BYTE* unit; DWORD code, kind, action, created, liveSince, goneSince; bool spoken; std::string say; BYTE* owner; int cued = -1; };
    static std::vector<Watch> watches;
    static std::unordered_map<DWORD, DWORD> lastSaid;
    std::deque<QteEvent> batch;
    { std::lock_guard<std::mutex> guard(lock); batch.swap(qteEvents); }
    for (auto& q : batch) {
        DWORD kind = 0, action = q.code & 0xFF; bool live = false;
        if (q.unit) ReadUnit(q.unit, kind, action, live);
        DWORD mask = QteMask(action, (int)q.player); int icon = QteIcon(action, (int)q.player);
        // Melee prompts are requested every frame for every nearby enemy, so the same request is logged once
        // per 10 seconds.
        static std::unordered_map<unsigned long long, DWORD> qteLogged;
        unsigned long long qk = ((unsigned long long)q.player << 56) ^ ((unsigned long long)(q.code & 0xFFFF) << 32) ^ (DWORD)q.unit;
        DWORD qnow = GetTickCount(); auto ql = qteLogged.find(qk);
        bool logIt = ql == qteLogged.end() || (LONG)(qnow - ql->second) > 10000;
        if (logIt) { if (qteLogged.size() > 4096) qteLogged.clear(); qteLogged[qk] = qnow; }
        char line[200]; wsprintfA(line, "QTE player=%u code=%04X unit=%08X kind=%X action=%X mask=%X icon=%02X a4=%X a5=%X a7=%X owner=%08X caller=%08X",
            q.player, q.code, (DWORD)q.unit, kind, action, mask, icon & 0xFF, q.a4, q.a5, q.a7, q.owner, q.caller);
        if (logIt) Log(line);
        // 004E7EAC registers the area's interaction prompts (doors, ladders, pickups) for every slot when it
        // loads. They're watched like any other unit and only spoken when one goes live near the player.
        if (q.player != 0 || !q.unit) continue;
        wchar_t name[16]; wsprintfW(name, L"%04X", q.code & 0xFFFF);
        wchar_t phrase[128]{}; GetPrivateProfileStringW(L"QTE", name, L"", phrase, 128, iniPath.c_str());
        std::string say;
        if (phrase[0]) { int n = WideCharToMultiByte(CP_UTF8, 0, phrase, -1, nullptr, 0, nullptr, nullptr); say.resize(n - 1); WideCharToMultiByte(CP_UTF8, 0, phrase, -1, &say[0], n, nullptr, nullptr); }
        else { say = QteButtons(mask, icon); if (say.empty()) continue; } // no button: a prompt the game handles itself
        if (kind >= 0x0D && kind <= 0x0F) say = "Spinning ring. " + say + " at each tone";
        // Kind 2: the player's own ledge action, live at gallery edges (a drop) and at low walls (a climb).
        // Named, so a plain "Press A" isn't taken for the partner action beside it.
        if (kind == 2 && !phrase[0]) say = "Ledge, " + say + " to climb up or drop down";
        // Name what the prompt belongs to when its owner's class says (doors, ladders, items...). A partner
        // action (uSmCoopBox, uSmCoopDoor, uSmCoopJump and the like, by class or parent) is said as one.
        char type[64] = ""; std::string word; bool coop = false;
        if (q.owner && ObjectTypeName((BYTE*)q.owner, type, sizeof type)) {
            word = OwnerWord(type); coop = strstr(type, "Coop") != nullptr;
            // A numbered set model (uSm1078): try its parent classes, and log them so more words can be added.
            std::string chain;
            for (int lv = 1; lv <= 4; lv++) { char p[64]; if (!ParentTypeName((BYTE*)q.owner, lv, p, sizeof p)) break; chain += std::string(" < ") + p; if (word.empty()) word = OwnerWord(p); if (strstr(p, "Coop")) coop = true; if (strstr(p, "CoopJump")) word = "Partner boost"; }
            if (strstr(type, "CoopJump")) word = "Partner boost"; // uSmCoopJump: where one partner boosts the other up
            if (!chain.empty()) { static std::unordered_map<std::string, bool> logged; if (!logged[type]) { logged[type] = true; Log(std::string("QTE owner classes ") + type + chain); } }
            if (!word.empty() && !phrase[0]) say = word + ", " + say;
            if (coop && !phrase[0]) say = "Partner action. " + say;
            if (logIt) Log(std::string("QTE owner type ") + type + " for code " + std::to_string(q.code) + (coop ? " (partner action)" : ""));
        }
        // Units come from a pool, so a new request on the same address replaces the old watch.
        for (auto it = watches.begin(); it != watches.end();) { if (it->unit == q.unit) it = watches.erase(it); else ++it; }
        if (watches.size() >= 512) watches.erase(watches.begin());
        watches.push_back({ q.unit, q.code, kind, action, q.tick, 0, 0, false, say, (BYTE*)q.owner });
    }
    DWORD now = GetTickCount();
    for (auto it = watches.begin(); it != watches.end();) {
        DWORD kind, action; bool live;
        // Gone or reused for another prompt. Area prompts can wait a long time before the player comes near.
        bool drop = !ReadUnit(it->unit, kind, action, live) || kind != it->kind || action != it->action;
        if (!drop && live && kind >= 0x0D && kind <= 0x0F) {
            int cue = SpinCue(it->unit, it->cued);
            if (cue >= 0 && cue != it->cued) { char line[64]; wsprintfA(line, "QTE spin tone segment %d", cue); Log(line); }
            it->cued = cue;
        }
        if (!drop && live) {
            it->goneSince = 0;
            if (!it->liveSince) it->liveSince = now;
            // Pickups are code xx01, but the Cemetery Key's prompt was 0125: any "Item, press X" prompt counts.
            if ((it->code & 0xFF) == 1 || !it->say.compare(0, 4, "Item")) pickupPromptAt = now; // a pickup prompt is up: item names may be learned
            if (!it->spoken) {
                it->spoken = true;
                // A prompt that blinks off and on is one prompt; don't restart its speech within 1.5 s.
                DWORD& last = lastSaid[it->code ^ (DWORD)it->unit];
                bool ring = (it->kind >= 0x0D && it->kind <= 0x0F) || it->kind == 0x1D || it->kind == 0x22 || it->kind == 0x23;
                Repeats& r = repeats[((unsigned long long)it->code << 32) | (DWORD)it->owner];
                bool muted = false;
                if (!ring) {
                    if (r.mutedUntil && (LONG)(now - r.mutedUntil) < 0) { muted = true; r.mutedUntil = now + 30000; }
                    else {
                        r.mutedUntil = 0;
                        r.times[r.n % 3] = now; r.n++;
                        if (r.n >= 3 && (LONG)(now - r.times[r.n % 3]) < 20000) {
                            muted = true; r.mutedUntil = now + 30000;
                            char m[96]; wsprintfA(m, "QTE muted repeating prompt code=%04X owner=%08X", it->code, (DWORD)it->owner); Log(m);
                        }
                    }
                }
                if (!muted && (!last || now - last > 1500)) {
                    char line[96]; wsprintfA(line, "QTE live code=%04X after %u ms: ", it->code, now - it->created);
                    Log(line + it->say);
                    Speak(it->say, true);
                }
                last = now;
            }
        } else if (!drop && it->spoken) {
            if (!it->goneSince) it->goneSince = now;
            else if (now - it->goneSince > 1000) it->spoken = false, it->liveSince = 0; // may come back later, e.g. a door
        }
        if (drop) it = watches.erase(it); else ++it;
    }
}
static DWORD WINAPI QteWorker(void*) {
    timeBeginPeriod(1); // 5 ms waits instead of the default 15.6 ms tick, for the spinning ring
    for (;;) { WaitForSingleObject(qteWake, 3); ProcessQte(); }
}

// ---------- the player and the camera ----------
// The objective HUD unit is uIdGoal. Each frame 0099F3F0 rebuilds its marker list; hooking that builder
// gives us the unit, and through it the player (+20Ch) and viewport (+68h). The mod only reads them, for
// the item sounds: how far the nearest item is and which side it's on. Positions are world units (cm), Y up.
static void* builderTramp;
// Runs the original builder, then keeps the unit (ecx) and returns to the game. The builder takes no
// arguments and returns nothing.
static __declspec(naked) void BuilderThunk() {
    __asm {
        push ecx
        call dword ptr [builderTramp]
        pop ecx
        mov dword ptr [goalUnit], ecx
        ret
    }
}
static const BYTE kBuilderPrologue[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0 }; // push ebp; mov ebp,esp; and esp,-16
static bool InstallGoalHook() {
    BYTE* target = (BYTE*)0x0099F3F0;
    if (memcmp(target, kBuilderPrologue, 6) != 0) return false;
    BYTE* tramp = (BYTE*)VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return false;
    memcpy(tramp, target, 6); tramp[6] = 0xE9; *(DWORD*)(tramp + 7) = (DWORD)(target + 6) - (DWORD)(tramp + 11);
    builderTramp = tramp;
    DWORD old; VirtualProtect(target, 6, PAGE_EXECUTE_READWRITE, &old);
    target[0] = 0xE9; *(DWORD*)(target + 1) = (DWORD)BuilderThunk - (DWORD)(target + 5); target[5] = 0x90;
    VirtualProtect(target, 6, old, &old); FlushInstructionCache(GetCurrentProcess(), target, 6);
    return true;
}
struct GuideState {
    bool unit = false, player = false, view = false;
    Vec3 me{}; __declspec(align(16)) float V[16]{};
};
static bool ReadVec(const BYTE* p, Vec3& v) {
    Vec3 t = *(const Vec3*)p;
    bool ok = t.x == t.x && t.y == t.y && t.z == t.z && fabsf(t.x) < 1e7f && fabsf(t.y) < 1e7f && fabsf(t.z) < 1e7f;
    v = ok ? t : Vec3{ 0, 0, 0 };
    return ok;
}
// The player and viewport come from the HUD unit, but the game hides that HUD while aiming, in cutscenes
// and menus. The last ones seen are kept and used while the player object still has the same vtable.
static BYTE* lastPlayer; static DWORD lastPlayerVt; static int lastVp;
static bool ReadGuide(GuideState& g) {
    __try {
        BYTE* u = (BYTE*)goalUnit;
        BYTE* pl = nullptr; int vp = lastVp;
        if (u && *(DWORD*)u == 0x01591108) {
            g.unit = true;
            pl = *(BYTE**)(u + 0x20C); vp = *(int*)(u + 0x68);
            if (pl) { lastPlayer = pl; lastPlayerVt = *(DWORD*)pl; lastVp = vp; }
        } else if (lastPlayer && *(DWORD*)lastPlayer == lastPlayerVt) pl = lastPlayer;
        // Characters keep their position at +0F0h (see the distance code at 0099ED50).
        if (pl) g.player = ReadVec(pl + 0xF0, g.me);
        BYTE* vpm = *(BYTE**)0x0186423C;
        void* cam = (vp >= 0 && vp < 8 && vpm) ? *(void**)(vpm + 0x34 + vp * 0x190) : nullptr;
        if (cam) { // view matrix getter, vtable +48h (see 004FCA60), row vectors
            typedef void(__thiscall * GetMat)(void*, float*);
            ((GetMat)(*(void***)cam)[0x48 / 4])(cam, g.V);
            g.view = g.V[15] != 0;
            for (int i = 0; i < 16; i++) if (!(fabsf(g.V[i]) < 1e9f)) g.view = false; // NaN or garbage
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}
// Horizontal angle from the camera's facing to a point, in degrees; positive means to the right. The player
// is always in front of the third person camera, so the sign of their view depth tells which way is forward.
static bool AngleTo(const GuideState& g, const Vec3& to, float& deg) {
    if (!g.view) return false;
    const float* V = g.V;
    float dx = to.x - g.me.x, dy = to.y - g.me.y, dz = to.z - g.me.z;
    float cx = dx * V[0] + dy * V[4] + dz * V[8], cz = dx * V[2] + dy * V[6] + dz * V[10];
    float pz = g.me.x * V[2] + g.me.y * V[6] + g.me.z * V[10] + V[14];
    deg = atan2f(cx, pz >= 0 ? cz : -cz) * 57.2958f;
    return true;
}

// ---------- input observation (read only) ----------
// Keys and controller buttons are read only to time speech (a menu text that reappears right after a press
// is a navigation, not a loop) and to tell the picture menus when a direction was pressed. Input is never
// consumed or changed.
struct XState { DWORD packet; WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; };
static const char* NavName(int k) {
    switch (k) { case 1: return "up"; case 2: return "down"; case 3: return "left"; case 4: return "right"; case 5: return "confirm"; case 6: return "back"; case 7: return "tab"; default: return "other"; }
}
// Every press as one value, (tick << 8) | key, so a reader never pairs one press's tick with another's key.
static std::atomic<unsigned long long> navEvent{ 0 };
static std::atomic<bool> directionHeld{ false }; // an arrow, WASD, d-pad direction or the left stick is held
// pad: -1 keyboard, 0-3 controller slot.
static void Nav(int k, int pad) {
    navEvent = ((unsigned long long)GetTickCount() << 8) | (unsigned)k;
    lastNavTick = GetTickCount(); lastNavKey = k;
    Log(std::string("INPUT ") + NavName(k) + (pad < 0 ? " keyboard" : " pad" + std::to_string(pad)));
}
static DWORD WINAPI InputWorker(void*) {
    HMODULE xi = LoadLibraryW(L"xinput1_3.dll");
    using GetState = DWORD(WINAPI*)(DWORD, XState*);
    auto xget = xi ? (GetState)GetProcAddress(xi, "XInputGetState") : nullptr;
    struct { int vk; int nav; } keys[] = { {VK_UP,1},{VK_DOWN,2},{VK_LEFT,3},{VK_RIGHT,4},{'W',1},{'S',2},{'A',3},{'D',4},{VK_RETURN,5},{VK_SPACE,5},{VK_ESCAPE,6},{VK_BACK,6},{'Q',7},{'E',7},{VK_TAB,7} };
    bool down[32]{}; WORD lastButtons[4]{}; int lastStick[4]{}; DWORD nextProbe[4]{};
    for (;;) {
        Sleep(10);
        if (!Foreground()) continue;
        bool held = false;
        for (int i = 0; i < _countof(keys); i++) { bool d = (GetAsyncKeyState(keys[i].vk) & 0x8000) != 0; if (d && !down[i]) Nav(keys[i].nav, -1); down[i] = d; if (d && keys[i].nav <= 4) held = true; }
        if (!xget) { directionHeld = held; continue; }
        for (int pad = 0; pad < 4; pad++) {
            // Polling an empty slot is slow in XInput 1.3, so retry missing pads only every 10 seconds;
            // frequent probing can hitch the game, which also reads XInput.
            if (nextProbe[pad] && GetTickCount() < nextProbe[pad]) continue;
            XState s{};
            if (xget(pad, &s) != 0) { nextProbe[pad] = GetTickCount() + 10000; continue; }
            nextProbe[pad] = 0;
            WORD pressed = s.buttons & ~lastButtons[pad]; lastButtons[pad] = s.buttons;
            if (pressed & 0x0001) Nav(1, pad); if (pressed & 0x0002) Nav(2, pad); if (pressed & 0x0004) Nav(3, pad); if (pressed & 0x0008) Nav(4, pad);
            if (pressed & 0x1000) Nav(5, pad); if (pressed & 0x2000) Nav(6, pad); if (pressed & 0x0200) Nav(7, pad);
            int stick = s.ly > 20000 ? 1 : s.ly < -20000 ? 2 : s.lx < -20000 ? 3 : s.lx > 20000 ? 4 : 0;
            if (stick && stick != lastStick[pad]) Nav(stick, pad); lastStick[pad] = stick;
            if (stick || (s.buttons & 0x000F)) held = true;
        }
        directionHeld = held;
    }
}

// ---------- picture menus ----------
// Title, campaign, character and chapter select, extras and the item screens draw their entries as
// pictures, so the text hooks hear nothing there. Every one is a uId GUI unit; wrapping each class's
// per-frame move (vtable +20h) tells which screens are open. The cursor isn't at a known offset, so it is
// learned. After a single up/down/left/right press, every dword that stepped by exactly one is a
// candidate. A dword that keeps changing with no press nearby (a timer, an animation) is ruled out. The
// cursor is the one candidate that stepped on three presses, clearly ahead of the rest. It is dropped
// again if it stops stepping while another candidate does. Learned offsets are saved as [MenuCursor] in
// re6access.ini. [MenuNames] can name entries, e.g. uIdStartUp1a.0=Leon; otherwise an entry is "Item 2".
struct MenuClass { const char* name; DWORD vtable, getDti, move, size; };
static const MenuClass kMenus[] = {
#include "menu_table.inc"
};
static const int kMenuCount = _countof(kMenus);
static const DWORD kMenuMaxBytes = 0x2000;
static DWORD MenuBytes(int i) { DWORD s = kMenus[i].size & ~3u; return s < 8 ? 8 : s > kMenuMaxBytes ? kMenuMaxBytes : s; }
static void* menuOrig[kMenuCount];
static std::atomic<BYTE*> menuThis[kMenuCount];
static std::atomic<DWORD> menuSeen[kMenuCount];
// Game thread. When two instances of a class move, keep following the first until it stops for 100 ms.
static void __cdecl MenuSeen(int index, BYTE* self) {
    DWORD now = GetTickCount();
    if (menuThis[index] == self || (LONG)(now - menuSeen[index]) > 100) { menuThis[index] = self; menuSeen[index] = now; }
}
static bool MenuVtableMatches(int i) {
    __try { DWORD* vt = (DWORD*)kMenus[i].vtable; return vt[4] == kMenus[i].getDti && vt[8] == kMenus[i].move; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// One small stub per class: push this, push index, call MenuSeen, restore ecx, continue in the original.
static int InstallMenuHooks() {
    BYTE* code = (BYTE*)VirtualAlloc(nullptr, kMenuCount * 24, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!code) return 0;
    int ok = 0;
    for (int i = 0; i < kMenuCount; i++) {
        if (!MenuVtableMatches(i)) continue; // not this game build
        DWORD* vt = (DWORD*)kMenus[i].vtable;
        menuOrig[i] = (void*)vt[8];
        BYTE* s = code + i * 24;
        s[0] = 0x51; s[1] = 0x51;                                        // push ecx; push ecx
        s[2] = 0x68; *(DWORD*)(s + 3) = i;                               // push i
        s[7] = 0xE8; *(DWORD*)(s + 8) = (DWORD)MenuSeen - (DWORD)(s + 12); // call MenuSeen
        s[12] = 0x83; s[13] = 0xC4; s[14] = 0x08;                        // add esp,8
        s[15] = 0x59;                                                    // pop ecx
        s[16] = 0xFF; s[17] = 0x25; *(DWORD*)(s + 18) = (DWORD)&menuOrig[i]; // jmp [menuOrig+i]
        DWORD old;
        if (!VirtualProtect(vt + 8, 4, PAGE_READWRITE, &old)) continue;
        vt[8] = (DWORD)s; VirtualProtect(vt + 8, 4, old, &old);
        ok++;
    }
    DWORD old; VirtualProtect(code, kMenuCount * 24, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), code, kMenuCount * 24);
    return ok;
}
static bool CopyUnit(BYTE* unit, BYTE* out, DWORD bytes) {
    __try { memcpy(out, unit, bytes); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// Gameplay HUD units also run while the stick moves the player, and their counters (ammo, timers) can step
// by one right after a stick push. Only real menus, and the item screens, learn a cursor.
static bool Learnable(int i) {
    static const char* hud[] = { "uIdWpSlot", "uIdItemGet", "uIdDropItem", "uIdArmSelectorHunt", "uIdNetMsg00", "uIdSignIn00", "uIdTelop00", "uIdCredit00", "uIdSearchMap" };
    for (const char* h : hud) if (!strncmp(kMenus[i].name, h, strlen(h))) return false;
    return true;
}
struct MenuSnap { DWORD tick; std::vector<BYTE> data; };
struct MenuState {
    BYTE* unit = nullptr; bool active = false; DWORD opened = 0; bool announced = false;
    std::deque<MenuSnap> history;                // the last ~150 ms of pictures
    std::vector<int> score; std::vector<BYTE> noise;
    std::vector<std::pair<int, DWORD>> maybeNoise; // changes seen while quiet, judged 150 ms later
    DWORD press = 0; std::vector<BYTE> baseline; bool scored = false;
    int cursor = -1, misses = 0, spoken = -1, candidate = -1; DWORD candidateSince = 0;
    int spokenChoice = -1; // options screens: the value last said for the entry under the cursor
};
static MenuState menus[kMenuCount];
// The start-up menus (uIdStartUp*) share one list base: the cursor at +48h, the entry count at +4Ch and
// a "can be chosen" bit per entry at +50h (00A064E7 moves the cursor with 00971BA0(cursor, count); confirm
// at 00A0652F refuses an entry whose bit is clear, which is how locked chapters stay closed).
static bool StartUpMenu(int i) { return !strncmp(kMenus[i].name, "uIdStartUp", 10); }
// The options screens (uIdOption10 to 19) use the same list base: each moves the cursor at +48h with
// 00971BA0(cursor, count at +4Ch) and changes the entry's setting with 009720F0(&value, choices). The value
// of entry i is at +160h + 4i and its number of choices one array on, +160h + 4 * count + 4i. The game draws
// names and values as pictures; its help line for the entry ("Adjust screen brightness.") comes through the
// text hooks, so the mod adds "choice 2 of 5".
static bool OptionMenu(int i) { return !strncmp(kMenus[i].name, "uIdOption", 9); }
static bool ListMenu(int i) { return StartUpMenu(i) || OptionMenu(i); }
// The setting of an entry on an options screen and how many choices it has; false if they don't look right.
static bool OptionChoice(int i, int entry, const int* words, int count, int& value, int& choices) {
    if (!OptionMenu(i) || count <= 0x50 / 4) return false;
    int n = words[0x4C / 4];
    if (n < 1 || n > 32 || entry < 0 || entry >= n) return false;
    int vi = 0x160 / 4 + entry, ci = 0x160 / 4 + n + entry;
    if (ci >= count) return false;
    value = words[vi]; choices = words[ci];
    return choices >= 2 && choices <= 101 && value >= 0 && value < choices;
}
// Names the game draws as pictures, in screen order. [MenuNames] in re6access.ini overrides any of them.
static const char* BuiltInEntry(int i, int value) {
    struct Named { const char* menu; const char* names[8]; };
    static const Named table[] = {
        // Campaign select ("Select a campaign."), the order the game lists them.
        { "uIdStartUp1c", { "Leon campaign", "Chris campaign", "Jake campaign", "Ada campaign" } },
    };
    for (auto& t : table) if (!strcmp(kMenus[i].name, t.menu) && value < 8 && t.names[value]) return t.names[value];
    return nullptr;
}
// Character select is uIdStartUp1b: its confirm (00A07737) stores cursor + 005516E0(-1) as the character
// ([017C5454]+5A4h). 005516E0 gives the campaign's first character: 0 while [017C5454]+ACh is set, else 2,
// 4 or 6 for campaign 1 (Chris), 2 (Jake) or 3 (Ada) at [[017C549C]+20h * 3CE4h + 41290h], and 0 for Leon.
// The characters go two by two in that order. -1 when the game state can't be read.
static int CampaignFirstCharacter() {
    __try {
        BYTE* sys = *(BYTE**)0x017C5454; if (!sys) return -1;
        if (*(DWORD*)(sys + 0xAC)) return 0;
        BYTE* m = *(BYTE**)0x017C549C; if (!m) return -1;
        int c = *(int*)(m + 0x41290 + *(int*)(m + 0x20) * 0x3CE4);
        return c == 1 ? 2 : c == 2 ? 4 : c == 3 ? 6 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
static const char* kCharacters[8] = { "Leon", "Helena", "Chris", "Piers", "Jake", "Sherry", "Ada", "Agent" };
static std::string MenuEntryName(int i, int value) {
    wchar_t key[64], name[128]{};
    wsprintfW(key, L"%S.%d", kMenus[i].name, value);
    GetPrivateProfileStringW(L"MenuNames", key, L"", name, 128, iniPath.c_str());
    if (name[0]) { int n = WideCharToMultiByte(CP_UTF8, 0, name, -1, nullptr, 0, nullptr, nullptr); std::string s(n - 1, '\0'); WideCharToMultiByte(CP_UTF8, 0, name, -1, &s[0], n, nullptr, nullptr); return s; }
    if (const char* b = BuiltInEntry(i, value)) return b;
    if (!strcmp(kMenus[i].name, "uIdStartUp1b")) { int f = CampaignFirstCharacter(); if (f >= 0 && f + value < 8 && value >= 0) return kCharacters[f + value]; }
    // Chapter select (uIdStartUp1d) lists the campaign's chapters in order.
    if (!strcmp(kMenus[i].name, "uIdStartUp1d")) return "Chapter " + std::to_string(value + 1);
    return "Item " + std::to_string(value + 1);
}
// Adds "2 of 5" and "locked" on start-up menus, from the list base. words: the unit's dwords.
static std::string MenuEntryText(int i, int value, const int* words, int count) {
    std::string s = MenuEntryName(i, value);
    if (!ListMenu(i) || count <= 0x50 / 4) return s;
    if (OptionMenu(i)) { // "Item 2 of 6, choice 3 of 5"
        int n = words[0x4C / 4], v, c;
        if (n > 1 && n <= 32 && value < n) s += " of " + std::to_string(n);
        if (OptionChoice(i, value, words, count, v, c)) s += ", choice " + std::to_string(v + 1) + " of " + std::to_string(c);
        return s;
    }
    int n = words[0x4C / 4]; DWORD enabled = (DWORD)words[0x50 / 4];
    if (n > 1 && n <= 32 && value < n) {
        bool numbered = !s.compare(0, 5, "Item ") || !s.compare(0, 8, "Chapter ");
        s += numbered ? " of " + std::to_string(n) : ", " + std::to_string(value + 1) + " of " + std::to_string(n);
    }
    if (n > 0 && n <= 32 && enabled && !(enabled & (1u << value))) s += ", locked";
    return s;
}
static void SaveMenuCursor(int i, int offset) {
    wchar_t key[48], val[16]; wsprintfW(key, L"%S", kMenus[i].name); wsprintfW(val, L"%d", offset);
    WritePrivateProfileStringW(L"MenuCursor", key, offset >= 0 ? val : nullptr, iniPath.c_str());
}
static void LoadMenuCursors() {
    for (int i = 0; i < kMenuCount; i++) {
        wchar_t key[48]; wsprintfW(key, L"%S", kMenus[i].name);
        int v = GetPrivateProfileIntW(L"MenuCursor", key, -1, iniPath.c_str());
        if (v >= 4 && (DWORD)v < MenuBytes(i) && v % 4 == 0) menus[i].cursor = v;
        else if (ListMenu(i) && MenuBytes(i) > 0x50) menus[i].cursor = 0x48; // known list base, no learning
    }
}
// Event worker, every loop. lastPress/lastKey: the latest navigation press (keys 1-4 are directions);
// held: a direction is being held right now (the game repeats moves while it is). Returns entry text.
static std::string UpdateMenus(DWORD now, DWORD lastPress, int lastKey, bool held) {
    bool directionPress = lastKey >= 1 && lastKey <= 4;
    bool recent = lastPress && (LONG)(now - lastPress) < 800;
    bool quiet = !held && (!lastPress || (LONG)(now - lastPress) > 400);
    std::string say;
    for (int i = 0; i < kMenuCount; i++) {
        MenuState& m = menus[i];
        BYTE* unit = menuThis[i];
        bool active = unit && (LONG)(now - menuSeen[i]) < 200;
        DWORD bytes = MenuBytes(i);
        MenuSnap snap{ now, std::vector<BYTE>(bytes) };
        // A closed screen's unit is destroyed (its vtable reset) or its memory reused: stop at once.
        if (active && (!CopyUnit(unit, snap.data.data(), bytes) || *(DWORD*)snap.data.data() != kMenus[i].vtable)) active = false;
        if (!active) { if (m.active) { m.active = false; m.history.clear(); m.press = 0; } continue; }
        if (!m.active || unit != m.unit) {
            m.active = true; m.unit = unit; m.opened = now; m.announced = false; m.spoken = -1; m.candidate = -1;
            m.history.clear(); m.maybeNoise.clear(); m.press = 0;
            if (m.score.size() != bytes / 4) { m.score.assign(bytes / 4, 0); m.noise.assign(bytes / 4, 0); }
            char line[96]; wsprintfA(line, "MENU open %s unit=%08X cursor=%X", kMenus[i].name, (DWORD)unit, m.cursor); Log(line);
        }
        const int* cur = (const int*)snap.data.data();
        int words = (int)(bytes / 4);
        if (!m.history.empty()) {
            const int* prev = (const int*)m.history.back().data.data();
            if (quiet) for (int k = 1; k < words; k++) if (prev[k] != cur[k] && m.maybeNoise.size() < 4096) m.maybeNoise.push_back({ k, now });
        }
        // The game can apply a press before the input thread records it, so a change only counts as noise
        // if no press came within 150 ms after it; three such changes rule the dword out.
        for (auto it = m.maybeNoise.begin(); it != m.maybeNoise.end();) {
            if ((LONG)(now - it->second) < 150) { ++it; continue; }
            bool nearPress = lastPress && (LONG)(lastPress - it->second) > -400 && (LONG)(lastPress - it->second) < 150;
            if (!nearPress && !held && m.noise[it->first] < 255) m.noise[it->first]++;
            it = m.maybeNoise.erase(it);
        }
        // A new single direction press: remember the picture from just before it (30 ms back).
        if (directionPress && lastPress != m.press && (LONG)(now - lastPress) < 100) {
            m.press = lastPress; m.scored = false; m.baseline.clear();
            for (auto& h : m.history) if ((LONG)(h.tick - (lastPress - 30)) <= 0) m.baseline = h.data;
        }
        if (m.press && !m.scored && m.baseline.size() == bytes && (LONG)(now - m.press) >= 60 && (LONG)(now - m.press) <= 600) {
            const int* base = (const int*)m.baseline.data();
            std::vector<int> stepped;
            for (int k = 1; k < words; k++) { int d = cur[k] - base[k]; if ((d == 1 || d == -1) && base[k] >= 0 && base[k] < 256 && cur[k] >= 0 && cur[k] < 256 && m.noise[k] < 3) stepped.push_back(k); }
            if (!stepped.empty()) {
                m.scored = true;
                if (m.cursor >= 0) {
                    bool hit = std::find(stepped.begin(), stepped.end(), m.cursor / 4) != stepped.end();
                    if (hit) m.misses = 0;
                    else if (!ListMenu(i) && ++m.misses >= 3) { char line[96]; wsprintfA(line, "MENU dropped cursor of %s at +%X", kMenus[i].name, m.cursor); Log(line); m.score[m.cursor / 4] = 0; m.cursor = -1; m.misses = 0; SaveMenuCursor(i, -1); }
                }
                if (m.cursor < 0 && Learnable(i)) {
                    for (int k : stepped) m.score[k]++;
                    int best = -1, second = 0;
                    for (int k = 1; k < words; k++) if (m.noise[k] < 3) { if (best < 0 || m.score[k] > m.score[best]) { if (best >= 0) second = m.score[best]; best = k; } else if (m.score[k] > second) second = m.score[k]; }
                    if (best >= 0 && m.score[best] >= 3 && m.score[best] > second) {
                        m.cursor = best * 4; m.misses = 0; SaveMenuCursor(i, m.cursor);
                        char line[96]; wsprintfA(line, "MENU learned cursor of %s at +%X", kMenus[i].name, m.cursor); Log(line);
                    }
                }
            }
        }
        if ((LONG)(now - m.press) > 600) m.press = 0;
        // Speak the entry when it changes after a press or while a direction is held, once the value has
        // held still for 60 ms; and once when the screen opens.
        if (m.cursor >= 0 && (DWORD)m.cursor < bytes) {
            int v = cur[m.cursor / 4];
            if (v >= 0 && v < 256) {
                if (v != m.candidate) { m.candidate = v; m.candidateSince = now; }
                bool steady = (LONG)(now - m.candidateSince) >= 60;
                bool wanted = (!m.announced && (LONG)(now - m.opened) >= 250) || ((recent || held) && v != m.spoken);
                int choice, choices; bool hasChoice = OptionChoice(i, v, cur, words, choice, choices);
                if (steady && wanted && (v != m.spoken || !m.announced)) {
                    std::string e = MenuEntryText(i, v, cur, words); say += (say.empty() ? "" : ", ") + e;
                    char line[96]; wsprintfA(line, "MENU %s entry %d: ", kMenus[i].name, v); Log(line + e);
                    m.spoken = v; m.announced = true; m.spokenChoice = hasChoice ? choice : -1;
                } else if (hasChoice && v == m.spoken && m.announced && choice != m.spokenChoice) {
                    // Left or right changed the setting on an options screen.
                    std::string e = "choice " + std::to_string(choice + 1) + " of " + std::to_string(choices);
                    say += (say.empty() ? "" : ", ") + e;
                    char line[96]; wsprintfA(line, "MENU %s entry %d set to ", kMenus[i].name, v); Log(line + e);
                    m.spokenChoice = choice;
                }
            }
        }
        m.history.push_back(std::move(snap));
        while (m.history.size() > 10) m.history.pop_front();
    }
    return say;
}

// ---------- items on the ground ----------
// Items are uItem units (DTI 017DC670) in the unit manager's lines [018645F4]: 64 move lines from +34h,
// 18h bytes each, the first unit at line +0Ch and the next at unit +18h. A unit is live while (+10h & 7) is
// 1 or 2. Every model stands at +0F0h. Picked-up items leave the lines.
static bool ReadDword(const void* p, DWORD& out) { __try { out = *(const DWORD*)p; return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
static bool ReadOwnerPos(BYTE* owner, int offset, Vec3& v) {
    __try { v = *(Vec3*)(owner + offset); return v.x == v.x && v.y == v.y && v.z == v.z && fabsf(v.x) < 1e7f && fabsf(v.y) < 1e7f && fabsf(v.z) < 1e7f && (v.x != 0 || v.z != 0); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// A unit's type: vtable +10h is "mov eax,DTI; ret". DTI +10h is the parent type.
static DWORD UnitDti(BYTE* unit) {
    __try {
        BYTE* get = *(BYTE**)(*(DWORD*)unit + 0x10);
        if (get[0] != 0xB8 || get[5] != 0xC3) return 0; // mov eax,imm32; ret
        return *(DWORD*)(get + 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
static const DWORD kItemDti = 0x017DC670, kGunDti = 0x017F9960; // uItem; uWeapon (registered under uItem at 014A5900)
static std::unordered_map<DWORD, bool> itemVtables; // event worker only
static bool DtiDescends(DWORD dti, DWORD ancestor) {
    __try { for (int depth = 0; dti && depth < 24; depth++, dti = *(DWORD*)(dti + 0x10)) if (dti == ancestor) return true; return false; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// Every live item on the stage: unit, position and item id. The id is the word at +2FB6h: the item's
// CreateInfo sits at +2F30h (uItem's property list, 00A370E0), with mItemId at +86h and mItemNum at +88h.
struct GroundItem { BYTE* unit; Vec3 pos; int id, num; };
static std::vector<GroundItem> ScanItems() {
    std::vector<GroundItem> out;
    DWORD mgr = 0, lines = 0;
    if (!ReadDword((void*)0x018645F4, mgr) || !mgr) return out;
    if (!ReadDword((void*)(mgr + 0x634), lines) || lines > 64) lines = 64;
    for (int line = 0; line < (int)lines; line++) {
        DWORD first = 0; if (!ReadDword((void*)(mgr + 0x34 + line * 0x18 + 0xC), first)) break;
        BYTE* u = (BYTE*)first;
        for (int guard = 0; u && guard < 2000; guard++) {
            DWORD vt = 0, nextp = 0;
            if (!ReadDword(u, vt) || !ReadDword(u + 0x18, nextp)) break;
            auto it = itemVtables.find(vt);
            if (it == itemVtables.end()) {
                // Guns are uItems too (the player's own are units right beside them), so they're left out.
                DWORD dti = UnitDti(u);
                it = itemVtables.emplace(vt, dti && DtiDescends(dti, kItemDti) && !DtiDescends(dti, kGunDti)).first;
            }
            DWORD state = 0, idw = 0;
            if (it->second && ReadDword(u + 0x10, state) && ((state & 7) == 1 || (state & 7) == 2)) {
                Vec3 p;
                if (ReadOwnerPos(u, 0xF0, p) && ReadDword(u + 0x2FB6, idw)) out.push_back({ u, p, (int)(idw & 0xFFFF), (int)(idw >> 16) }); // id, then mItemNum
            }
            u = (BYTE*)nextp;
        }
        if (out.size() > 1000) break;
    }
    return out;
}
// Item names, learned: when an item within 3 m of the player vanishes while a pickup prompt was up and the
// game then shows a short line of text within 1.5 s (the pickup message, "9mm Ammo", "Herb (Green)"), that
// text is the item's name. Names are kept in [ItemNames] in re6access.ini, keyed by item id, so they build
// up as the player plays. They choose between the pickup sound and the ammo pickup sound. Event worker only.
static std::unordered_map<int, std::string> itemNames;
static int pickedId = -1; static DWORD pickedAt;
static std::string ItemName(int id) { auto it = itemNames.find(id); return it == itemNames.end() ? "" : it->second; }
static void LoadItemNames() {
    std::vector<wchar_t> buf(32768);
    DWORD n = GetPrivateProfileSectionW(L"ItemNames", buf.data(), (DWORD)buf.size(), iniPath.c_str());
    for (const wchar_t* p = buf.data(); p < buf.data() + n && *p; p += wcslen(p) + 1) {
        const wchar_t* eq = wcschr(p, L'='); if (!eq) continue;
        int id = _wtoi(p); int len = WideCharToMultiByte(CP_UTF8, 0, eq + 1, -1, nullptr, 0, nullptr, nullptr);
        std::string s(len > 0 ? len - 1 : 0, '\0'); if (len > 1) WideCharToMultiByte(CP_UTF8, 0, eq + 1, -1, &s[0], len, nullptr, nullptr);
        if (!s.empty()) itemNames[id] = s;
    }
}
// The pickup sound waits a moment for the game's pickup line, so ammo can get its own sound even before the
// item's name is learned. Only an item that vanishes while a pickup prompt was up counts: one the partner
// takes, or a checkpoint restart clears, makes no sound.
static DWORD pickupSoundDue; static int pickupSoundId; static std::string pickupLine; static DWORD pickupLineAt;
static void WatchPickups(const std::vector<GroundItem>& items, const Vec3& me, DWORD now) {
    static std::unordered_map<BYTE*, GroundItem> nearBefore;
    std::unordered_map<BYTE*, GroundItem> nearNow;
    for (auto& i : items) if (Dist(me, i.pos) < 300) nearNow[i.unit] = i;
    for (auto& b : nearBefore) if (!nearNow.count(b.first)) {
        pickedId = b.second.id; pickedAt = now;
        DWORD prompt = pickupPromptAt;
        if (prompt && (LONG)(now - prompt) < 2000 && !pickupSoundDue) { pickupSoundDue = now + (ItemName(b.second.id).empty() ? 300 : 0); pickupSoundId = b.second.id; }
    }
    nearBefore.swap(nearNow);
}
static bool AmmoName(const std::string& name) {
    std::string n = " " + name + " ";
    for (auto& c : n) c = (char)tolower((unsigned char)c);
    for (const char* w : { " ammo", " rounds", " shells", " arrows", " bolts", "mm ", " magnum", " cartridges" }) if (n.find(w) != std::string::npos) return true;
    return false;
}
static void UpdatePickupSound(DWORD now) {
    if (!pickupSoundDue || (LONG)(now - pickupSoundDue) < 0) return;
    pickupSoundDue = 0;
    std::string name = ItemName(pickupSoundId);
    if (name.empty() && pickupLineAt && (LONG)(now - pickupLineAt) < 1500) name = pickupLine;
    bool ammo = AmmoName(name);
    if (!PlaySfx(ammo ? SfxAmmoPickUp : SfxPickUp)) PlayPanned(ammo ? 990.f : 660.f, 120, 0, ammo ? 1320.f : 990.f);
    Log(std::string("SOUND ") + (ammo ? "ammo pickup " : "pickup ") + (name.empty() ? "(name not known yet)" : name));
}
// Lines that come through the text hooks on a pickup but aren't names: the item box, and the partner
// command wheel. Subtitles and system notices end in a full stop, "!" or "?" ("Saving..."); names don't.
static const char* kNotNames[] = { "Item Slot", "Store in case", "Combine", "Discard", "Equip", "Thank", "Praise", "Move in", "Call", "Wait", "Follow" };
static bool SpokenLine(const std::string& p) {
    if (p.empty()) return false;
    char last = p.back();
    return last == '.' || last == '!' || last == '?' || p.find("...") != std::string::npos;
}
// A name is only learned while an "Item, press X" prompt was up within 1.5 s, and only the first line after
// a pickup gets the chance. Lines the game showed again within 8 s (the weapon HUD redraws "Survival
// Knife" and the objective over and over) aren't names.
static void LearnItemName(const std::string& text, DWORD now) {
    static std::unordered_map<std::string, DWORD> lastShown;
    if (text.empty()) return;
    DWORD prev = lastShown.count(text) ? lastShown[text] : 0; lastShown[text] = now;
    if (lastShown.size() > 512) lastShown.clear();
    DWORD prompt = pickupPromptAt;
    if (!prompt || (LONG)(now - prompt) > 1500 || text.size() > 40) return;
    for (const char* n : kNotNames) if (text == n) return;
    if (SpokenLine(text)) return;
    if (!prev || (LONG)(now - prev) >= 8000) { pickupLine = text; pickupLineAt = now; } // for the pickup sound
    if (pickedId < 0 || (LONG)(now - pickedAt) > 1500) return;
    if (prev && (LONG)(now - prev) < 8000) { pickedId = -1; return; } // HUD redraw: this pickup goes unnamed
    if (ItemName(pickedId) == text) { pickedId = -1; return; }
    itemNames[pickedId] = text;
    wchar_t key[16]; wsprintfW(key, L"%d", pickedId);
    WritePrivateProfileStringW(L"ItemNames", key, Wide(text).c_str(), iniPath.c_str());
    char m[96]; wsprintfA(m, "ITEM learned name of item %d: ", pickedId); Log(m + text);
    pickedId = -1;
}
static std::atomic<bool> itemBeep{ true };
// While an item (ammo, herbs, grenades, skill points...) lies within 30 m: "Item Nearby 2" every second
// under 5 m, "Item Nearby" every 1.6 s under 15 m and every 2.4 s, quieter, beyond. The sound is panned
// toward the nearest item, relative to the camera, and plays lower when the item is behind. Without the
// sound files it's a short beep, high under 5 m, middle under 15 m, low beyond, a fifth lower when behind.
static void UpdateItemBeep(const GuideState& g, bool haveG, DWORD now) {
    static DWORD next, nextScan; static std::vector<GroundItem> items;
    UpdatePickupSound(now);
    if (!haveG || !g.unit) return; // gameplay only: the HUD is up
    if ((LONG)(now - nextScan) >= 0) { nextScan = now + 200; items = ScanItems(); WatchPickups(items, g.me, now); }
    if (!itemBeep || (LONG)(now - next) < 0) return;
    next = now + 500;
    Vec3 at{}; float d = -1;
    for (auto& i : items) { float di = Dist(g.me, i.pos); if (di <= 3000 && di > 30 && (d < 0 || di < d)) { d = di; at = i.pos; } }
    if (d < 0) return;
    float freq = d < 500 ? 1500.f : d < 1500 ? 1050.f : 700.f, deg = 0;
    AngleTo(g, at, deg);
    bool behind = fabsf(deg) > 100;
    if (sfxOn && !sfxData[SfxItemNearby][0].empty()) {
        DWORD main; { std::lock_guard<std::mutex> guard(soundLock); main = lastMainSound; }
        if ((LONG)(now - main) < 600) { next = now + 100; return; }
        bool close = d < 500;
        PlaySfx(SfxItemNearby, sinf(deg / 57.2958f), behind ? 0.85f : 1.f, close ? 1.f : d < 1500 ? 0.8f : 0.55f, close ? 1 : 0);
        next = now + (close ? 1000 : d < 1500 ? 1600 : 2400);
        return;
    }
    if (behind) freq *= 0.8f;
    PlayPanned(freq, 45, sinf(deg / 57.2958f), 0, false);
}

// ---------- event processing ----------
// The game redraws its menu text every frame, often through one shared scratch instance,
// so instance changes mean nothing. Instead track which texts are on screen: a text
// "appears" when it is drawn after not being drawn for kGoneMs, and only appearances speak.
static const DWORD kGoneMs = 400;
static int Count(const std::string& s, const char* what) { int n = 0; for (size_t p = s.find(what); p != std::string::npos; p = s.find(what, p + 1)) n++; return n; }
bool Speakable(const std::string& raw, const std::string& clean) {
    if (clean.empty()) return false;
    if (Count(raw, "<KEY") + Count(raw, "<ICON BTN") >= 2) return false; // button legend, e.g. "Select  OK  Back"
    bool letter = false; for (unsigned char c : clean) if (isalpha(c) || c >= 0x80) { letter = true; break; }
    return letter; // skip timers, counters and other bare numbers
}
struct Announcer {
    struct Seen { DWORD last = 0; DWORD windowStart = 0; int shows = 0; };
    std::unordered_map<std::string, Seen> seen;
    std::vector<std::string> pending; DWORD pendingSince = 0, lastAppear = 0, spokenNav = 0, lastPrune = 0;
    std::string lastSaid; DWORD lastSaidAt = 0;
    // Returns a log line when the text newly appeared, else empty.
    std::string Feed(DWORD tick, const std::string& text, DWORD caller, DWORD nav) {
        Seen& s = seen[text];
        bool appeared = !s.last || tick - s.last > kGoneMs;
        s.last = tick;
        if (!appeared) return {};
        if (tick - s.windowStart > 10000) { s.windowStart = tick; s.shows = 0; }
        s.shows++;
        std::string clean = CleanText(text);
        bool afterNav = nav && tick - nav < 600;
        bool subtitle = IsSubtitle(text);
        // Blinking prompts would repeat forever; a text speaks once per 10 seconds unless navigation re-shows it.
        bool speak = Speakable(text, clean) && (s.shows == 1 || afterNav);
        if (subtitle && !readSubtitles) speak = false; // subtitles stay quiet unless turned on in re6access.ini
        char head[96]; wsprintfA(head, "SHOW%s caller=%08X: ", subtitle && !readSubtitles ? " (subtitle)" : speak ? "" : " (quiet)", caller);
        if (speak) {
            bool dup = false; for (auto& p : pending) if (p == clean) dup = true;
            if (!dup && pending.size() < 8) { if (pending.empty()) pendingSince = tick; pending.push_back(clean); }
            lastAppear = tick;
        }
        return head + text;
    }
    // Flush once the screen has settled for a moment, so a menu opening is one utterance.
    bool Poll(DWORD now, DWORD nav, std::string& out, bool& interrupt) {
        if (now - lastPrune > 30000) { for (auto it = seen.begin(); it != seen.end();) { if (now - it->second.last > 60000) it = seen.erase(it); else ++it; } lastPrune = now; }
        if (pending.empty() || (now - lastAppear <= 60 && now - pendingSince <= 250)) return false;
        out.clear(); for (auto& p : pending) { if (!out.empty()) out += ", "; out += p; }
        interrupt = nav != spokenNav; spokenNav = nav; pending.clear();
        // Re-speaking the same words straight away only restarts them, which sounds like a stutter.
        if (out == lastSaid && now - lastSaidAt < 2000) return false;
        lastSaid = out; lastSaidAt = now;
        return true;
    }
};
static DWORD WINAPI EventWorker(void*) {
    Announcer a; a.lastPrune = GetTickCount();
    DWORD started = GetTickCount();
    for (;;) {
        Sleep(15);
        std::deque<TextEvent> batch;
        { std::lock_guard<std::mutex> guard(lock); batch.swap(events); }
        DWORD nav = lastNavTick;
        // Controllers can be swapped mid-game; check which kind is plugged in every few seconds.
        static DWORD nextPadCheck = 0;
        if ((LONG)(GetTickCount() - nextPadCheck) >= 0) {
            int style = DetectPadStyle();
            if (style != padStyle) { padStyle = style; Log(style == PadPlayStation ? "Controller: PlayStation" : style == PadNintendo ? "Controller: Nintendo" : "Controller: Xbox"); }
            nextPadCheck = GetTickCount() + 5000;
        }
        // The player and camera, 10 times a second, for the item sounds.
        static GuideState g; static bool haveG; static DWORD nextRead = 0;
        DWORD now = GetTickCount();
        if ((LONG)(now - nextRead) >= 0) { g = GuideState(); haveG = ReadGuide(g) && g.player; nextRead = now + 100; }
        UpdateItemBeep(g, haveG, now);
        static std::string lastShow; static DWORD lastShowAt; // the last text queued to speak, for the menu entries
        for (auto& e : batch) {
            std::string line = a.Feed(e.tick, e.text, (DWORD)e.caller, nav);
            // A subtitle is never an item's name.
            if (!line.empty()) { Log(line); if (!IsSubtitle(e.text)) LearnItemName(CleanText(e.text), now); }
            if (!a.pending.empty() && a.pending.back() == CleanText(e.text)) { lastShow = a.pending.back(); lastShowAt = e.tick; }
        }
        // The game can put its own crash handler in after the mod loads; put the mod's back in front, once.
        static bool crashChecked = false;
        if (!crashChecked && (LONG)(now - started) > 30000) { crashChecked = true; InstallCrashLogging(); Log("Crash logging checked"); }
        // Picture menus: the entry goes first in the same utterance as any description text the move shows.
        unsigned long long ev = navEvent;
        std::string entry = UpdateMenus(now, (DWORD)(ev >> 8), (int)(ev & 0xFF), directionHeld);
        if (!entry.empty() && std::find(a.pending.begin(), a.pending.end(), entry) == a.pending.end()) {
            // A new entry means the player moved on: what was queued for the old one is dropped, so scrolling
            // fast doesn't read "Item 3 of 8, Item 4 of 8, Item 5 of 8" and three descriptions. A text shown
            // in the last 150 ms is this entry's own description and stays.
            a.pending.clear(); a.pendingSince = now;
            a.pending.push_back(entry);
            if (!lastShow.empty() && now - lastShowAt < 150) a.pending.push_back(lastShow);
            a.lastAppear = now;
        }
        std::string say; bool interrupt;
        if (a.Poll(GetTickCount(), nav, say, interrupt)) { Log(std::string("SAY") + (interrupt ? "! " : " ") + say); Speak(say, interrupt); }
    }
}

// ---------- startup ----------
static void Start() {
    wchar_t path[MAX_PATH]{}; GetModuleFileNameW(self, path, MAX_PATH); dllDir = path; dllDir = dllDir.substr(0, dllDir.find_last_of(L"\\/") + 1);
    wchar_t local[MAX_PATH]{}; GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH); dataDir = std::wstring(local) + L"\\RE6 Access\\";
    CreateDirectoryW(dataDir.c_str(), nullptr);
    std::wstring ini = dllDir + L"re6access.ini"; iniPath = ini;
    RotateLogs();
    if (!GetPrivateProfileIntW(L"RE6Access", L"Enabled", 1, ini.c_str())) { Log("Disabled by re6access.ini"); return; }
    InstallCrashLogging();
    Log("RE6 Access " VERSION " loaded");
    { SYSTEMTIME t; GetLocalTime(&t); char b[64]; wsprintfA(b, "Session started %04d-%02d-%02d %02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute); Log(b); }
    wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CloseHandle(CreateThread(nullptr, 0, SpeechWorker, nullptr, 0, nullptr));
    sites[0] = { 0x011B19B0, 4, "message.set", (void*)Hook0 };
    sites[1] = { 0x011B1A30, 5, "message.setEx", (void*)Hook1 };
    sites[2] = { 0x011B2AD0, 4, "text.set", (void*)Hook2 };
    sites[3] = { 0x011B2BA0, 5, "text.setEx", (void*)Hook3 };
    int ok = 0;
    for (auto& h : sites) { if (InstallHook(h)) ok++; else Log(std::string("Hook failed, unexpected bytes: ") + h.name); }
    Log("Text hooks installed: " + std::to_string(ok) + " of 4");
    qteWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Log(InstallRequestHook() ? "QTE hook installed" : "QTE hook skipped");
    wchar_t names[32]{}; GetPrivateProfileStringW(L"RE6Access", L"ButtonNames", L"auto", names, 32, ini.c_str());
    forcedPadStyle = !lstrcmpiW(names, L"xbox") ? PadXbox : !lstrcmpiW(names, L"playstation") ? PadPlayStation : !lstrcmpiW(names, L"nintendo") ? PadNintendo : -1;
    itemBeep = GetPrivateProfileIntW(L"RE6Access", L"ItemBeep", 1, ini.c_str()) != 0;
    LoadItemNames();
    LoadSounds(dllDir + L"re6access-sounds\\", ini);
    { int sp = (int)GetPrivateProfileIntW(L"Speech", L"Speed", 50, ini.c_str()); speechSpeed = sp < 10 ? 10 : sp > 100 ? 100 : sp; }
    readSubtitles = GetPrivateProfileIntW(L"Speech", L"Subtitles", 0, ini.c_str()) != 0;
    Log(InstallGoalHook() ? "Player hook installed" : "Player hook skipped: no item sounds");
    LoadMenuCursors();
    Log("Menu hooks installed: " + std::to_string(InstallMenuHooks()) + " of " + std::to_string(kMenuCount));
    iconTableOk = CheckIconTable();
    Log(iconTableOk ? "Prompt icon table found" : "Prompt icon table not found: prompts are worded from the button mask alone");
    if (ok) {
        CloseHandle(CreateThread(nullptr, 0, EventWorker, nullptr, 0, nullptr));
        CloseHandle(CreateThread(nullptr, 0, InputWorker, nullptr, 0, nullptr));
        CloseHandle(CreateThread(nullptr, 0, QteWorker, nullptr, 0, nullptr));
        Speak("R E 6 Access loaded");
    } else Speak("R E 6 Access: unsupported game version, speech off");
}

#ifndef ACCESS_TEST
// ---------- dinput8 proxy ----------
using DI8Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
extern "C" HRESULT WINAPI DirectInput8Create(HINSTANCE inst, DWORD ver, REFIID riid, LPVOID* out, LPUNKNOWN outer) {
    static DI8Create real = [] {
        wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
        HMODULE m = LoadLibraryW((std::wstring(sys) + L"\\dinput8.dll").c_str());
        return m ? (DI8Create)GetProcAddress(m, "DirectInput8Create") : nullptr;
    }();
    return real ? real(inst, ver, riid, out, outer) : E_FAIL;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        self = h; DisableThreadLibraryCalls(h);
        // Hooks patch code only; safe to do under the loader lock since no other DLLs are loaded here.
        Start();
    }
    return TRUE;
}
#else
#include "replay_test.inl"
#endif
