// RE6 Access Setup: installs the mod into the Resident Evil 6 folder, updates it, or removes it.
// Every screen is a standard Windows task dialog or folder picker, so NVDA, JAWS and Narrator read it and
// it works from the keyboard alone: arrows or Tab to choose, Enter to go on, Escape to cancel.
// Command line, for scripts and tests: /install ["folder"] [/quiet],
// /uninstall ["folder"] [/quiet] [/keepsettings | /removesettings] (quiet keeps them unless told).
// Exit code 0 on success, 1 on failure, 2 when cancelled.
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <string>
#include <vector>
#include "setup_res.h"

#define VERSION L"0.51"
static const wchar_t* kTitle = L"RE6 Access " VERSION L" Setup";
static const wchar_t* kUninstallKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\RE6Access";
static const wchar_t* kManifest = L"re6access-installed.txt"; // the files Setup put in the game folder
static const wchar_t* kBackup = L".before-re6access";        // a file of another mod that Setup replaced
static const wchar_t* kGuide = L"RE6 Access guide.html";
static bool quiet;

struct Payload { int id; const wchar_t* path; }; // path relative to the game folder
static const Payload kFiles[] = {
    { IDR_DLL, L"dinput8.dll" },
    { IDR_NVDA, L"nvdaControllerClient.dll" },
    { IDR_NVDA_LIC, L"nvdaControllerClient license.txt" },
    { IDR_GUIDE, kGuide },
    { IDR_SOUND_0 + 0, L"re6access-sounds\\Ammo Pick Up.wav" },
    { IDR_SOUND_0 + 1, L"re6access-sounds\\Item Nearby 2.wav" },
    { IDR_SOUND_0 + 2, L"re6access-sounds\\Item Nearby.wav" },
    { IDR_SOUND_0 + 3, L"re6access-sounds\\Pick Up.wav" },
};
// Files the mod writes as it's played: the settings and what it learns. re6access-spots.ini is from older
// versions. Kept on uninstall unless asked.
static const wchar_t* kSettings[] = { L"re6access.ini", L"re6access.ini.bak", L"re6access.ini.bak2", L"re6access-spots.ini" };

// ---------- dialogs ----------
static int Ask(const wchar_t* main, const std::wstring& content, const std::vector<TASKDIALOG_BUTTON>& buttons, int def, PCWSTR icon = nullptr, bool cancel = true) {
    if (quiet) return def;
    TASKDIALOGCONFIG c{ sizeof c };
    c.dwFlags = TDF_USE_COMMAND_LINKS | TDF_POSITION_RELATIVE_TO_WINDOW | (cancel ? TDF_ALLOW_DIALOG_CANCELLATION : 0);
    c.pszWindowTitle = kTitle; c.pszMainInstruction = main; c.pszContent = content.c_str(); c.pszMainIcon = icon;
    c.pButtons = buttons.data(); c.cButtons = (UINT)buttons.size(); c.nDefaultButton = def;
    if (cancel) c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    int pressed = IDCANCEL;
    if (FAILED(TaskDialogIndirect(&c, &pressed, nullptr, nullptr))) return IDCANCEL;
    return pressed;
}
static void Tell(const wchar_t* main, const std::wstring& content, PCWSTR icon = TD_INFORMATION_ICON) {
    if (quiet) return;
    TASKDIALOGCONFIG c{ sizeof c };
    c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION; c.dwCommonButtons = TDCBF_OK_BUTTON;
    c.pszWindowTitle = kTitle; c.pszMainInstruction = main; c.pszContent = content.c_str(); c.pszMainIcon = icon;
    TaskDialogIndirect(&c, nullptr, nullptr, nullptr);
}
static std::wstring PickFolder(const wchar_t* title) {
    std::wstring out;
    IFileOpenDialog* d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return out;
    DWORD opt = 0; d->GetOptions(&opt); d->SetOptions(opt | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    d->SetTitle(title); d->SetOkButtonLabel(L"Use this folder");
    if (SUCCEEDED(d->Show(nullptr))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(d->GetResult(&item))) { PWSTR p = nullptr; if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) { out = p; CoTaskMemFree(p); } item->Release(); }
    }
    d->Release();
    return out;
}

// ---------- files ----------
static bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
static std::wstring Join(const std::wstring& dir, const std::wstring& name) { return dir.empty() || dir.back() == L'\\' ? dir + name : dir + L"\\" + name; }
static bool IsGameFolder(const std::wstring& dir) { return !dir.empty() && Exists(Join(dir, L"BH6.exe")); }
static std::vector<BYTE> ReadAll(const std::wstring& p) {
    std::vector<BYTE> b;
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return b;
    LARGE_INTEGER size{}; GetFileSizeEx(f, &size);
    if (size.QuadPart > 0 && size.QuadPart < 256 * 1024 * 1024) { b.resize((size_t)size.QuadPart); DWORD got = 0; if (!ReadFile(f, b.data(), (DWORD)b.size(), &got, nullptr) || got != b.size()) b.clear(); }
    CloseHandle(f);
    return b;
}
// The mod's own dinput8.dll carries its name in the text it logs at start.
static bool IsOurDll(const std::wstring& p) {
    std::vector<BYTE> b = ReadAll(p); const char* mark = "RE6 Access "; size_t n = strlen(mark);
    if (b.size() < n) return false;
    for (size_t i = 0; i + n <= b.size(); i++) if (!memcmp(b.data() + i, mark, n)) return true;
    return false;
}
static bool Resource(int id, const BYTE*& data, DWORD& size) {
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10)); // RT_RCDATA
    if (!r) return false;
    HGLOBAL g = LoadResource(nullptr, r); if (!g) return false;
    data = (const BYTE*)LockResource(g); size = SizeofResource(nullptr, r);
    return data && size;
}
static DWORD WriteResource(int id, const std::wstring& to) {
    const BYTE* data; DWORD size;
    if (!Resource(id, data, size)) return ERROR_RESOURCE_DATA_NOT_FOUND;
    std::wstring tmp = to + L".new";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD w = 0; BOOL ok = WriteFile(f, data, size, &w, nullptr) && w == size; DWORD err = ok ? 0 : GetLastError();
    CloseHandle(f);
    if (!ok) { DeleteFileW(tmp.c_str()); return err; }
    if (!MoveFileExW(tmp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { err = GetLastError(); DeleteFileW(tmp.c_str()); return err; }
    return 0;
}
static std::wstring ErrorText(DWORD err) {
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, err, 0, (LPWSTR)&msg, 0, nullptr);
    std::wstring s = msg ? msg : L"Unknown error"; if (msg) LocalFree(msg);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ')) s.pop_back();
    return s;
}
static std::vector<std::wstring> ReadManifest(const std::wstring& dir) {
    std::vector<std::wstring> lines; std::vector<BYTE> b = ReadAll(Join(dir, kManifest));
    if (b.size() < 2) return lines;
    std::wstring s((const wchar_t*)b.data(), b.size() / 2);
    if (!s.empty() && s[0] == 0xFEFF) s.erase(0, 1);
    size_t at = 0;
    while (at < s.size()) { size_t e = s.find(L"\r\n", at); if (e == std::wstring::npos) e = s.size(); if (e > at) lines.push_back(s.substr(at, e - at)); at = e + 2; }
    return lines;
}
static bool WriteManifest(const std::wstring& dir, const std::vector<std::wstring>& lines) {
    std::wstring s = L"\xFEFF"; for (auto& l : lines) s += l + L"\r\n";
    HANDLE f = CreateFileW(Join(dir, kManifest).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD w; BOOL ok = WriteFile(f, s.data(), (DWORD)(s.size() * 2), &w, nullptr); CloseHandle(f);
    return ok != 0;
}
static bool GameRunning() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W e{ sizeof e }; bool found = false;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) if (!lstrcmpiW(e.szExeFile, L"BH6.exe")) { found = true; break; }
    CloseHandle(snap);
    return found;
}
// Writing a test file tells whether this folder needs administrator rights before anything is changed.
static DWORD CanWrite(const std::wstring& dir) {
    std::wstring p = Join(dir, L"re6access-write-test.tmp");
    HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (f == INVALID_HANDLE_VALUE) return GetLastError();
    CloseHandle(f);
    return 0;
}

// ---------- finding the game ----------
static std::wstring RegString(HKEY root, const wchar_t* key, const wchar_t* value, DWORD flags = 0) {
    wchar_t buf[MAX_PATH * 2]{}; DWORD size = sizeof buf;
    if (RegGetValueW(root, key, value, RRF_RT_REG_SZ | flags, nullptr, buf, &size) != ERROR_SUCCESS) return L"";
    return buf;
}
// Steam keeps its library folders in steamapps\libraryfolders.vdf as lines like "path"  "D:\\SteamLibrary".
static void SteamLibraries(const std::wstring& steam, std::vector<std::wstring>& out) {
    if (steam.empty()) return;
    std::wstring s = steam; for (auto& c : s) if (c == L'/') c = L'\\';
    out.push_back(s);
    std::vector<BYTE> b = ReadAll(Join(s, L"steamapps\\libraryfolders.vdf"));
    std::string text(b.begin(), b.end());
    for (size_t at = 0; (at = text.find("\"path\"", at)) != std::string::npos; at += 6) {
        size_t q1 = text.find('"', at + 6); if (q1 == std::string::npos) break;
        size_t q2 = q1 + 1; std::string v;
        while (q2 < text.size() && text[q2] != '"' && text[q2] != '\n') { if (text[q2] == '\\' && q2 + 1 < text.size()) q2++; v += text[q2++]; }
        int n = MultiByteToWideChar(CP_UTF8, 0, v.c_str(), -1, nullptr, 0);
        std::wstring w(n > 0 ? n - 1 : 0, L'\0'); if (n > 1) MultiByteToWideChar(CP_UTF8, 0, v.c_str(), -1, &w[0], n);
        if (!w.empty()) out.push_back(w);
    }
}
static std::wstring FindGame() {
    // A folder Setup installed to before, then Steam's record for the game (app 221040), then every Steam library.
    std::wstring prev = RegString(HKEY_CURRENT_USER, kUninstallKey, L"InstallLocation");
    if (IsGameFolder(prev)) return prev;
    for (DWORD view : { (DWORD)RRF_SUBKEY_WOW6464KEY, (DWORD)RRF_SUBKEY_WOW6432KEY }) {
        std::wstring p = RegString(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Steam App 221040", L"InstallLocation", view);
        if (IsGameFolder(p)) return p;
    }
    std::vector<std::wstring> libs;
    SteamLibraries(RegString(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath"), libs);
    SteamLibraries(RegString(HKEY_LOCAL_MACHINE, L"Software\\Valve\\Steam", L"InstallPath", RRF_SUBKEY_WOW6432KEY), libs);
    libs.push_back(L"C:\\Program Files (x86)\\Steam");
    for (auto& l : libs) { std::wstring p = Join(l, L"steamapps\\common\\Resident Evil 6"); if (IsGameFolder(p)) return p; }
    return L"";
}
// Ask until the player picks a folder with BH6.exe in it, or gives up.
static std::wstring ChooseGame(const std::wstring& found) {
    std::wstring dir = found;
    for (;;) {
        if (!dir.empty()) {
            int r = Ask(L"Is this your Resident Evil 6 folder?", L"Setup found the game here:\n" + dir,
                { { 100, L"Yes, use this folder" }, { 101, L"No, choose another folder\nOpens a folder picker. Choose the folder that has BH6.exe in it." } }, 100, TD_INFORMATION_ICON);
            if (r == 100) return dir;
            if (r != 101) return L"";
        } else if (!quiet) {
            int r = Ask(L"Setup could not find Resident Evil 6", L"Choose the game's folder yourself. It's the folder that has BH6.exe in it. In Steam you can find it from the game's Properties: Installed Files, then Browse.",
                { { 101, L"Choose the folder" } }, 101, TD_WARNING_ICON);
            if (r != 101) return L"";
        } else return L"";
        std::wstring picked = PickFolder(L"Choose the Resident Evil 6 folder, the one with BH6.exe");
        if (picked.empty()) { dir.clear(); if (Ask(L"No folder chosen", L"Setup needs the game's folder to go on.", { { 101, L"Choose again" } }, 101) != 101) return L""; continue; }
        if (IsGameFolder(picked)) return picked;
        Tell(L"That folder doesn't have the game in it", L"There's no BH6.exe in:\n" + picked + L"\n\nChoose the folder that has BH6.exe in it.", TD_WARNING_ICON);
        dir.clear();
    }
}

// ---------- elevation ----------
static std::wstring SelfPath() { wchar_t p[MAX_PATH]{}; GetModuleFileNameW(nullptr, p, MAX_PATH); return p; }
// Runs this program again as administrator for the same job in the same folder, and waits for it.
static int RunElevated(const std::wstring& args) {
    std::wstring self = SelfPath();
    SHELLEXECUTEINFOW e{ sizeof e }; e.fMask = SEE_MASK_NOCLOSEPROCESS; e.lpVerb = L"runas"; e.lpFile = self.c_str(); e.lpParameters = args.c_str(); e.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&e) || !e.hProcess) return 2;
    WaitForSingleObject(e.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(e.hProcess, &code); CloseHandle(e.hProcess);
    return (int)code;
}
static bool AskElevate() {
    return Ask(L"Windows needs your permission", L"This folder can only be changed with administrator rights. Setup will ask Windows for permission, and Windows then shows its own prompt: choose Yes.",
        { { 100, L"Continue as administrator" } }, 100, TD_SHIELD_ICON) == 100;
}

// ---------- install ----------
static void Register(const std::wstring& dir) {
    // A copy of Setup in the mod's data folder runs the uninstall from Settings, Apps.
    wchar_t local[MAX_PATH]{}; GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    std::wstring data = Join(local, L"RE6 Access"); CreateDirectoryW(data.c_str(), nullptr);
    std::wstring copy = Join(data, L"RE6 Access Setup.exe"), self = SelfPath();
    if (lstrcmpiW(copy.c_str(), self.c_str())) CopyFileW(self.c_str(), copy.c_str(), FALSE);
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kUninstallKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    auto set = [&](const wchar_t* name, const std::wstring& v) { RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * 2)); };
    auto setd = [&](const wchar_t* name, DWORD v) { RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, 4); };
    set(L"DisplayName", L"RE6 Access (Resident Evil 6 accessibility mod)");
    set(L"DisplayVersion", VERSION); set(L"Publisher", L"RE6 Access");
    set(L"InstallLocation", dir); set(L"DisplayIcon", Join(dir, L"BH6.exe"));
    set(L"UninstallString", L"\"" + copy + L"\" /uninstall"); set(L"QuietUninstallString", L"\"" + copy + L"\" /uninstall /quiet");
    setd(L"NoModify", 1); setd(L"NoRepair", 1); setd(L"EstimatedSize", 10 * 1024);
    RegCloseKey(k);
}
static DWORD InstallFiles(const std::wstring& dir, std::wstring& failed) {
    CreateDirectoryW(Join(dir, L"re6access-sounds").c_str(), nullptr);
    std::vector<std::wstring> mine = ReadManifest(dir);
    auto isMine = [&](const std::wstring& p) { for (auto& m : mine) if (!lstrcmpiW(m.c_str(), p.c_str())) return true; return false; };
    for (auto& f : kFiles) {
        std::wstring to = Join(dir, f.path);
        // Another mod's file of the same name (an older dinput8.dll, for example) is kept, to put back on uninstall.
        bool ours = isMine(f.path) || (!lstrcmpiW(f.path, L"dinput8.dll") && IsOurDll(to));
        if (Exists(to) && !ours && !Exists(to + kBackup) && !CopyFileW(to.c_str(), (to + kBackup).c_str(), TRUE)) { failed = f.path; return GetLastError(); }
        if (DWORD err = WriteResource(f.id, to)) { failed = f.path; return err; }
        if (!isMine(f.path)) mine.push_back(f.path);
        WriteManifest(dir, mine); // after every file, so an interrupted install can still be removed
    }
    std::wstring ini = Join(dir, L"re6access.ini");
    if (!Exists(ini)) if (DWORD err = WriteResource(IDR_INI, ini)) { failed = L"re6access.ini"; return err; }
    // install.ps1 (the developer's script) kept its backups in its own folder; nothing to do for those here.
    DeleteFileW(Join(dir, L"dinput8.old.dll").c_str());
    return 0;
}
static void OpenGuide(const std::wstring& dir) {
    std::wstring p = Join(dir, kGuide);
    if (!Exists(p)) { // before installing: put a copy in the temp folder
        wchar_t tmp[MAX_PATH]{}; GetTempPathW(MAX_PATH, tmp); p = Join(tmp, kGuide);
        if (WriteResource(IDR_GUIDE, p)) return;
    }
    ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}
static int Install(std::wstring dir, bool elevated) {
    if (dir.empty()) dir = ChooseGame(FindGame());
    if (dir.empty()) return 2;
    if (!IsGameFolder(dir)) { Tell(L"That folder doesn't have the game in it", L"There's no BH6.exe in:\n" + dir, TD_ERROR_ICON); return 1; }
    while (GameRunning()) {
        if (quiet) return 1;
        if (Ask(L"Please close Resident Evil 6 first", L"The game is running, and its files can't be changed while it is. Quit the game, then choose Try again.",
            { { 100, L"Try again" } }, 100, TD_WARNING_ICON) != 100) return 2;
    }
    if (DWORD err = CanWrite(dir)) {
        if (err == ERROR_ACCESS_DENIED && !elevated) {
            if (quiet || !AskElevate()) return 2;
            return RunElevated(L"/install \"" + dir + L"\" /elevated");
        }
        Tell(L"Setup can't write to the game folder", dir + L"\n\n" + ErrorText(err), TD_ERROR_ICON);
        return 1;
    }
    std::wstring failed;
    if (DWORD err = InstallFiles(dir, failed)) {
        Tell(L"RE6 Access was not installed", L"Setup couldn't write " + failed + L":\n" + ErrorText(err) + L"\n\nNothing else was changed. Close the game and any program using its folder, then run Setup again.", TD_ERROR_ICON);
        return 1;
    }
    Register(dir);
    if (!quiet) {
        int r = Ask(L"RE6 Access is installed", L"Start Resident Evil 6 from Steam as usual. When the game starts you'll hear \"R E 6 Access loaded\".\n\n"
            L"NVDA reads everything if it's running. Without NVDA the Windows voice speaks instead.\n\n"
            L"To remove the mod later, run this Setup again, or use Settings, Apps, Installed apps, RE6 Access.",
            { { 100, L"Open the guide\nWhat is spoken, the sounds, the settings and what to do if something goes wrong." }, { 101, L"Close" } }, 100, TD_INFORMATION_ICON, false);
        if (r == 100) OpenGuide(dir);
    }
    return 0;
}

// ---------- uninstall ----------
static void RemoveDirIfEmpty(const std::wstring& p) { RemoveDirectoryW(p.c_str()); }
static int Uninstall(std::wstring dir, bool elevated, int removeSettings) {
    if (dir.empty()) { dir = RegString(HKEY_CURRENT_USER, kUninstallKey, L"InstallLocation"); if (!IsGameFolder(dir)) dir = ChooseGame(FindGame()); }
    if (dir.empty()) return 2;
    while (GameRunning()) {
        if (quiet) return 1;
        if (Ask(L"Please close Resident Evil 6 first", L"The game is running, and its files can't be removed while it is. Quit the game, then choose Try again.",
            { { 100, L"Try again" } }, 100, TD_WARNING_ICON) != 100) return 2;
    }
    if (removeSettings < 0) {
        int r = Ask(L"Remove RE6 Access?", L"This takes the mod out of:\n" + dir + L"\n\nThe game itself and your saves aren't touched.",
            { { 100, L"Remove the mod, keep my settings\nKeeps re6access.ini, in case you install it again." },
              { 101, L"Remove the mod and my settings" } }, 100, TD_WARNING_ICON);
        if (r != 100 && r != 101) return 2;
        removeSettings = r == 101;
    }
    if (DWORD err = CanWrite(dir)) {
        if (err == ERROR_ACCESS_DENIED && !elevated) {
            if (quiet || !AskElevate()) return 2;
            return RunElevated(L"/uninstall \"" + dir + L"\" /elevated" + (removeSettings ? L" /removesettings" : L" /keepsettings"));
        }
        Tell(L"Setup can't change the game folder", dir + L"\n\n" + ErrorText(err), TD_ERROR_ICON);
        return 1;
    }
    std::vector<std::wstring> mine = ReadManifest(dir);
    if (mine.empty()) for (auto& f : kFiles) mine.push_back(f.path); // installed by the developer's script: same files
    int left = 0;
    for (auto& rel : mine) {
        std::wstring p = Join(dir, rel);
        if (!lstrcmpiW(rel.c_str(), L"dinput8.dll") && Exists(p) && !IsOurDll(p)) continue; // replaced by another mod since
        if (Exists(p) && !DeleteFileW(p.c_str())) { left++; continue; }
        if (Exists(p + kBackup)) MoveFileExW((p + kBackup).c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    if (removeSettings) for (auto s : kSettings) DeleteFileW(Join(dir, s).c_str());
    DeleteFileW(Join(dir, kManifest).c_str()); DeleteFileW(Join(dir, L"dinput8.old.dll").c_str());
    RemoveDirIfEmpty(Join(dir, L"re6access-sounds"));
    wchar_t local[MAX_PATH]{}; GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    std::wstring data = Join(local, L"RE6 Access");
    if (removeSettings) for (auto log : { L"re6access.log", L"re6access-previous.log", L"re6access-previous2.log" }) DeleteFileW(Join(data, log).c_str());
    std::wstring prev = RegString(HKEY_CURRENT_USER, kUninstallKey, L"InstallLocation");
    if (prev.empty() || !lstrcmpiW(prev.c_str(), dir.c_str())) RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallKey);
    // The copy of Setup in the data folder can't delete itself while it runs: a hidden command does it after.
    std::wstring copy = Join(data, L"RE6 Access Setup.exe");
    if (!lstrcmpiW(copy.c_str(), SelfPath().c_str())) {
        std::wstring cmd = L"cmd.exe /c ping 127.0.0.1 -n 3 >nul & del \"" + copy + L"\" & rmdir \"" + data + L"\"";
        STARTUPINFOW si{ sizeof si }; PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
    } else DeleteFileW(copy.c_str());
    RemoveDirIfEmpty(data); // still holds the logs when settings are kept
    if (left) { Tell(L"Some files couldn't be removed", std::to_wstring(left) + L" files are still in:\n" + dir + L"\n\nClose the game and run Setup again.", TD_WARNING_ICON); return 1; }
    Tell(L"RE6 Access is removed", L"The game will start without the mod from now on.");
    return 0;
}

// ---------- start ----------
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int argc = 0; LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    int mode = 0; std::wstring dir; bool elevated = false; int removeSettings = -1;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (!lstrcmpiW(a.c_str(), L"/install")) mode = 1;
        else if (!lstrcmpiW(a.c_str(), L"/uninstall")) mode = 2;
        else if (!lstrcmpiW(a.c_str(), L"/quiet")) quiet = true;
        else if (!lstrcmpiW(a.c_str(), L"/elevated")) elevated = true;
        else if (!lstrcmpiW(a.c_str(), L"/removesettings")) removeSettings = 1;
        else if (!lstrcmpiW(a.c_str(), L"/keepsettings")) removeSettings = 0;
        else if (a[0] != L'/') dir = a;
    }
    if (quiet && mode == 2 && removeSettings < 0) removeSettings = 0;
    LocalFree(argv);
    int code;
    if (mode == 1) code = Install(dir, elevated);
    else if (mode == 2) code = Uninstall(dir, elevated, removeSettings);
    else {
        // The first screen: install or update, read the guide, or remove.
        std::wstring at = FindGame();
        bool installed = !at.empty() && (Exists(Join(at, kManifest)) || IsOurDll(Join(at, L"dinput8.dll")));
        std::wstring was = RegString(HKEY_CURRENT_USER, kUninstallKey, L"DisplayVersion");
        std::wstring intro = L"RE6 Access speaks Resident Evil 6 through NVDA or the Windows voice: the menus, the text on screen, "
            L"and the quick time events and prompts as they come up. It also plays a sound while an item lies near you and when you pick one up.\n\n"
            L"Choose with the arrow keys or Tab, then press Enter. Escape closes Setup.";
        std::vector<TASKDIALOG_BUTTON> b;
        std::wstring update = installed ? L"Update RE6 Access to " VERSION L"\nKeeps your settings." + (was.empty() ? std::wstring() : L" Installed now: " + was + L".")
                                        : L"Install RE6 Access\nSetup finds the game and adds the mod to its folder.";
        b.push_back({ 100, update.c_str() });
        b.push_back({ 101, L"Read the guide first\nOpens the guide in your web browser: what is spoken, the sounds, the settings and help." });
        if (installed) b.push_back({ 102, L"Remove RE6 Access" });
        for (;;) {
            int r = Ask(installed ? L"RE6 Access is installed" : L"Welcome to RE6 Access " VERSION, intro, b, 100);
            if (r == 101) { OpenGuide(installed ? at : L""); continue; }
            code = r == 100 ? Install(L"", false) : r == 102 ? Uninstall(at, false, -1) : 2;
            break;
        }
    }
    CoUninitialize();
    return code;
}
