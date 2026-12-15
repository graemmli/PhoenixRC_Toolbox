// Phoenix RC Toolbox
// Reads the download catalog from the Phoenix download server (same protocol as the simulator), compares it with
// Documents\PhoenixRC\Downloaded\installed.dat and installs whole categories. Engine sounds are downloaded from
// www.flugsimulatoren.ch (since 1.0.3, checked with SHA-256) and go into the Phoenix program folder(s) (needs administrator
// rights, done by a second, elevated instance).
//
//   "Phoenix RC Toolbox.exe" [/server host[:port]]
//   "Phoenix RC Toolbox.exe" /elevated <logfile> [sounds] [launcher] [docs=<dir>] [step0=<pkg>] [step1=<pkg>] [sndpkg=<pkg>]   (internal, elevated)
//
// Rules: existing files are never overwritten (except when the catalog has a newer version of an installed package).
// A model/site package whose folder already exists is skipped (other variant or installed by hand).

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#include "MessageIdentifiers.h"
#include "BitStream.h"
#include "RakPeerInterface.h"

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <tlhelp32.h>
#include <zlib.h>
#include <bcrypt.h>
#include <winhttp.h>
#include "any_crc.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "version.h"
#include "sounds_list.h"   // engine sound file list, size and SHA-256 (gen_sounds.py)

using namespace RakNet;
using clk = std::chrono::steady_clock;

// Windows 7/8 compatibility: the per-monitor DPI functions only exist from Windows 10 (1607). Imported directly, the exe
// would not even start there ("entry point GetDpiForWindow not found"), so they are looked up at run time with a fallback.
template <class F> static F user32Fn(const char *name) {
    return (F) (void *) GetProcAddress(GetModuleHandleW(L"user32.dll"), name);
}
static UINT compatGetDpiForWindow(HWND h) {
    static auto fn = user32Fn<UINT (WINAPI *)(HWND)>("GetDpiForWindow");
    if (fn) return fn(h);
    HDC dc = GetDC(nullptr); UINT dpi = dc ? (UINT) GetDeviceCaps(dc, LOGPIXELSX) : 96; if (dc) ReleaseDC(nullptr, dc);
    return dpi ? dpi : 96;
}
static BOOL compatSystemParametersInfoForDpi(UINT a, UINT p, PVOID v, UINT w, UINT dpi) {
    static auto fn = user32Fn<BOOL (WINAPI *)(UINT, UINT, PVOID, UINT, UINT)>("SystemParametersInfoForDpi");
    if (fn) return fn(a, p, v, w, dpi);
    return SystemParametersInfoW(a, p, v, w);
}
static int compatGetSystemMetricsForDpi(int i, UINT dpi) {
    static auto fn = user32Fn<int (WINAPI *)(int, UINT)>("GetSystemMetricsForDpi");
    if (fn) return fn(i, dpi);
    return GetSystemMetrics(i);
}
#define GetDpiForWindow compatGetDpiForWindow
#define SystemParametersInfoForDpi compatSystemParametersInfoForDpi
#define GetSystemMetricsForDpi compatGetSystemMetricsForDpi

static const unsigned char PX_FOLDER = 0x8a, PX_FILE_OPEN = 0x91, PX_FILE_DONE = 0x92, PX_FILE_DATA = 0x94;
// 0xa0: own message, sent once after connecting: RakString "Phoenix RC Toolbox <version>". The revived DownloadServer shows and logs
// it; the original server and older rebuilds only note an unknown message and carry on.
static const unsigned char PX_CLIENT_NAME = 0xa0;
static const char *DEFAULT_HOST = "phoenix-sim-online.com";
static const unsigned short DEFAULT_PORT = 65001;
static const int PARALLEL = 4;

// ================================================================ helpers
static std::wstring w1252(const std::string &s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(1252, 0, s.data(), (int) s.size(), nullptr, 0);
    std::wstring w(n, L'\0'); MultiByteToWideChar(1252, 0, s.data(), (int) s.size(), &w[0], n); return w;
}
static std::string lower(std::string s) { for (char &c : s) c = (char) tolower((unsigned char) c); return s; }
static std::wstring fmtBytes(unsigned long long b) {
    wchar_t t[64];
    if (b >= (1ull << 30)) swprintf(t, 64, L"%.2f GB", b / 1073741824.0);
    else if (b >= (1ull << 20)) swprintf(t, 64, L"%.1f MB", b / 1048576.0);
    else swprintf(t, 64, L"%.0f KB", b / 1024.0);
    return t;
}
static std::wstring longPath(const std::wstring &p) { return p.compare(0, 4, L"\\\\?\\") == 0 ? p : L"\\\\?\\" + p; }
static bool exists(const std::wstring &p) { return GetFileAttributesW(longPath(p).c_str()) != INVALID_FILE_ATTRIBUTES; }
static bool makeDirs(const std::wstring &dir) {
    if (dir.size() < 3 || exists(dir)) return true;
    size_t cut = dir.find_last_of(L'\\');
    if (cut != std::wstring::npos && cut > 2 && !makeDirs(dir.substr(0, cut))) return false;
    return CreateDirectoryW(longPath(dir).c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}
static bool writeFile(const std::wstring &path, const unsigned char *d, size_t n, bool overwrite) {
    size_t cut = path.find_last_of(L'\\');
    if (cut != std::wstring::npos && !makeDirs(path.substr(0, cut))) return false;
    HANDLE f = CreateFileW(longPath(path).c_str(), GENERIC_WRITE, 0, nullptr, overwrite ? CREATE_ALWAYS : CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    while (n && ok) { DWORD w = 0, part = (DWORD) (n > (1u << 30) ? (1u << 30) : n); ok = WriteFile(f, d, part, &w, nullptr) && w == part; d += part; n -= part; }
    CloseHandle(f);
    if (!ok) DeleteFileW(longPath(path).c_str());
    return ok;
}
static std::wstring knownFolder(int csidl) {
    wchar_t p[MAX_PATH] = L"";
    if (FAILED(SHGetFolderPathW(nullptr, csidl, nullptr, 0, p))) return L"";
    return p;
}
static unsigned long long freeBytes(const std::wstring &path) {
    std::wstring p = path;
    while (!p.empty() && !exists(p)) { size_t c = p.find_last_of(L'\\'); if (c == std::wstring::npos) break; p.resize(c); }
    ULARGE_INTEGER fb; if (GetDiskFreeSpaceExW((p + L"\\").c_str(), &fb, nullptr, nullptr)) return fb.QuadPart;
    return 0;
}

static void delTree(const std::wstring &p) {
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((longPath(p) + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            std::wstring c = p + L"\\" + fd.cFileName;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) delTree(c);
            else { SetFileAttributesW(longPath(c).c_str(), FILE_ATTRIBUTE_NORMAL); DeleteFileW(longPath(c).c_str()); }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(longPath(p).c_str());
}
static bool moveTo(const std::wstring &from, const std::wstring &to, bool replace) {
    size_t cut = to.find_last_of(L'\\');
    if (cut != std::wstring::npos && !makeDirs(to.substr(0, cut))) return false;
    return MoveFileExW(longPath(from).c_str(), longPath(to).c_str(), replace ? MOVEFILE_REPLACE_EXISTING : 0) != 0;
}

// ================================================================ .pkg format
// header: u8 flag, u16 len + version text, u16 chunks, per chunk u32 compressed, u32 raw, zlib data.
// payload: u16 sections, per section u16 location (0 = program folder, 1 = Documents\PhoenixRC), u16 nodes;
// node: u8 isDir, u16 len + name; dir: u16 children; file: u16 len + source path, u32 size, data, u16 0.
struct PkgFile { int loc; std::string rel; size_t off, size; };
struct Pkg { std::vector<unsigned char> payload; std::vector<PkgFile> files; unsigned long long raw = 0; };

static bool parsePkg(const unsigned char *b, size_t len, Pkg &pkg, std::wstring &err) {
    auto need = [&](size_t q, size_t n) { return q + n <= len; };
    size_t q = 0;
    if (!need(q, 3)) { err = L"package too short"; return false; }
    unsigned vlen = b[1] | (b[2] << 8); q = 3 + vlen;
    if (!need(q, 2)) { err = L"package header damaged"; return false; }
    unsigned nch = b[q] | (b[q + 1] << 8); q += 2;
    for (unsigned i = 0; i < nch; i++) {
        if (!need(q, 8)) { err = L"package chunk table damaged"; return false; }
        uint32_t cs, us; memcpy(&cs, b + q, 4); memcpy(&us, b + q + 4, 4); q += 8;
        if (!need(q, cs) || us > (1u << 30)) { err = L"package incomplete"; return false; }
        size_t at = pkg.payload.size(); pkg.payload.resize(at + us);
        uLongf dl = us;
        if (uncompress(pkg.payload.data() + at, &dl, b + q, cs) != Z_OK || dl != us) { err = L"package data damaged (zlib)"; return false; }
        q += cs;
    }
    pkg.raw = pkg.payload.size();
    const unsigned char *d = pkg.payload.data(); size_t n = pkg.payload.size(), p = 0; bool bad = false;
    auto u8 = [&]() -> unsigned { if (p + 1 > n) { bad = true; return 0; } return d[p++]; };
    auto u16 = [&]() -> unsigned { if (p + 2 > n) { bad = true; return 0; } unsigned v = d[p] | (d[p + 1] << 8); p += 2; return v; };
    auto u32 = [&]() -> uint32_t { if (p + 4 > n) { bad = true; return 0; } uint32_t v; memcpy(&v, d + p, 4); p += 4; return v; };
    auto str = [&]() -> std::string { unsigned k = u16(); if (bad || p + k > n) { bad = true; return ""; } std::string s((const char *) d + p, k); p += k; return s; };
    std::function<void(const std::string &, int, int)> walk = [&](const std::string &pre, int loc, int depth) {
        if (bad || depth > 64) { bad = true; return; }
        unsigned dir = u8(); std::string name = str();
        if (dir == 1) { unsigned k = u16(); for (unsigned i = 0; i < k && !bad; i++) walk(pre + name + "/", loc, depth + 1); }
        else {
            str(); uint32_t sz = u32();
            if (bad || p + sz > n) { bad = true; return; }
            pkg.files.push_back({ loc, pre + name, p, sz }); p += sz; u16();
        }
    };
    unsigned sections = u16();
    for (unsigned s = 0; s < sections && !bad; s++) {
        int loc = (int) u16(); unsigned k = u16();
        for (unsigned i = 0; i < k && !bad; i++) walk("", loc, 0);
    }
    if (bad) { err = L"package contents damaged"; return false; }
    return true;
}
// relative path from a package -> Windows path below base; empty if unsafe
static std::wstring safeJoin(const std::wstring &base, const std::string &rel) {
    std::wstring out = base; size_t a = 0;
    while (a <= rel.size()) {
        size_t e = rel.find('/', a); if (e == std::string::npos) e = rel.size();
        std::string part = rel.substr(a, e - a);
        if (part.empty() || part == "." || part == ".." || part.find(':') != std::string::npos || part.find('\\') != std::string::npos) return L"";
        out += L"\\" + w1252(part);
        a = e + 1;
    }
    return out;
}

// ================================================================ engine sounds (downloaded since 1.0.3)
// Until 1.0.2 the 173 MB sound package was built into the exe. Loaded through the simulator's own downloader (catalog entry),
// that made the 32-bit simulator crash on big installations while unpacking. Now only the file list is built in (sounds_list.h);
// the package is downloaded when the sounds are installed, kept in %LOCALAPPDATA%\Phoenix RC Toolbox and checked with SHA-256.
static const wchar_t *SOUNDS_HOST = L"www.flugsimulatoren.ch", *SOUNDS_PATH = L"/Files/Engine_Sounds_Collection.pkg";
static std::wstring SoundsCache;   // %LOCALAPPDATA%\Phoenix RC Toolbox\Engine_Sounds_Collection.pkg
static std::string sha256hex(const unsigned char *d, size_t n) {
    BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE h = nullptr; unsigned char out[32] = {}; std::string r;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
            while (n) { ULONG part = (ULONG) (n > (1u << 30) ? (1u << 30) : n); BCryptHashData(h, (PUCHAR) d, part, 0); d += part; n -= part; }
            BCryptFinishHash(h, out, 32, 0); BCryptDestroyHash(h);
            char t[3]; for (unsigned char c : out) { snprintf(t, 3, "%02x", c); r += t; }
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return r;
}
// read the downloaded sound package and check size + SHA-256 (the elevated instance checks again before it writes anything)
static bool readSoundsFile(const std::wstring &path, std::vector<unsigned char> &buf, std::wstring &err) {
    HANDLE f = CreateFileW(longPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { err = L"sound package not downloaded"; return false; }
    LARGE_INTEGER sz; GetFileSizeEx(f, &sz); bool ok = false;
    if ((unsigned long long) sz.QuadPart != SOUNDS_SIZE) err = L"sound package has the wrong size";
    else {
        buf.resize((size_t) SOUNDS_SIZE); size_t got = 0; DWORD r = 0;
        while (got < buf.size() && ReadFile(f, buf.data() + got, (DWORD) std::min<size_t>(buf.size() - got, 1u << 24), &r, nullptr) && r) got += r;
        if (got != buf.size()) err = L"cannot read the sound package";
        else if (sha256hex(buf.data(), buf.size()) != SOUNDS_SHA256) err = L"sound package is damaged or not the expected one (SHA-256)";
        else ok = true;
    }
    CloseHandle(f);
    if (!ok) buf.clear();
    return ok;
}

// Phoenix program folders (same search as the BugfixPatcher)
// ScanOld: look for Phoenix 3/4 instead (PhoenixRC.exe is the simulator itself: no Simulator.exe, no PhoenixRC.ver)
static bool ScanOld = false;
// Emu active (PhoenixEmu: dongle emulator): the simulator runs as PhoenixRC.exe, the original launcher is updates.exe
static bool emuActive(const std::wstring &d) {
    return exists(d + L"\\updates.exe") && exists(d + L"\\phnxdll.dll") && exists(d + L"\\PhoenixRC.exe") && !exists(d + L"\\Simulator.exe");
}
// any file in dir or in its subfolders down to depth (v3 keeps its sounds only in soundEffects\planes, \helicopters, ...)
static bool hasAnyFile(const std::wstring &dir, int depth) {
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd); bool any = false;
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) any = true;
        else if (depth > 0 && fd.cFileName[0] != L'.' && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) any = hasAnyFile(dir + L"\\" + fd.cFileName, depth - 1);
    } while (!any && FindNextFileW(h, &fd));
    FindClose(h);
    return any;
}
static bool isPhoenixDir(const std::wstring &d) {
    if (ScanOld) {   // a 5.x uninstall leaves the old 3/4 files behind but removes resources\soundEffects (5.x overwrote it) -> not a usable Phoenix
        if (!exists(d + L"\\PhoenixRC.exe") || exists(d + L"\\Simulator.exe") || exists(d + L"\\PhoenixRC.ver")) return false;
        return hasAnyFile(d + L"\\resources\\soundEffects", 2);
    }
    return (exists(d + L"\\Simulator.exe") && exists(d + L"\\PhoenixRC.exe")) || (exists(d + L"\\PhoenixRC.ver") && emuActive(d));
}
static std::string readVer(const std::wstring &dir) {   // "6.0.i" from PhoenixRC.ver (Phoenix 5/6)
    HANDLE f = CreateFileW((dir + L"\\PhoenixRC.ver").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return "";
    char b[32] = {}; DWORD r = 0; ReadFile(f, b, sizeof b - 1, &r, nullptr); CloseHandle(f);
    std::string v(b, r); while (!v.empty() && (v.back() == '\r' || v.back() == '\n' || v.back() == ' ' || v.back() == 0)) v.pop_back();
    return v;
}
static void addInstall(std::vector<std::wstring> &v, std::wstring d) {
    wchar_t full[MAX_PATH]; if (!GetFullPathNameW(d.c_str(), MAX_PATH, full, nullptr)) return;
    d = full; while (d.size() > 3 && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    for (auto &x : v) if (!_wcsicmp(x.c_str(), d.c_str())) return;
    if (isPhoenixDir(d)) v.push_back(d);
}
static void scanDirs(std::vector<std::wstring> &v, const std::wstring &dir, int depth) {
    if (isPhoenixDir(dir)) { addInstall(v, dir); return; }
    if (depth <= 0) return;
    static const wchar_t *skip[] = { L"Windows", L"Users", L"ProgramData", L"$Recycle.Bin", L"System Volume Information", L"Recovery",
                                     L"PerfLogs", L"$WinREAgent", L"Microsoft", L"WindowsApps", L"Common Files", L"node_modules", nullptr };
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || fd.cFileName[0] == L'.') continue;
        bool sk = false; for (int i = 0; skip[i]; i++) if (!_wcsicmp(fd.cFileName, skip[i])) sk = true;
        if (!sk) scanDirs(v, dir + L"\\" + fd.cFileName, depth - 1);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
static void fromUninstall(std::vector<std::wstring> &v, HKEY root, REGSAM view) {
    HKEY k; if (RegOpenKeyExW(root, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall", 0, KEY_READ | view, &k)) return;
    wchar_t sub[256];
    for (DWORD i = 0;; i++) {
        DWORD sl = 256; if (RegEnumKeyExW(k, i, sub, &sl, nullptr, nullptr, nullptr, nullptr)) break;
        HKEY e; if (RegOpenKeyExW(k, sub, 0, KEY_READ | view, &e)) continue;
        wchar_t name[256] = L"", loc[MAX_PATH] = L"", icon[MAX_PATH] = L"";
        DWORD l1 = sizeof name - 2, l2 = sizeof loc - 2, l3 = sizeof icon - 2;
        RegQueryValueExW(e, L"DisplayName", nullptr, nullptr, (BYTE *) name, &l1);
        RegQueryValueExW(e, L"InstallLocation", nullptr, nullptr, (BYTE *) loc, &l2);
        RegQueryValueExW(e, L"DisplayIcon", nullptr, nullptr, (BYTE *) icon, &l3);
        RegCloseKey(e);
        if (!wcsstr(name, L"Phoenix")) continue;
        if (loc[0]) addInstall(v, loc);
        if (icon[0]) {
            wchar_t *s = icon; if (*s == L'"') s++;
            wchar_t *a = wcsrchr(s, L'\\'), *b = wcsrchr(s, L'/'), *c = a > b ? a : b;
            if (c) { *c = 0; addInstall(v, s); }
        }
    }
    RegCloseKey(k);
}
static std::vector<std::wstring> findInstalls(bool old = false) {
    std::vector<std::wstring> v; ScanOld = old;
    fromUninstall(v, HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY); fromUninstall(v, HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY); fromUninstall(v, HKEY_CURRENT_USER, 0);
    for (int c : { CSIDL_PROGRAM_FILESX86, CSIDL_PROGRAM_FILES }) { std::wstring pf = knownFolder(c); if (!pf.empty()) scanDirs(v, pf, 2); }
    DWORD drives = GetLogicalDrives();
    for (int d = 0; d < 26; d++) {
        if (!(drives & (1u << d))) continue;
        wchar_t root[4] = { (wchar_t) (L'A' + d), L':', L'\\', 0 };
        if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
        root[2] = 0; scanDirs(v, root, 3);
    }
    ScanOld = false;
    return v;
}
// how many sound files are missing in the given install
static int missingSounds(const std::wstring &dir) {
    int m = 0; for (int i = 0; SOUND_FILES[i]; i++) { std::wstring t = safeJoin(dir, SOUND_FILES[i]); if (!t.empty() && !exists(t)) m++; }
    return m;
}
// ---- launcher (original PhoenixRC.exe of the developer, newest version 1.2, resource "LAUNCHER")
static bool launcherRes(const unsigned char *&b, DWORD &n) {
    HRSRC r = FindResourceW(nullptr, L"LAUNCHER", MAKEINTRESOURCEW(10));
    HGLOBAL g = r ? LoadResource(nullptr, r) : nullptr;
    b = g ? (const unsigned char *) LockResource(g) : nullptr; n = r ? SizeofResource(nullptr, r) : 0;
    return b && n;
}
enum { LA_CURRENT, LA_OLD, LA_OTHER };
// LA_OTHER = no v5/v6 launcher (Phoenix 4: PhoenixRC.exe is the simulator itself) -> never touched
static int launcherState(const std::wstring &dir) {
    if (emuActive(dir)) return LA_OTHER;   // PhoenixRC.exe is the simulator then: never replace it
    std::wstring exe = dir + L"\\PhoenixRC.exe";
    const unsigned char *b; DWORD n; if (!launcherRes(b, n)) return LA_OTHER;
    HANDLE f = CreateFileW(exe.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return LA_OTHER;
    LARGE_INTEGER sz; GetFileSizeEx(f, &sz); bool same = false;
    if (sz.QuadPart == n) { std::vector<unsigned char> d(n); DWORD r = 0; same = ReadFile(f, d.data(), n, &r, nullptr) && r == n && !memcmp(d.data(), b, n); }
    CloseHandle(f);
    if (same) return LA_CURRENT;
    DWORD h = 0, vs = GetFileVersionInfoSizeW(exe.c_str(), &h); if (!vs) return LA_OTHER;
    std::vector<unsigned char> vi(vs); if (!GetFileVersionInfoW(exe.c_str(), 0, vs, vi.data())) return LA_OTHER;
    struct LC { WORD lang, cp; } *tr = nullptr; UINT tl = 0;
    if (!VerQueryValueW(vi.data(), L"\\VarFileInfo\\Translation", (void **) &tr, &tl) || tl < sizeof(LC)) return LA_OTHER;
    wchar_t q[100]; swprintf(q, 100, L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->cp);
    wchar_t *desc = nullptr; UINT dl = 0;
    if (!VerQueryValueW(vi.data(), q, (void **) &desc, &dl) || !desc) return LA_OTHER;
    return !_wcsicmp(desc, L"Launcher") ? LA_OLD : LA_OTHER;
}

// ---- program updates, one step at a time (same packages the launcher gets from the download server, D/Program)
// Phoenix needs at least 5.5.l for the downloads (online minimum); 6.0.i is optional (5.5.l and 6.0.i cannot fly together).
struct StepFile { const char *name; uint32_t size; const char *md5; const char *from; const char *to; };
static const StepFile STEPS[2] = {
    { "PhoenixRC_5.x_to_5.5.l_update.pkg", 19026664, "0e7c37dccbbf2f0be31cc949308eb45c", "5.0.a", "5.5.l" },
    { "PhoenixRC_5.5.l_to_6.0.i_update.pkg", 64121564, "61228fef691544d89f936cc8c01899c2", "5.5.l", "6.0.i" },
};
static const char *MIN_VERSION = "5.5.l";
static bool needsStep(const std::string &v, int i) { return !v.empty() && v >= STEPS[i].from && v < STEPS[i].to; }   // "5.0.b" < "5.5.l": same format
static bool readAll(const std::wstring &p, std::vector<unsigned char> &d) {
    HANDLE f = CreateFileW(longPath(p).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz; GetFileSizeEx(f, &sz); bool ok = sz.QuadPart < (1ll << 31);
    if (ok) { d.resize((size_t) sz.QuadPart); DWORD r = 0; ok = ReadFile(f, d.data(), (DWORD) d.size(), &r, nullptr) && r == d.size(); }
    CloseHandle(f); return ok;
}
static std::string md5hex(const unsigned char *d, size_t n);
static bool readAll(const std::wstring &p, std::vector<unsigned char> &d);
// writes the package like the launcher does: all files overwritten (location 0/3 program folder, 1 Documents\PhoenixRC),
// PhoenixRC.ver last - if anything fails the version stays old and the step is offered again.
static int applyStep(int i, const std::wstring &pkgPath, const std::wstring &phx, std::vector<std::wstring> &inst,
                     const std::function<void(const std::wstring &)> &L) {
    const StepFile &st = STEPS[i]; std::wstring tag = L"Update to " + w1252(st.to) + L": ";
    std::vector<std::wstring> todo; for (auto &d : inst) if (needsStep(readVer(d), i)) todo.push_back(d);
    if (todo.empty()) return 0;
    std::vector<unsigned char> raw; Pkg pkg; std::wstring err;
    if (!readAll(pkgPath, raw) || raw.size() != st.size || md5hex(raw.data(), raw.size()) != st.md5) { L(tag + L"ERROR, package missing or damaged: " + pkgPath); return 1; }
    if (!parsePkg(raw.data(), raw.size(), pkg, err)) { L(tag + L"ERROR, " + err); return 1; }
    raw.clear(); raw.shrink_to_fit();
    int errors = 0; bool docsDone = false;
    for (auto &dir : todo) {
        std::string from = readVer(dir); int wrote = 0, bad = 0; const PkgFile *ver = nullptr;
        auto put = [&](const std::wstring &t, const PkgFile &f) {
            if (t.empty()) { bad++; return; }
            SetFileAttributesW(longPath(t).c_str(), FILE_ATTRIBUTE_NORMAL);
            if (writeFile(t, pkg.payload.data() + f.off, f.size, true)) wrote++; else { bad++; L(L"  could not write " + t); }
        };
        for (auto &f : pkg.files) {
            if (f.loc == 0 || f.loc == 3) { if (!_stricmp(f.rel.c_str(), "PhoenixRC.ver")) { ver = &f; continue; } put(safeJoin(dir, f.rel), f); }
            else if (f.loc == 1 && !docsDone) put(safeJoin(phx, f.rel), f);
        }
        docsDone = true;
        if (!bad && ver) put(dir + L"\\PhoenixRC.ver", *ver);
        wchar_t b[600]; swprintf(b, 600, L"%ls%ls: %ls -> %ls, %d files%ls", tag.c_str(), dir.c_str(), w1252(from).c_str(), w1252(readVer(dir)).c_str(), wrote,
                                 bad ? L", ERRORS (version left unchanged, try again)" : L"");
        L(b); errors += bad ? 1 : 0;
    }
    return errors;
}

// ---- uninstall helpers
static bool isPhoenixName(const wchar_t *n) {
    if (wcsstr(n, L"aio") || wcsstr(n, L"AIO") || wcsstr(n, L"Toolbox")) return false;   // never ourselves
    return !_wcsnicmp(n, L"Phoenix R", 9) || !_wcsnicmp(n, L"PhoenixRC", 9) || !_wcsnicmp(n, L"Phoenix Builder", 15);
}
static bool underAny(const std::wstring &p, const std::vector<std::wstring> &dirs) {
    for (auto &d : dirs) if (p.size() > d.size() && !_wcsnicmp(p.c_str(), d.c_str(), d.size()) && (p[d.size()] == L'\\' || p[d.size()] == L'/')) return true;
    return false;
}
// shortcuts (*.lnk) below folder whose target lies in one of dirs -> deleted; empty folders left behind are removed too
static int removeShortcuts(const std::wstring &folder, const std::vector<std::wstring> &dirs, int depth, const std::function<void(const std::wstring &)> &L) {
    int n = 0; WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((folder + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        std::wstring name = fd.cFileName, p = folder + L"\\" + name;
        if (name == L"." || name == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth > 0 && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                n += removeShortcuts(p, dirs, depth - 1, L);
                if (RemoveDirectoryW(p.c_str())) L(L"  removed empty folder " + p);   // only succeeds when empty
            }
            continue;
        }
        if (name.size() < 5 || _wcsicmp(name.c_str() + name.size() - 4, L".lnk")) continue;
        IShellLinkW *sl = nullptr; IPersistFile *pf = nullptr; wchar_t target[MAX_PATH] = L"";
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void **) &sl))) {
            if (SUCCEEDED(sl->QueryInterface(IID_IPersistFile, (void **) &pf))) {
                if (SUCCEEDED(pf->Load(p.c_str(), STGM_READ))) sl->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH);
                pf->Release();
            }
            sl->Release();
        }
        wchar_t exp[MAX_PATH] = L""; ExpandEnvironmentStringsW(target, exp, MAX_PATH);
        if (exp[0] && underAny(exp, dirs) && DeleteFileW(p.c_str())) { L(L"  removed shortcut " + p); n++; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}
// Phoenix entries under ...\Uninstall (both registry views of root): MSI ones are uninstalled with msiexec first, then the keys go
// Only entries that point into one of dirs (UninstallString, InstallLocation or DisplayIcon); an entry without any path (pure msiexec)
// counts by its name.
static int removeUninstallEntries(HKEY root, bool runMsi, const std::vector<std::wstring> &dirs, const std::function<void(const std::wstring &)> &L) {
    int n = 0;
    for (REGSAM view : { (REGSAM) KEY_WOW64_32KEY, (REGSAM) KEY_WOW64_64KEY }) {
        HKEY k; if (RegOpenKeyExW(root, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall", 0, KEY_READ | KEY_WRITE | view, &k)) continue;
        std::vector<std::wstring> del; wchar_t sub[256];
        for (DWORD i = 0;; i++) {
            DWORD sl = 256; if (RegEnumKeyExW(k, i, sub, &sl, nullptr, nullptr, nullptr, nullptr)) break;
            HKEY e; if (RegOpenKeyExW(k, sub, 0, KEY_READ | view, &e)) continue;
            wchar_t name[256] = L"", un[1024] = L"", loc[1024] = L"", icon[1024] = L""; DWORD l1 = sizeof name - 2, l2 = sizeof un - 2, l3 = sizeof loc - 2, l4 = sizeof icon - 2;
            RegQueryValueExW(e, L"DisplayName", nullptr, nullptr, (BYTE *) name, &l1); RegQueryValueExW(e, L"UninstallString", nullptr, nullptr, (BYTE *) un, &l2);
            RegQueryValueExW(e, L"InstallLocation", nullptr, nullptr, (BYTE *) loc, &l3); RegQueryValueExW(e, L"DisplayIcon", nullptr, nullptr, (BYTE *) icon, &l4);
            RegCloseKey(e);
            if (!isPhoenixName(name)) continue;
            {
                std::wstring all = std::wstring(un) + L"|" + loc + L"|" + icon; for (auto &c : all) c = towlower(c == L'/' ? L'\\' : c);
                bool hasPath = all.find(L":\\") != std::wstring::npos, mine = false;
                for (auto d : dirs) { for (auto &c : d) c = towlower(c); if (all.find(d) != std::wstring::npos) mine = true; }
                if (hasPath && !mine) { L(L"  registry: \"" + std::wstring(name) + L"\" belongs to another folder - left alone"); continue; }
            }
            std::wstring u = un; for (auto &c : u) c = towlower(c);
            size_t g = std::wstring(un).find(L'{');
            if (runMsi && u.find(L"msiexec") != std::wstring::npos && g != std::wstring::npos) {
                std::wstring guid = std::wstring(un).substr(g, 38), cmd = L"msiexec.exe /x " + guid + L" /qn /norestart";
                L(L"  Windows Installer: removing \"" + std::wstring(name) + L"\" " + guid + L" ...");
                STARTUPINFOW si = { sizeof si }; PROCESS_INFORMATION pi;
                std::vector<wchar_t> c(cmd.begin(), cmd.end()); c.push_back(0);
                if (CreateProcessW(nullptr, c.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                    WaitForSingleObject(pi.hProcess, 600000); DWORD rc = 0; GetExitCodeProcess(pi.hProcess, &rc);
                    CloseHandle(pi.hProcess); CloseHandle(pi.hThread); L(L"  msiexec finished, code " + std::to_wstring(rc));
                }
            }
            del.push_back(sub); L(L"  registry: uninstall entry \"" + std::wstring(name) + L"\"");
        }
        for (auto &d : del) if (RegDeleteTreeW(k, d.c_str()) != ERROR_SUCCESS) { L(L"  registry: could not remove " + d); n++; }
        RegCloseKey(k);
    }
    return n;
}
static bool safeToDelete(const std::wstring &d) {   // a Phoenix program folder, never a drive or system folder
    if (d.size() < 8 || std::count(d.begin(), d.end(), L'\\') < 2) return false;
    for (int c : { CSIDL_PROGRAM_FILESX86, CSIDL_PROGRAM_FILES, CSIDL_WINDOWS, CSIDL_PROFILE }) if (!_wcsicmp(knownFolder(c).c_str(), d.c_str())) return false;
    if (exists(d + L"\\PhoenixRC.exe") || exists(d + L"\\Simulator.exe") || exists(d + L"\\PhoenixBuilder.exe")) return true;
    // "<Phoenix folder>_backup" from the Phoenix setup: Phoenix files inside
    return d.size() > 7 && !_wcsicmp(d.c_str() + d.size() - 7, L"_backup") && (exists(d + L"\\resources") || exists(d + L"\\PhoenixRC.ver"));
}
// ---- PhoenixEmu (dongle emulator, files from flugsimulatoren.ch/Files/PhoenixEmu.zip), see its readme:
// on:  copy launcher.exe + phnxdll.dll, PhoenixRC.exe -> updates.exe, Simulator.exe -> PhoenixRC.exe, launcher "Windows 8 + run as administrator"
// off: the other way round; launcher.exe, phnxdll.dll and its joystick.txt are removed
static const wchar_t *EMU_LAYERS = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\Layers";
static void emuCompat(HKEY root, const std::wstring &launcher, bool on) {
    HKEY k; if (RegCreateKeyExW(root, EMU_LAYERS, 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k, nullptr)) return;
    if (on) { const wchar_t *v = L"~ RUNASADMIN WIN8RTM"; RegSetValueExW(k, launcher.c_str(), 0, REG_SZ, (const BYTE *) v, (DWORD) (wcslen(v) + 1) * 2); }
    else RegDeleteValueW(k, launcher.c_str());
    RegCloseKey(k);
}
static int emuElevated(const wchar_t *logPath, bool on, const std::wstring &dir, const std::wstring &src) {
    FILE *log = _wfopen(logPath, L"w, ccs=UTF-8"); int errors = 0;
    auto L = [&](const std::wstring &s) { if (log) { fwprintf(log, L"%ls\n", s.c_str()); fflush(log); } };
    std::wstring sim = dir + L"\\Simulator.exe", px = dir + L"\\PhoenixRC.exe", upd = dir + L"\\updates.exe", lau = dir + L"\\launcher.exe", dll = dir + L"\\phnxdll.dll";
    if (on) {
        if (!emuActive(dir)) {
            if (!exists(sim) || !exists(px)) { L(L"Emu: " + dir + L": Simulator.exe / PhoenixRC.exe missing - nothing changed"); errors++; }
            else {
                if (exists(upd)) MoveFileExW(upd.c_str(), (upd + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
                if (!MoveFileW(px.c_str(), upd.c_str())) { L(L"Emu: cannot rename PhoenixRC.exe (Phoenix running?)"); errors++; }
                else if (!MoveFileW(sim.c_str(), px.c_str())) { MoveFileW(upd.c_str(), px.c_str()); L(L"Emu: cannot rename Simulator.exe (Phoenix running?)"); errors++; }
                else L(L"Emu: PhoenixRC.exe -> updates.exe, Simulator.exe -> PhoenixRC.exe");
            }
        }
        if (!errors) {
            if (!CopyFileW((src + L"\\launcher.exe").c_str(), lau.c_str(), FALSE) || !CopyFileW((src + L"\\phnxdll.dll").c_str(), dll.c_str(), FALSE)) {
                L(L"Emu: cannot copy launcher.exe / phnxdll.dll - undoing"); errors++;
                MoveFileW(px.c_str(), sim.c_str()); MoveFileW(upd.c_str(), px.c_str()); DeleteFileW(lau.c_str()); DeleteFileW(dll.c_str());
            } else { emuCompat(HKEY_LOCAL_MACHINE, lau, true); L(L"Emu ENABLED in " + dir + L" (launcher.exe: Windows 8 + run as administrator)"); }
        }
    } else {
        if (emuActive(dir)) {
            if (!MoveFileW(px.c_str(), sim.c_str())) { L(L"Emu: cannot rename PhoenixRC.exe back (Phoenix running?)"); errors++; }
            else if (!MoveFileW(upd.c_str(), px.c_str())) { MoveFileW(sim.c_str(), px.c_str()); L(L"Emu: cannot rename updates.exe back"); errors++; }
        }
        if (!errors) {
            emuCompat(HKEY_LOCAL_MACHINE, lau, false);
            for (auto &f : { lau, dll, dir + L"\\joystick.txt" }) DeleteFileW(f.c_str());
            L(L"Emu DISABLED in " + dir + L" (original Simulator.exe and PhoenixRC.exe back)");
        }
    }
    if (log) fclose(log);
    return errors;
}
// elevated part of "Uninstall Phoenix": program folders, separate PhoenixBuilder, common shortcuts, registry
static int uninstallElevated(const wchar_t *logPath, std::vector<std::wstring> dirs) {
    FILE *log = _wfopen(logPath, L"w, ccs=UTF-8"); int errors = 0;
    std::vector<std::wstring> linkOnly;   // "+folder": only shortcuts into it are removed here (the user's own folders, deleted by the normal instance)
    for (size_t i = 0; i < dirs.size();) if (!dirs[i].empty() && dirs[i][0] == L'+') { linkOnly.push_back(dirs[i].substr(1)); dirs.erase(dirs.begin() + i); } else i++;
    auto L = [&](const std::wstring &s) { if (log) { fwprintf(log, L"%ls\n", s.c_str()); fflush(log); } };
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::vector<std::wstring> builders;
    for (auto &d : dirs) {
        size_t c = d.find_last_of(L'\\'); if (c != std::wstring::npos && exists(d.substr(0, c) + L"\\PhoenixBuilder\\PhoenixBuilder.exe")) builders.push_back(d.substr(0, c) + L"\\PhoenixBuilder");
    }
    for (auto &b : builders) { bool dup = false; for (auto &d : dirs) if (!_wcsicmp(d.c_str(), b.c_str())) dup = true; if (!dup) dirs.push_back(b); }
    errors += removeUninstallEntries(HKEY_LOCAL_MACHINE, true, dirs, L);   // msiexec first: it removes its own files
    HKEY sw; if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE", 0, KEY_ALL_ACCESS | KEY_WOW64_32KEY, &sw)) {
        if (!RegDeleteTreeW(sw, L"PhoenixRC")) { RegDeleteKeyExW(sw, L"PhoenixRC", KEY_WOW64_32KEY, 0); L(L"  registry: HKLM\\SOFTWARE\\PhoenixRC"); }
        RegCloseKey(sw);
    }
    {   // the Phoenix setup renames an existing folder to "<folder>_backup" when installing over it
        size_t n = dirs.size();
        for (size_t i = 0; i < n; i++) if (exists(dirs[i] + L"_backup")) dirs.push_back(dirs[i] + L"_backup");
    }
    for (auto &d : dirs) {
        if (!exists(d)) { L(L"Already gone: " + d); continue; }
        if (!safeToDelete(d)) { L(L"NOT removed (not a Phoenix folder): " + d); errors++; continue; }
        delTree(d);
        if (exists(d)) { L(L"Could not remove everything in " + d + L" (a file in use?)"); errors++; } else L(L"Removed " + d);
    }
    { std::vector<std::wstring> all = dirs; all.insert(all.end(), linkOnly.begin(), linkOnly.end());
      for (int c : { CSIDL_COMMON_PROGRAMS, CSIDL_COMMON_DESKTOPDIRECTORY }) removeShortcuts(knownFolder(c), all, 2, L); }
    CoUninitialize();
    if (log) fclose(log);
    return errors;
}
// zip writer (deflate) for the settings archive
static bool zipFolder(const std::wstring &dir, const std::wstring &zip, const std::string &prefix, int &files, std::wstring &err) {
    HANDLE f = CreateFileW(zip.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { err = L"cannot create " + zip; return false; }
    std::string cdir; uint32_t off = 0; files = 0; bool ok = true;
    auto put = [&](const void *d, size_t n) { DWORD w = 0; if (!WriteFile(f, d, (DWORD) n, &w, nullptr) || w != n) ok = false; off += (uint32_t) n; };
    auto le = [](std::string &b, uint32_t v, int n) { for (int i = 0; i < n; i++) b += (char) ((v >> (8 * i)) & 0xff); };
    std::function<void(const std::wstring &, const std::string &)> walk = [&](const std::wstring &d, const std::string &rel) {
        WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(longPath(d + L"\\*").c_str(), &fd); if (h == INVALID_HANDLE_VALUE) return;
        do {
            std::wstring n = fd.cFileName; if (n == L"." || n == L"..") continue;
            char u8[1024]; int k = WideCharToMultiByte(CP_UTF8, 0, n.c_str(), -1, u8, sizeof u8, nullptr, nullptr); if (k <= 0) continue;
            std::string name = rel + u8;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { walk(d + L"\\" + n, name + "/"); continue; }
            std::vector<unsigned char> raw; if (!readAll(d + L"\\" + n, raw)) { ok = false; err = L"cannot read " + d + L"\\" + n; continue; }
            uLong crc = crc32(0, raw.data(), (uInt) raw.size());
            std::vector<unsigned char> out(compressBound((uLong) raw.size()) + 64);
            z_stream zs = {}; deflateInit2(&zs, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY);
            zs.next_in = raw.data(); zs.avail_in = (uInt) raw.size(); zs.next_out = out.data(); zs.avail_out = (uInt) out.size();
            deflate(&zs, Z_FINISH); uint32_t cs = (uint32_t) zs.total_out; deflateEnd(&zs);
            std::string lh; le(lh, 0x04034b50, 4); le(lh, 20, 2); le(lh, 0x0800, 2); le(lh, 8, 2); le(lh, 0, 4);
            le(lh, crc, 4); le(lh, cs, 4); le(lh, (uint32_t) raw.size(), 4); le(lh, (uint32_t) name.size(), 2); le(lh, 0, 2); lh += name;
            std::string ce; le(ce, 0x02014b50, 4); le(ce, 20, 2); le(ce, 20, 2); le(ce, 0x0800, 2); le(ce, 8, 2); le(ce, 0, 4);
            le(ce, crc, 4); le(ce, cs, 4); le(ce, (uint32_t) raw.size(), 4); le(ce, (uint32_t) name.size(), 2); le(ce, 0, 2); le(ce, 0, 2);
            le(ce, 0, 2); le(ce, 0, 2); le(ce, 0, 4); le(ce, off, 4); ce += name; cdir += ce;
            put(lh.data(), lh.size()); put(out.data(), cs); files++;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    };
    walk(dir, prefix);
    uint32_t cdOff = off; put(cdir.data(), cdir.size());
    std::string e; le(e, 0x06054b50, 4); le(e, 0, 2); le(e, 0, 2); le(e, files, 2); le(e, files, 2); le(e, (uint32_t) cdir.size(), 4); le(e, cdOff, 4); le(e, 0, 2);
    put(e.data(), e.size()); CloseHandle(f);
    if (!ok) { DeleteFileW(zip.c_str()); if (err.empty()) err = L"cannot write " + zip; }
    return ok;
}

// elevated instance: program update steps, engine sounds and/or launcher into every install, log to file. Exit code = number of errors.
static int installElevated(const wchar_t *logPath, bool doSounds, bool doLauncher, const std::wstring *stepPkg, const std::wstring &phx, const std::wstring &sndPkg) {
    FILE *log = _wfopen(logPath, L"w, ccs=UTF-8");
    auto L = [&](const std::wstring &s) { if (log) { fwprintf(log, L"%ls\n", s.c_str()); fflush(log); } };
    auto inst = findInstalls(); int errors = 0;
    if (inst.empty()) { L(L"ERROR: no Phoenix installation found"); errors++; }
    for (int i = 0; i < 2; i++) if (!stepPkg[i].empty()) errors += applyStep(i, stepPkg[i], phx, inst, L);
    if (doLauncher) {
        const unsigned char *b; DWORD n;
        if (!launcherRes(b, n)) { L(L"Launcher: ERROR, data missing in the installer"); errors++; }
        else for (auto &dir : inst) {
            int st = launcherState(dir);
            if (st == LA_CURRENT) { L(L"Launcher: " + dir + L": already up to date"); continue; }
            if (st == LA_OTHER) { L(L"Launcher: " + dir + L": not a Phoenix 5/6 launcher, left alone"); continue; }
            std::wstring exe = dir + L"\\PhoenixRC.exe", orig = exe + L".orig", tmp = exe + L".new";
            if (!writeFile(tmp, b, n, true)) { L(L"Launcher: " + dir + L": ERROR, could not write"); errors++; continue; }
            bool kept = exists(orig) || MoveFileW(exe.c_str(), orig.c_str());   // keep the first original only
            if (!MoveFileExW(tmp.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                DeleteFileW(tmp.c_str());
                if (!exists(exe) && exists(orig)) MoveFileW(orig.c_str(), exe.c_str());
                L(L"Launcher: " + dir + L": ERROR, PhoenixRC.exe could not be replaced (is Phoenix running?)"); errors++; continue;
            }
            L(L"Launcher: " + dir + L": updated to 1.2" + (kept ? L" (old one kept as PhoenixRC.exe.orig)" : L""));
        }
    }
    if (!doSounds) { if (log) fclose(log); return errors; }
    Pkg s; std::wstring err; std::vector<unsigned char> raw;
    if (!readSoundsFile(sndPkg, raw, err) || !parsePkg(raw.data(), raw.size(), s, err)) { L(L"Engine sounds: ERROR, " + err); if (log) fclose(log); return errors + 1; }
    raw.clear(); raw.shrink_to_fit();
    for (auto &dir : inst) {
        int wrote = 0, had = 0, failed = 0;
        for (auto &f : s.files) {
            if (f.loc != 0) continue;
            std::wstring t = safeJoin(dir, f.rel);
            if (t.empty()) { failed++; continue; }
            if (exists(t)) { had++; continue; }
            if (writeFile(t, s.payload.data() + f.off, f.size, false)) wrote++; else { failed++; L(L"  could not write " + t); }
        }
        wchar_t b[512]; swprintf(b, 512, L"Engine sounds: %ls: %d sound files installed, %d already there%ls", dir.c_str(), wrote, had, failed ? L", ERRORS" : L"");
        L(b); errors += failed;
    }
    if (log) fclose(log);
    return errors;
}

// ================================================================ catalog
struct CatItem { std::string name, id, file; float version = 0; uint32_t size = 0; std::wstring rawTarget; std::string md5; const uint32_t *blockCrc = nullptr; };   // rawTarget: plain file download

// ---- Phoenix 3/4 -> 5.0.r: original ManualInstaller (30.07.2014) + 5 packages, on the server in D/Program/ANY_to_5.0.r (not in the catalog)
struct AnyFile { const char *name; uint32_t size; const char *md5; };
static const AnyFile ANY_FILES[] = {
    { "ManualInstaller.exe", 1862144, "9ed6423b422030d15efd4398cde39ad9" },
    { "PhoenixRC_ANY_to_5.0.r_update_part1.pkg", 256781043, "adf7efc187bcc6d20367b0a97d414e4f" },
    { "PhoenixRC_ANY_to_5.0.r_update_part2.pkg", 191638090, "ba84aff10d17d3a97859737bd6fc8386" },
    { "PhoenixRC_ANY_to_5.0.r_update_part3.pkg", 162900761, "989a12d6d6fbd9cdbca6b69487e05ade" },
    { "PhoenixRC_ANY_to_5.0.r_update_part4.pkg", 150052467, "b7af61b1f0b961f14ac0b81ecf134643" },
    { "PhoenixRC_ANY_to_5.0.r_update_part5.pkg", 211865174, "41f5494060bb9ecb309cc13ae6a2391b" },
};
static std::string md5hex(const unsigned char *d, size_t n) {
    BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE h = nullptr; unsigned char out[16] = {}; std::string r;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
            while (n) { ULONG part = (ULONG) (n > (1u << 30) ? (1u << 30) : n); BCryptHashData(h, (PUCHAR) d, part, 0); d += part; n -= part; }
            BCryptFinishHash(h, out, 16, 0); BCryptDestroyHash(h);
            char t[3]; for (unsigned char c : out) { snprintf(t, 3, "%02x", c); r += t; }
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return r;
}
struct CatFolder {
    std::string name, path; int top = 0;
    std::vector<CatItem> files; std::vector<std::unique_ptr<CatFolder>> kids;
    HTREEITEM h = nullptr;
};
enum { ST_NEW, ST_UPDATE, ST_HAVE };

struct State {
    std::wstring docs, phx, instDat, skipDat, stage;
    std::map<std::string, float> installed, skipped;     // key = lower-case id
    std::mutex mx;
    int status(const CatItem &it) {
        std::lock_guard<std::mutex> g(mx);
        std::string k = lower(it.id);
        auto a = installed.find(k);
        if (a != installed.end()) return a->second + 1e-4f >= it.version ? ST_HAVE : ST_UPDATE;
        auto b = skipped.find(k);
        if (b != skipped.end() && b->second + 1e-4f >= it.version) return ST_HAVE;
        return ST_NEW;
    }
};
static State S;

static void readIdList(const std::wstring &path, std::map<std::string, float> &m) {
    m.clear();
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    std::string all; char buf[65536]; DWORD r;
    while (ReadFile(f, buf, sizeof buf, &r, nullptr) && r) all.append(buf, r);
    CloseHandle(f);
    size_t a = 0;
    while (a < all.size()) {
        size_t e = all.find('\n', a); if (e == std::string::npos) e = all.size();
        std::string line = all.substr(a, e - a); a = e + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        size_t c = line.find(','); if (c == std::string::npos || c == 0) continue;
        m[lower(line.substr(0, c))] = (float) atof(line.c_str() + c + 1);
    }
}
static bool appendLine(const std::wstring &path, const std::string &line) {
    size_t cut = path.find_last_of(L'\\'); makeDirs(path.substr(0, cut));
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA | GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    std::string out = line + "\r\n";
    LARGE_INTEGER sz; GetFileSizeEx(f, &sz);
    if (sz.QuadPart > 0) {   // make sure the last line ends with a line break
        char last = 0; DWORD r = 0; SetFilePointer(f, -1, nullptr, FILE_END);
        if (ReadFile(f, &last, 1, &r, nullptr) && r == 1 && last != '\n') out = "\r\n" + out;
    }
    DWORD w = 0; bool ok = WriteFile(f, out.data(), (DWORD) out.size(), &w, nullptr) && w == out.size();
    CloseHandle(f); return ok;
}
// replace the line of an id (update of an installed package)
static bool replaceLine(const std::wstring &path, const std::string &id, const std::string &line) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return appendLine(path, line);
    std::string all; char buf[65536]; DWORD r;
    while (ReadFile(f, buf, sizeof buf, &r, nullptr) && r) all.append(buf, r);
    CloseHandle(f);
    std::string out, key = lower(id); bool done = false; size_t a = 0;
    while (a < all.size()) {
        size_t e = all.find('\n', a); if (e == std::string::npos) e = all.size();
        std::string l = all.substr(a, e - a); a = e + 1;
        while (!l.empty() && l.back() == '\r') l.pop_back();
        if (l.empty()) continue;
        size_t c = l.find(',');
        if (c != std::string::npos && lower(l.substr(0, c)) == key) { if (!done) out += line + "\r\n"; done = true; }
        else out += l + "\r\n";
    }
    if (!done) out += line + "\r\n";
    std::wstring tmp = path + L".tmp";
    if (!writeFile(tmp, (const unsigned char *) out.data(), out.size(), true)) return false;
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

// ================================================================ network
struct Net {
    RakPeerInterface *p = nullptr; SystemAddress srv; bool up = false;
    std::string host; unsigned short port = DEFAULT_PORT;
    ~Net() { close(); }
    void close() { if (p) { p->Shutdown(300); RakPeerInterface::DestroyInstance(p); p = nullptr; } up = false; }
    bool connect(std::wstring &err) {
        close();
        p = RakPeerInterface::GetInstance();
        SocketDescriptor sd(0, 0);
        if (p->Startup(1, &sd, 1) != RAKNET_STARTED) { err = L"could not start networking"; return false; }
        p->SetTimeoutTime(30000, UNASSIGNED_SYSTEM_ADDRESS);
        if (p->Connect(host.c_str(), port, nullptr, 0) != CONNECTION_ATTEMPT_STARTED) { err = L"could not resolve the server address"; return false; }
        auto t0 = clk::now();
        while (clk::now() - t0 < std::chrono::seconds(15)) {
            for (Packet *k = p->Receive(); k; p->DeallocatePacket(k), k = p->Receive()) {
                if (k->data[0] == ID_CONNECTION_REQUEST_ACCEPTED) { srv = k->systemAddress; up = true; }
                else if (k->data[0] == ID_CONNECTION_ATTEMPT_FAILED || k->data[0] == ID_NO_FREE_INCOMING_CONNECTIONS) { err = L"the server does not answer"; return false; }
            }
            if (up) { BitStream h; h.Write((unsigned char) PX_CLIENT_NAME); wstr(h, "Phoenix RC Toolbox " PROGRAM_VERSION); send(h); return true; }
            Sleep(10);
        }
        err = L"the server does not answer"; return false;
    }
    void send(BitStream &b) { p->Send(&b, HIGH_PRIORITY, RELIABLE_ORDERED, 0, srv, false); }
    static void wstr(BitStream &b, const std::string &s) { unsigned short n = (unsigned short) s.size(); b.Write(n); b.WriteAlignedBytes((const unsigned char *) s.data(), n); }
    static bool rstr(BitStream &b, std::string &s) { unsigned short n = 0; if (!b.Read(n)) return false; s.assign(n, '\0'); return !n || b.ReadAlignedBytes((unsigned char *) &s[0], n); }

    // 0x8a: contents of one catalog folder
    bool folder(CatFolder &f, std::wstring &err) {
        BitStream q; q.Write((unsigned char) PX_FOLDER); wstr(q, f.path); send(q);
        auto t0 = clk::now();
        while (clk::now() - t0 < std::chrono::seconds(20)) {
            for (Packet *k = p->Receive(); k; p->DeallocatePacket(k), k = p->Receive()) {
                if (k->data[0] == ID_CONNECTION_LOST || k->data[0] == ID_DISCONNECTION_NOTIFICATION) { up = false; err = L"connection lost"; p->DeallocatePacket(k); return false; }
                if (k->data[0] != PX_FOLDER) continue;
                BitStream r(k->data, k->length, false); r.IgnoreBytes(1);
                unsigned short n = 0; r.Read(n); bool ok = true;
                for (int i = 0; i < n && ok; i++) {
                    std::string name, icon; unsigned char isFile = 0;
                    ok = rstr(r, name) && rstr(r, icon) && r.Read(isFile);
                    if (!ok) break;
                    if (isFile) {
                        CatItem it; std::string desc, author, date; unsigned char mv[12]; unsigned short rating;
                        ok = rstr(r, it.id) && rstr(r, it.file) && rstr(r, desc) && rstr(r, author) && r.Read(it.version) &&
                             r.ReadAlignedBytes(mv, 12) && r.Read(it.size) && rstr(r, date) && r.Read(rating);
                        it.name = name;
                        if (ok && !it.file.empty() && !it.id.empty()) f.files.push_back(it);
                    } else {
                        unsigned char nf; ok = r.Read(nf);
                        auto sub = std::make_unique<CatFolder>(); sub->name = name; sub->path = f.path.empty() ? name : f.path + ">" + name;
                        f.kids.push_back(std::move(sub));
                    }
                }
                p->DeallocatePacket(k);
                if (!ok) { err = L"catalog answer damaged"; return false; }
                return true;
            }
            Sleep(5);
        }
        err = L"no answer from the server (catalog)"; return false;
    }
};

// ================================================================ GUI state
enum { WM_LOG = WM_APP + 1, WM_CATALOG, WM_PROGRESS, WM_FINISHED, WM_CHECKCHANGED, WM_RESCANNED, WM_ASK60, WM_BUSYBAR };
static HWND hWnd, hTree, hInfo, hStatus, hProg, hLog, hInstall, hClose, hSetupBtn[2], hUninstall, hBugfix, hEmu, hNoPhoenix;
static const wchar_t *THANKS_URL = L"https://www.rcgroups.com/simulators-172/";
static const wchar_t *PHOENIX_URL = L"https://www.flugsimulatoren.ch";
// complete Phoenix installers (original 5.5.k ISO with the updates applied), offered when no Phoenix is installed
// sha256: the zip as it is on the website (since 1.0.6). setup.exe runs with administrator rights, so only the expected file is started;
// a new zip on the website needs a new Toolbox version.
struct SetupZip { const wchar_t *ver, *host, *path, *folder; const char *sha256; };
static const SetupZip SETUPS[2] = {
    { L"5.5.l", L"www.flugsimulatoren.ch", L"/Files/PhoenixRC_5.5.l_Installation.zip", L"PhoenixRC_5.5.l", "5f7e1196521df61a1fd516275bfccace3c5a82a4d0ae19b4ef8a8fba019ad533" },
    { L"6.0.i", L"www.flugsimulatoren.ch", L"/Files/PhoenixRC_6.0.i_Installation.zip", L"PhoenixRC_6.0.i", "a633ead7dde42fdb0302bdd6ffca204fb6eabd10a6ae8d4c9b779cc25155cd36" },
};
static std::wstring SetupDir;   // %LOCALAPPDATA%\Phoenix RC Toolbox\PhoenixSetup
static bool CatalogOk = false;
static HFONT hFont;
static CatFolder Root;
static std::atomic<bool> Busy{ false }, Cancel{ false };
static std::string Host = DEFAULT_HOST; static unsigned short Port = DEFAULT_PORT;
static std::vector<std::wstring> Installs; static int SoundsMissing = 0;
static bool fetchSounds(std::wstring &err);
static HTREEITEM hSoundsItem = nullptr, hLauncherItem = nullptr;
static std::wstring PatchDir, EmuDir;   // %LOCALAPPDATA%\Phoenix RC Toolbox\BugfixPatcher
static int LauncherOld = 0, LauncherCurrent = 0;
static std::vector<std::wstring> OldInstalls; static HTREEITEM hAnyItem = nullptr;
static std::wstring AnyDir;                           // %LOCALAPPDATA%\Phoenix RC Toolbox\ANY_to_5.0.r
static CatItem AnyItems[6];
static CatItem StepItems[2]; static HTREEITEM hStepItem[2] = {};
static std::wstring StepDir;                          // %LOCALAPPDATA%\Phoenix RC Toolbox\Program
static int stepCount(int i) { int n = 0; for (auto &d : Installs) if (needsStep(readVer(d), i)) n++; return n; }
static bool belowMin() {   // no Phoenix found, or some Phoenix still too old for the downloads
    if (Installs.empty() || !OldInstalls.empty()) return true;
    for (auto &d : Installs) { std::string v = readVer(d); if (v.empty() || v < MIN_VERSION) return true; }
    return false;
}
static std::wstring stepLabel(int i) {
    wchar_t b[500]; int n = stepCount(i) + (i == 0 ? (int) OldInstalls.size() : 0);
    if (i == 0) swprintf(b, 500, L"Update Phoenix to 5.5.l   (%d installation(s); download %ls; REQUIRED before downloading models etc. - 5.5.l is the minimum online)",
                         n, fmtBytes(STEPS[0].size).c_str());
    else swprintf(b, 500, L"Update Phoenix 5.5.l to 6.0.i   (%d installation(s); download %ls; optional - 5.5.l and 6.0.i cannot fly together online)",
                  n, fmtBytes(STEPS[1].size).c_str());
    return b;
}
static unsigned long long anyTotal() { unsigned long long t = 0; for (auto &f : ANY_FILES) t += f.size; return t; }
static std::wstring anyLabel() {
    wchar_t b[400];
    swprintf(b, 400, L"Upgrade Phoenix 3/4 to 5.0.r (original installer)   (%d old installation(s) found; download %ls, then the Phoenix installer starts)",
             (int) OldInstalls.size(), fmtBytes(anyTotal()).c_str());
    return b;
}
static void countLaunchers() { LauncherOld = LauncherCurrent = 0; for (auto &d : Installs) { int s = launcherState(d); if (s == LA_OLD) LauncherOld++; if (s == LA_CURRENT) LauncherCurrent++; } }
static std::wstring launcherLabel() {
    wchar_t b[300];
    if (LauncherOld) swprintf(b, 300, L"Phoenix Launcher 1.2 (built in, original)   (update for %d Phoenix folder(s), needs administrator rights)", LauncherOld);
    else if (LauncherCurrent) swprintf(b, 300, L"Phoenix Launcher 1.2 (built in, original)   (up to date in %d Phoenix folder(s))", LauncherCurrent);
    else swprintf(b, 300, L"Phoenix Launcher 1.2 (built in, original)   - no Phoenix 5/6 installation found");
    return b;
}
static bool InCheck = false;
// unpacked size relative to package size (measured on the catalog of 10.12.2026), per top category
static double ratioFor(const std::string &top) {
    std::string t = lower(top);
    if (t == "models") return 4.8; if (t == "schemes") return 4.2; if (t == "sites") return 2.0; return 1.2;
}

static FILE *CliLog = nullptr;
static void postLog(const std::wstring &s) { if (CliLog) { fwprintf(CliLog, L"%ls\n", s.c_str()); fflush(CliLog); return; } PostMessageW(hWnd, WM_LOG, 0, (LPARAM) new std::wstring(s)); }
static FILE *LogFile = nullptr;   // complete log: %LOCALAPPDATA%\Phoenix RC Toolbox\install.log
static void addLog(const std::wstring &s) {
    SYSTEMTIME t; GetLocalTime(&t); wchar_t ts[16]; swprintf(ts, 16, L"%02d:%02d:%02d  ", t.wHour, t.wMinute, t.wSecond);
    std::wstring line = ts + s + L"\r\n";
    if (LogFile) { fwprintf(LogFile, L"%ls %ls\n", ts, s.c_str()); fflush(LogFile); }
    int len = GetWindowTextLengthW(hLog);
    if (len > 2000000) {   // keep the window fast: drop the oldest lines (everything stays in install.log)
        int cut = (int) SendMessageW(hLog, EM_LINEINDEX, SendMessageW(hLog, EM_LINEFROMCHAR, 1000000, 0) + 1, 0);
        SendMessageW(hLog, EM_SETSEL, 0, cut); SendMessageW(hLog, EM_REPLACESEL, FALSE, (LPARAM) L"");
        len = GetWindowTextLengthW(hLog);
    }
    SendMessageW(hLog, EM_SETSEL, len, len); SendMessageW(hLog, EM_REPLACESEL, FALSE, (LPARAM) line.c_str());
}

struct Counts { int all = 0, have = 0, todo = 0; unsigned long long dl = 0; double disk = 0; };
static void countFolder(const CatFolder &f, Counts &c, const std::string &top) {
    for (auto &it : f.files) {
        c.all++; int st = S.status(it);
        if (st == ST_HAVE) c.have++; else { c.todo++; c.dl += it.size; c.disk += it.size * ratioFor(top); }
    }
    for (auto &k : f.kids) countFolder(*k, c, top);
}
static std::wstring labelFor(const CatFolder &f, const std::string &top) {
    Counts c; countFolder(f, c, top);
    wchar_t b[512];
    if (c.todo == 0) swprintf(b, 512, L"%ls   (%d items, all installed)", w1252(f.name).c_str(), c.all);
    else swprintf(b, 512, L"%ls   (%d items, %d installed, %d to install: %ls)", w1252(f.name).c_str(), c.all, c.have, c.todo, fmtBytes(c.dl).c_str());
    return b;
}
static void setLabel(HTREEITEM h, const std::wstring &s) {
    TVITEMW tv = {}; tv.mask = TVIF_TEXT; tv.hItem = h; tv.pszText = (LPWSTR) s.c_str(); TreeView_SetItem(hTree, &tv);
}
static bool isChecked(HTREEITEM h) { return h && TreeView_GetCheckState(hTree, h) == 1; }
static void addTree(CatFolder &f, HTREEITEM parent, const std::string &top) {
    TVINSERTSTRUCTW ins = {}; ins.hParent = parent; ins.hInsertAfter = TVI_LAST;
    std::wstring l = labelFor(f, top); ins.item.mask = TVIF_TEXT | TVIF_PARAM; ins.item.pszText = (LPWSTR) l.c_str(); ins.item.lParam = (LPARAM) &f;
    f.h = TreeView_InsertItem(hTree, &ins);
    for (auto &k : f.kids) addTree(*k, f.h, top);
}
static void relabel(CatFolder &f, const std::string &top) { if (f.h) setLabel(f.h, labelFor(f, top)); for (auto &k : f.kids) relabel(*k, top); }
static std::wstring soundsLabel() {
    wchar_t b[512];
    const int engines = SOUND_ENGINES; const std::wstring dl = fmtBytes(SOUNDS_SIZE);
    if (Installs.empty()) swprintf(b, 512, L"Engine Sounds (%d engines)   - no Phoenix installation found", engines);
    else if (SoundsMissing == 0) swprintf(b, 512, L"Engine Sounds (%d engines)   (all installed in %d Phoenix folder(s))", engines, (int) Installs.size());
    else swprintf(b, 512, L"Engine Sounds (%d engines, download %ls)   (%d files to install in %d Phoenix folder(s), needs administrator rights)",
                  engines, dl.c_str(), SoundsMissing, (int) Installs.size());
    return b;
}

// selected packages in catalog order (a folder's own files count when the folder is checked)
static void collect(CatFolder &f, std::vector<std::pair<CatItem *, std::string>> &out, const std::string &top) {
    if (isChecked(f.h)) for (auto &it : f.files) if (S.status(it) != ST_HAVE) out.push_back({ &it, top });
    for (auto &k : f.kids) collect(*k, out, top);
}
static std::vector<std::pair<CatItem *, std::string>> selection() {
    std::vector<std::pair<CatItem *, std::string>> v;
    for (auto &t : Root.kids) collect(*t, v, t->name);
    return v;
}
static void updateInfo() {
    auto sel = selection(); unsigned long long dl = 0; double disk = 0;
    for (auto &s : sel) { dl += s.first->size; disk += s.first->size * ratioFor(s.second); }
    unsigned long long fr = freeBytes(S.phx);
    wchar_t b[600];
    swprintf(b, 600, L"Target: %ls      Free: %ls\r\nSelected: %d packages, download %ls, about %ls on disk%ls%ls",
             S.phx.c_str(), fmtBytes(fr).c_str(), (int) sel.size(), fmtBytes(dl).c_str(), fmtBytes((unsigned long long) disk).c_str(),
             isChecked(hSoundsItem) && SoundsMissing ? (isChecked(hLauncherItem) && LauncherOld ? L"  + engine sounds + launcher" : L"  + engine sounds") :
             isChecked(hLauncherItem) && LauncherOld ? L"  + launcher" : isChecked(hAnyItem) ? L"  + upgrade to 5.0.r" : L"",
             disk > (double) fr ? L"   - NOT ENOUGH FREE SPACE" : L"");
    SetWindowTextW(hInfo, b);
    EnableWindow(hInstall, !Busy && (!sel.empty() || (isChecked(hSoundsItem) && SoundsMissing) || (isChecked(hLauncherItem) && LauncherOld) || isChecked(hAnyItem)
                                     || isChecked(hStepItem[0]) || isChecked(hStepItem[1])));
}
static void checkChildren(HTREEITEM h, bool on) {
    for (HTREEITEM c = TreeView_GetChild(hTree, h); c; c = TreeView_GetNextSibling(hTree, c)) { TreeView_SetCheckState(hTree, c, on); checkChildren(c, on); }
}

// ================================================================ worker: catalog
static void scanLocal() {   // the Phoenix installations on this PC - needs no server
    Installs = findInstalls(); SoundsMissing = 0;
    for (auto &d : Installs) {
        int m = missingSounds(d); SoundsMissing += m;
        std::string v = readVer(d);
        std::wstring hint = v.empty() ? L"  - version unknown" : v < MIN_VERSION ? L"  - must be updated to 5.5.l first (offered below)" :
                            v < "6.0.i" ? L"  - update to 6.0.i offered below (optional)" : L"  - up to date";
        postLog(L"Phoenix " + (v.empty() ? std::wstring(L"?") : w1252(v)) + L" found: " + d + hint);
    }
    countLaunchers();
    OldInstalls = findInstalls(true);
    for (auto &d : OldInstalls) postLog(L"Phoenix 3/4 found: " + d + L"  - can be upgraded to 5.0.r");
    if (Installs.empty() && OldInstalls.empty()) postLog(L"No Phoenix RC installation found on this PC.");
}
static void loadCatalog() {
    scanLocal();   // first, so that a missing server is never taken for a missing Phoenix
    Root.kids.clear(); Root.files.clear();
    Net net; net.host = Host; net.port = Port; std::wstring err;
    postLog(L"Connecting to the download server " + w1252(Host) + L" ...");
    if (!net.connect(err)) { postLog(L"ERROR: download server not reachable (" + err + L"). Check your internet connection and try again later."); PostMessageW(hWnd, WM_CATALOG, 0, 0); return; }
    postLog(L"Connected. Reading the download catalog ...");
    std::vector<CatFolder *> todo{ &Root }; int folders = 0, files = 0;
    while (!todo.empty()) {
        CatFolder *f = todo.back(); todo.pop_back();
        if (!net.folder(*f, err)) { postLog(L"ERROR: download server: " + err); PostMessageW(hWnd, WM_CATALOG, 0, 0); return; }
        folders++; files += (int) f->files.size();
        for (auto it = f->kids.rbegin(); it != f->kids.rend(); ++it) todo.push_back(it->get());
    }
    net.close();
    wchar_t b[200]; swprintf(b, 200, L"Catalog: %d packages in %d folders.", files, folders - 1); postLog(b);
    PostMessageW(hWnd, WM_CATALOG, 1, 0);
}

// ================================================================ worker: install
static bool phoenixRunning() {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); if (s == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe = { sizeof pe }; bool run = false;
    for (BOOL ok = Process32FirstW(s, &pe); ok; ok = Process32NextW(s, &pe))
        if (!_wcsnicmp(pe.szExeFile, L"Simulator", 9) || !_wcsicmp(pe.szExeFile, L"PhoenixRC.exe")) run = true;
    CloseHandle(s); return run;
}

struct Xfer { CatItem *it; std::string top; uint32_t tid = 0, got = 0; bool haveTid = false; std::vector<unsigned char> buf; clk::time_point last; int tries = 0, attempt = 1, bad = 0;
              uint32_t vpos = 0; int rewinds = 0, reopens = 0; std::vector<unsigned char> tmp; };   // vpos: next .pkg chunk to check while it arrives

// .pkg downloads: every zlib chunk is unpacked as soon as it is complete. A damaged one (the byte sum of a piece misses some damage)
// returns its start offset, so only that chunk is asked again instead of the whole package. UINT32_MAX = all fine so far.
static uint32_t firstBadChunk(Xfer &x) {
    const unsigned char *b = x.buf.data(); uint32_t got = x.got, size = (uint32_t) x.buf.size();
    if (x.vpos == 0) {
        if (got < 3) return UINT32_MAX;
        uint32_t h = 3 + (b[1] | (b[2] << 8)) + 2;
        if (h > size) return UINT32_MAX;                  // not a normal header: the final check decides
        if (got < h) return UINT32_MAX;
        x.vpos = h;
    }
    while (x.vpos + 8 <= got) {
        uint32_t cs, us; memcpy(&cs, b + x.vpos, 4); memcpy(&us, b + x.vpos + 4, 4);
        if ((unsigned long long) x.vpos + 8 + cs > size || us > (1u << 30)) return x.vpos;   // chunk header damaged
        if (x.vpos + 8 + cs > got) break;
        if (x.tmp.size() < us) x.tmp.resize(us);
        uLongf dl = us;
        if (uncompress(x.tmp.data(), &dl, b + x.vpos + 8, cs) != Z_OK || dl != us) return x.vpos;
        x.vpos += 8 + cs;
    }
    return UINT32_MAX;
}

// returns false when everything must stop (disk full); x.attempt = 0 asks for a new download (damaged in transfer)
static bool installOne(Xfer &x, int &ok, int &skipped, int &failed) {
    CatItem &it = *x.it; std::wstring name = w1252(it.name);
    Pkg pkg; std::wstring err;
    if (!parsePkg(x.buf.data(), x.buf.size(), pkg, err)) {
        if (x.attempt < 3) { postLog(name + L": damaged in transfer, downloading again"); x.attempt = -x.attempt; return true; }
        postLog(L"FAILED " + name + L": " + err + L" (3 downloads)"); failed++; return true;
    }
    for (auto &f : pkg.files) if (f.loc != 1) { postLog(L"SKIPPED " + name + L": installs into the program folder (not supported)"); skipped++; return true; }
    bool update = S.status(it) == ST_UPDATE;
    // model/site packages: one folder per package; if it exists (other variant, installed by hand) -> skip
    if (!update) {
        std::set<std::string> units;
        for (auto &f : pkg.files) {
            std::vector<std::string> parts; size_t a = 0;
            while (a <= f.rel.size()) { size_t e = f.rel.find('/', a); if (e == std::string::npos) e = f.rel.size(); parts.push_back(f.rel.substr(a, e - a)); a = e + 1; }
            size_t depth = 0;
            if (parts.size() > 2 && lower(parts[0]) == "downloaded" && lower(parts[1]) == "models") depth = 5;
            if (parts.size() > 2 && lower(parts[0]) == "downloaded" && lower(parts[1]) == "sites") depth = 4;
            if (depth && parts.size() > depth) { std::string u; for (size_t i = 0; i < depth; i++) u += (i ? "/" : "") + parts[i]; units.insert(u); }
        }
        for (auto &u : units) {
            std::wstring t = safeJoin(S.phx, u);
            if (!t.empty() && exists(t)) {
                postLog(L"skipped " + name + L": folder already exists (" + w1252(u.substr(u.find_last_of('/') + 1)) + L")");
                char v[32]; snprintf(v, 32, "%f", it.version);
                appendLine(S.skipDat, it.id + "," + v + ",");
                { std::lock_guard<std::mutex> g(S.mx); S.skipped[lower(it.id)] = it.version; }
                skipped++; return true;
            }
        }
    }
    unsigned long long need = 0; for (auto &f : pkg.files) need += f.size;
    if (freeBytes(S.phx) < 2 * need + (200ull << 20)) { postLog(L"STOPPED: not enough free disk space for " + name + L" (" + fmtBytes(need) + L")"); return false; }
    // 1) write the whole package into the staging folder, 2) move it into place: a model/site folder in one step
    //    (so an interrupted installation never leaves half a folder behind), other files one by one
    delTree(S.stage); makeDirs(S.stage);
    int wrote = 0, bad = 0;
    std::vector<std::pair<std::wstring, std::wstring>> moves;   // staged -> target (files)
    std::map<std::wstring, std::wstring> unitMoves;              // staged unit folder -> target unit folder
    for (auto &f : pkg.files) {
        std::wstring t = safeJoin(S.phx, f.rel), st = safeJoin(S.stage, f.rel);
        if (t.empty() || st.empty()) { bad++; continue; }
        if (!update && exists(t)) continue;
        if (!writeFile(st, pkg.payload.data() + f.off, f.size, true)) { bad++; continue; }
        wrote++;
        // unit folder of models/sites (Downloaded/Models/<a>/<b>/<folder>, Downloaded/Sites/<a>/<folder>)
        std::vector<std::string> parts; size_t a = 0;
        while (a <= f.rel.size()) { size_t e = f.rel.find('/', a); if (e == std::string::npos) e = f.rel.size(); parts.push_back(f.rel.substr(a, e - a)); a = e + 1; }
        size_t depth = 0;
        if (parts.size() > 2 && lower(parts[0]) == "downloaded" && lower(parts[1]) == "models") depth = 5;
        if (parts.size() > 2 && lower(parts[0]) == "downloaded" && lower(parts[1]) == "sites") depth = 4;
        std::string u; if (depth && parts.size() > depth) for (size_t i = 0; i < depth; i++) u += (i ? "/" : "") + parts[i];
        std::wstring ut = u.empty() ? L"" : safeJoin(S.phx, u);
        if (!update && !ut.empty() && !exists(ut)) unitMoves[safeJoin(S.stage, u)] = ut;
        else moves.push_back({ st, t });
    }
    if (bad) { delTree(S.stage); postLog(L"FAILED " + name + L": could not write all files"); failed++; return true; }
    for (auto &m : unitMoves) if (!moveTo(m.first, m.second, false)) bad++;
    for (auto &m : moves) if (!moveTo(m.first, m.second, update)) bad++;
    delTree(S.stage);
    if (bad) { postLog(L"FAILED " + name + L": could not move all files into place"); failed++; return true; }
    char v[32]; snprintf(v, 32, "%f", it.version);
    std::string line = it.id + "," + v + ",";
    if (!(update ? replaceLine(S.instDat, it.id, line) : appendLine(S.instDat, line))) { postLog(L"FAILED " + name + L": could not write installed.dat"); failed++; return true; }
    { std::lock_guard<std::mutex> g(S.mx); S.installed[lower(it.id)] = it.version; }
    ok++;
    wchar_t b[64]; swprintf(b, 64, L" (%d files)", wrote);
    postLog((update ? L"updated " : L"installed ") + name + b);
    return true;
}

static bool rawDone(Xfer &x, int &ok, int &failed) {
    CatItem &it = *x.it; std::wstring name = w1252(it.name);
    if (md5hex(x.buf.data(), x.buf.size()) != it.md5) {
        if (x.attempt < 3) { postLog(name + L": damaged in transfer, downloading again"); x.attempt = -x.attempt; return true; }
        postLog(L"FAILED " + name + L": damaged in transfer (3 downloads)"); failed++; return true;
    }
    if (freeBytes(it.rawTarget) < x.buf.size() + (200ull << 20)) { postLog(L"STOPPED: not enough free disk space for " + name); return false; }
    if (!writeFile(it.rawTarget, x.buf.data(), x.buf.size(), true)) { postLog(L"FAILED " + name + L": could not write " + it.rawTarget); failed++; return true; }
    postLog(L"downloaded " + name + L" (checked)"); ok++;
    return true;
}
static bool fileHasMd5(const std::wstring &p, uint32_t size, const std::string &md5) {
    HANDLE f = CreateFileW(longPath(p).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz; GetFileSizeEx(f, &sz); bool ok = false;
    if (sz.QuadPart == size) { std::vector<unsigned char> d(size); DWORD r = 0; ok = ReadFile(f, d.data(), size, &r, nullptr) && r == size && md5hex(d.data(), size) == md5; }
    CloseHandle(f); return ok;
}

static void runElevated(bool sounds, bool launcher, const bool *steps) {
    bool st = steps[0] || steps[1];
    postLog(std::wstring(L"Installing ") + (st ? L"Phoenix update, " : L"") + (sounds ? L"engine sounds, " : L"") + (launcher ? L"launcher, " : L"") + L"(Windows asks for administrator rights) ...");
    wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp); std::wstring logf = std::wstring(tmp) + L"PhoenixToolbox_elevated.log";
    DeleteFileW(logf.c_str());
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring args = L"/elevated \"" + logf + L"\"" + (sounds ? L" sounds" : L"") + (launcher ? L" launcher" : L"") + L" \"docs=" + S.phx + L"\"";
    for (int i = 0; i < 2; i++) if (steps[i]) args += L" \"step" + std::to_wstring(i) + L"=" + StepItems[i].rawTarget + L"\"";
    if (sounds) args += L" \"sndpkg=" + SoundsCache + L"\"";
    std::vector<std::string> verBefore; for (auto &d : Installs) verBefore.push_back(readVer(d));
    int before = SoundsMissing, oldBefore = LauncherOld;
    SHELLEXECUTEINFOW se = { sizeof se }; se.fMask = SEE_MASK_NOCLOSEPROCESS; se.lpVerb = L"runas"; se.lpFile = exe; se.lpParameters = args.c_str(); se.nShow = SW_HIDE;
    if (!ShellExecuteExW(&se) || !se.hProcess) { postLog(L"Not installed: administrator rights refused."); return; }
    WaitForSingleObject(se.hProcess, INFINITE); CloseHandle(se.hProcess);
    FILE *f = _wfopen(logf.c_str(), L"r, ccs=UTF-8");
    if (f) { wchar_t line[1024]; while (fgetws(line, 1024, f)) { size_t n = wcslen(line); while (n && (line[n - 1] == L'\n' || line[n - 1] == L'\r')) line[--n] = 0; postLog(line); } fclose(f); }
    Installs = findInstalls();
    SoundsMissing = 0; for (auto &d : Installs) SoundsMissing += missingSounds(d);
    countLaunchers();
    std::wstring msg; wchar_t mb[600];
    if (st) {
        for (auto &d : Installs) { std::string v = readVer(d); msg += L"Phoenix " + w1252(v) + L": " + d + L"\n"; }
        for (int i = 0; i < 2; i++) if (steps[i] && stepCount(i) == 0) DeleteFileW(StepItems[i].rawTarget.c_str());   // done everywhere
        msg += belowMin() ? L"Some Phoenix is still below 5.5.l - see the log.\n\n" : L"\n";
    }
    if (sounds) {
        if (SoundsMissing == 0) swprintf(mb, 600, L"Engine sounds installed: %d files.\nThey are used by the models that need them (for example rickp's cartoon Fokker).\n\n", before);
        else swprintf(mb, 600, L"Engine sounds: %d files could not be installed. See the log.\n\n", SoundsMissing);
        msg += mb;
    }
    if (launcher) {
        if (LauncherOld == 0) swprintf(mb, 600, L"Phoenix Launcher updated to 1.2 in %d Phoenix folder(s).\nThe old one is kept as PhoenixRC.exe.orig.", oldBefore);
        else swprintf(mb, 600, L"Phoenix Launcher: %d folder(s) could not be updated. See the log.", LauncherOld);
        msg += mb;
    }
    if (!CliLog) MessageBoxW(hWnd, msg.c_str(), L"Phoenix RC Toolbox", MB_OK | (SoundsMissing || LauncherOld || (st && belowMin()) ? MB_ICONWARNING : MB_ICONINFORMATION));
}

static void runInstall(std::vector<std::pair<CatItem *, std::string>> sel, bool sounds, bool launcher, bool any, bool runAny, const bool *stepsIn) {
    int ok = 0, skipped = 0, failed = 0; bool stop = false;
    bool steps[2] = { stepsIn[0], stepsIn[1] };
    // 1. Phoenix program files first: 3/4 -> 5.0.r files, update packages (kept in %LOCALAPPDATA% until they are used everywhere)
    std::vector<std::pair<CatItem *, std::string>> pre;
    if (any) {
        postLog(L"Upgrade to 5.0.r: downloading the original installer from the server ...");
        for (auto &it : AnyItems) pre.push_back({ &it, "Program" });
    }
    for (int i = 0; i < 2; i++) if (steps[i]) pre.push_back({ &StepItems[i], "Program" });
    delTree(AnyDir); delTree(StepDir);   // always fresh from the server, nothing kept between runs
    unsigned long long total = 0, done = 0;
    std::vector<std::pair<CatItem *, std::string>> timedOut;   // packages that got no data for about a minute: tried once more at the end
    bool serverGone = false;   // the download server stayed unreachable: no further attempts in this run
    // connect, and if the server is not there (restart, short outage) keep trying for about 2 minutes
    auto connectPatient = [&](Net &net, std::wstring &err) {
        if (net.connect(err)) return true;
        postLog(L"Download server not reachable - trying again for up to 2 minutes ...");
        auto t1 = clk::now();
        while (!Cancel && clk::now() - t1 < std::chrono::minutes(2)) {
            if (!CliLog) PostMessageW(hWnd, WM_PROGRESS, total ? (WPARAM) (done * 1000 / total) : 0, (LPARAM) new std::wstring(L"Download server not reachable - trying again ..."));
            for (int i = 0; i < 50 && !Cancel; i++) Sleep(100);   // 5 s, cancel stays possible
            if (Cancel) break;
            if (net.connect(err)) { postLog(L"Connected again."); return true; }
        }
        return false;
    };
    // countLeft: packages not downloaded when the server went away count as failed (the program updates are counted by their own check)
    auto fetch = [&](std::vector<std::pair<CatItem *, std::string>> &sel, bool countLeft) {
    total = 0; done = 0; for (auto &s : sel) total += s.first->size;
    if (!sel.empty()) {
        Net net; net.host = Host; net.port = Port; std::wstring err;
        postLog(L"Connecting to " + w1252(Host) + L" ...");
        if (serverGone || !connectPatient(net, err)) {
            postLog(L"ERROR: download server not reachable (" + err + L"). Start again later.");
            if (countLeft) { if (ok == 0 && skipped == 0 && failed == 0) failed = -1; else failed += (int) sel.size(); }
            serverGone = true; sel.clear();
        }
        size_t next = 0; std::vector<std::unique_ptr<Xfer>> act; int reconnects = 0; bool finishing = false;
        auto t0 = clk::now(); unsigned long long speedBytes = 0; auto speedT = clk::now(); double speed = 0; int finished = 0;
        // whole connection nearly stopped (all transfers share it; seen 14.12.2026: four downloads at once dropped from MB/s to a trickle
        // and never recovered): a new connection starts without RakNet's slowed-down state. Checked over 30 s windows.
        unsigned long long winBytes = 0; auto winT = clk::now(); double peakRate = 0; int slowReconnects = 0;
        auto open = [&](Xfer &x) {
            BitStream q; q.Write((unsigned char) PX_FILE_OPEN); Net::wstr(q, x.it->file); net.send(q); x.last = clk::now(); x.haveTid = false;
        };
        auto request = [&](Xfer &x) {
            BitStream q; q.Write((unsigned char) PX_FILE_DATA); q.Write(x.tid); q.Write(x.got); net.send(q); x.last = clk::now();
        };
        while (!stop && (next < sel.size() || !act.empty())) {
            if (Cancel) { postLog(L"Cancelled."); break; }
            while (!Cancel && act.size() < PARALLEL && next < sel.size()) {
                auto x = std::make_unique<Xfer>(); x->it = sel[next].first; x->top = sel[next].second; next++;
                x->buf.resize(x->it->size); open(*x); act.push_back(std::move(x));
            }
            bool lost = false;
            for (Packet *k = net.p->Receive(); k; net.p->DeallocatePacket(k), k = net.p->Receive()) {
                unsigned char id = k->data[0];
                if (id == ID_CONNECTION_LOST || id == ID_DISCONNECTION_NOTIFICATION) { lost = true; continue; }
                BitStream r(k->data, k->length, false); r.IgnoreBytes(1);
                if (id == PX_FILE_OPEN) {
                    std::string path; uint32_t tid; if (!Net::rstr(r, path) || !r.Read(tid)) continue;
                    for (auto &x : act) if (!x->haveTid && !_stricmp(x->it->file.c_str(), path.c_str())) { x->tid = tid; x->haveTid = true; x->tries = 0; request(*x); break; }
                } else if (id == PX_FILE_DATA) {
                    uint32_t tid, off, n, chk, sum = 0; if (!r.Read(tid) || !r.Read(off) || !r.Read(n)) continue;
                    Xfer *x = nullptr; for (auto &a : act) if (a->haveTid && a->tid == tid) x = a.get();
                    if (!x || off != x->got || n == 0 || (unsigned long long) off + n > x->buf.size()) continue;
                    if (!r.ReadAlignedBytes(x->buf.data() + off, n) || !r.Read(chk)) continue;
                    for (uint32_t i = 0; i < n; i++) sum += x->buf[off + i];
                    // damaged piece: ask again at once. Known block CRCs (ANY files) also catch swapped bytes the sum misses.
                    bool bad = sum != chk;
                    if (!bad && x->it->blockCrc && off % 131072 == 0 && (n == 131072 || off + n == x->buf.size()))
                        bad = crc32(0, x->buf.data() + off, n) != x->it->blockCrc[off / 131072];
                    if (bad) { if (++x->bad < 200) request(*x); continue; }   // after 200 bad pieces: timeout path
                    x->got += n; x->tries = 0; done += n; speedBytes += n; winBytes += n;
                    if (x->it->rawTarget.empty() && x->rewinds < 100) {
                        uint32_t from = firstBadChunk(*x);
                        if (from != UINT32_MAX) { postLog(w1252(x->it->name) + L": damaged block at " + std::to_wstring(from) + L", fetching just that part again"); done -= x->got - from; x->got = from; x->rewinds++; x->bad++; request(*x); continue; }
                    }
                    if (x->got >= x->buf.size()) { BitStream q; q.Write((unsigned char) PX_FILE_DONE); q.Write(x->tid); net.send(q); }
                    else request(*x);
                }
            }
            // finished downloads -> install (in the order they finish)
            for (size_t i = 0; i < act.size();) {
                Xfer &x = *act[i];
                if (x.haveTid && x.got >= x.buf.size()) {
                    if (next >= sel.size() && !CliLog) {   // last packages: moving bar until the installer is ready again
                        if (!finishing) { finishing = true; PostMessageW(hWnd, WM_BUSYBAR, 1, 0); }
                        PostMessageW(hWnd, WM_PROGRESS, 1000, (LPARAM) new std::wstring(L"Finishing - installing " + w1252(x.it->name) + L" ..."));
                    }
                    if (!(x.it->rawTarget.empty() ? installOne(x, ok, skipped, failed) : rawDone(x, ok, failed))) { stop = true; }
                    if (x.attempt < 0 && !stop && !Cancel) {         // download again
                        done -= x.got; x.attempt = 1 - x.attempt; x.got = 0; x.tries = 0; x.vpos = 0; x.rewinds = 0; open(x); i++;
                        continue;
                    }
                    finished++; act.erase(act.begin() + i);
                    for (auto &a : act) a->last = clk::now();     // installing took time, not the server
                    winBytes = 0; winT = clk::now();
                } else i++;
            }
            auto now = clk::now();
            for (size_t i = 0; i < act.size();) {
                Xfer &x = *act[i];
                if (now - x.last > std::chrono::seconds(x.haveTid ? 4 : 6)) {   // a lost reply (UDP) is asked again quickly; duplicates are ignored (offset check)
                    if (++x.tries > 15) { /* about a minute without any data */
                        postLog(L"FAILED " + w1252(x.it->name) + L": download timed out"); failed++; finished++;
                        timedOut.push_back({ x.it, x.top }); act.erase(act.begin() + i); continue;
                    }
                    // no data after 6 requests (about 24 s; a 128 KB piece needs that long only below ~5 KB/s): the server may have lost
                    // this transfer - open the file again, same position. At most twice, a dead package still fails after about a minute.
                    if (x.haveTid && x.tries % 6 == 0 && x.reopens < 2) { x.reopens++; postLog(w1252(x.it->name) + L": no data, opening it again"); open(x); }
                    else if (x.haveTid) request(x); else open(x);
                }
                i++;
            }
            bool slow = false;
            if (now - winT > std::chrono::seconds(30)) {
                double rate = winBytes / std::chrono::duration<double>(now - winT).count();
                bool waiting = false; for (auto &x : act) if (x->haveTid && x->got < x->buf.size()) waiting = true;   // opened by the server, still data to come
                // nearly nothing for 30 s although downloads wait: below 8 KB/s, or below 1/20 of the best rate of this connection
                if (waiting && (rate < 8 * 1024 || (peakRate > 200 * 1024 && rate < peakRate / 20)) && slowReconnects < 5) slow = true;
                if (rate > peakRate) peakRate = rate;
                winBytes = 0; winT = now;
            }
            if (lost || slow) {
                if (lost && ++reconnects > 20) { postLog(L"ERROR: connection lost too often, stopping."); break; }
                if (slow) { slowReconnects++; postLog(L"Downloads nearly stopped, connecting again ..."); }
                else postLog(L"Connection lost, reconnecting ...");
                if (!connectPatient(net, err)) { postLog(L"ERROR: download server not reachable (" + err + L")."); serverGone = true; break; }
                for (auto &x : act) { if (lost) x->tries = 0; open(*x); }   // continue where it stopped (new transfer, same offset); slow: keep counting, a dead package still fails
                winBytes = 0; winT = clk::now(); peakRate = 0;
            }
            if (now - speedT > std::chrono::seconds(2)) { speed = speedBytes / std::chrono::duration<double>(now - speedT).count(); speedBytes = 0; speedT = now; }
            static auto lastUi = clk::now();
            if (now - lastUi > std::chrono::milliseconds(250)) {
                lastUi = now;
                wchar_t b[300]; swprintf(b, 300, finishing ? L"Finishing - %d of %d packages done, waiting for the last ones (%ls of %ls, %ls/s) ..." : L"%d of %d packages   %ls of %ls   %ls/s", finished, (int) sel.size(), fmtBytes(done).c_str(), fmtBytes(total).c_str(), fmtBytes((unsigned long long) speed).c_str());
                if (!CliLog) PostMessageW(hWnd, WM_PROGRESS, total ? (WPARAM) (done * 1000 / total) : 0, (LPARAM) new std::wstring(b));
            }
            Sleep(1);
        }
        (void) t0;
        // stopped early (server gone, connection lost too often): say what is missing instead of a silent "0 failed"
        int left = (int) act.size() + (int) (sel.size() - next);
        if (left > 0 && !stop && !Cancel) {
            postLog(std::to_wstring(left) + L" package(s) not downloaded - start again later to continue (finished ones are kept).");
            if (countLeft) failed += left;
        }
    }
    };
    // download a list; packages that timed out get one more go at the end (new connection)
    auto fetchAll = [&](std::vector<std::pair<CatItem *, std::string>> &list, bool countLeft) {
        timedOut.clear(); fetch(list, countLeft);
        if (!timedOut.empty() && !stop && !Cancel && !serverGone && failed >= 0) {
            std::vector<std::pair<CatItem *, std::string>> again; again.swap(timedOut);
            failed -= (int) again.size();
            postLog(L"Trying " + std::to_wstring(again.size()) + L" package(s) that timed out once more ...");
            fetch(again, countLeft);
        }
    };
    if (!pre.empty()) fetchAll(pre, false);
    for (int i = 0; i < 2; i++) if (steps[i] && !fileHasMd5(StepItems[i].rawTarget, StepItems[i].size, StepItems[i].md5)) {
        postLog(L"Update to " + w1252(STEPS[i].to) + L": package not complete - start again to continue."); steps[i] = false; if (!stop && !Cancel) failed++;
    }
    if (any && !stop && !Cancel) {
        bool all = true; for (auto &it : AnyItems) if (!fileHasMd5(it.rawTarget, it.size, it.md5)) { all = false; postLog(L"Upgrade to 5.0.r: missing or damaged " + w1252(it.name)); }
        if (!all) { postLog(L"Upgrade to 5.0.r: not started (files incomplete) - start again to continue the download."); failed++; }
        else if (!runAny) postLog(L"Upgrade to 5.0.r: all files downloaded and checked (test mode: installer not started).");
        else {
            postLog(L"Upgrade to 5.0.r: starting the original Phoenix installer (ManualInstaller). Follow its steps ...");
            std::wstring exe = AnyDir + L"\\ManualInstaller.exe";
            SHELLEXECUTEINFOW se = { sizeof se }; se.fMask = SEE_MASK_NOCLOSEPROCESS; se.lpVerb = L"runas"; se.lpFile = exe.c_str(); se.lpDirectory = AnyDir.c_str(); se.nShow = SW_SHOWNORMAL;
            if (!ShellExecuteExW(&se) || !se.hProcess) { postLog(L"Upgrade to 5.0.r: installer not started (administrator rights refused)."); failed++; }
            else {
                WaitForSingleObject(se.hProcess, INFINITE); CloseHandle(se.hProcess);
                auto stillOld = findInstalls(true); Installs = findInstalls();
                for (auto &d : Installs) { std::string v = readVer(d); if (!v.empty()) postLog(L"Phoenix " + w1252(v) + L" now in " + d); }
                if (stillOld.size() < OldInstalls.size()) postLog(L"Upgrade to 5.0.r done.");
                else postLog(L"Upgrade to 5.0.r: the old installation is still there (installer cancelled?).");
                OldInstalls = stillOld; countLaunchers();
            }
        }
    }
    // 2. everything that needs administrator rights in one go: update steps (5.5.l, then 6.0.i), launcher, engine sounds
    if (!stop && !Cancel && (steps[0] || steps[1] || sounds || launcher)) {
        while (runAny && phoenixRunning()) {   // the Phoenix installer starts the launcher at its end: it must not run while files are replaced
            postLog(L"Phoenix is running - please close it (launcher and simulator) to continue.");
            if (CliLog || MessageBoxW(hWnd, L"Phoenix RC is running (the Phoenix installer starts it at its end).\n\nPlease close Phoenix completely, then press Retry.\n"
                                            L"Cancel skips the update.", L"Phoenix RC Toolbox", MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY) {
                postLog(L"Update skipped: Phoenix was still running."); steps[0] = steps[1] = false; sounds = launcher = false; failed++; break;
            }
        }
    }
    if (!stop && !Cancel && sounds) {   // engine sounds: download (or take the copy from last time) before asking for administrator rights
        std::wstring err;
        if (!fetchSounds(err)) { postLog(L"Engine sounds NOT installed: " + err); sounds = false; failed++; }
    }
    if (!stop && !Cancel && (steps[0] || steps[1] || sounds || launcher)) {
        if (runAny) runElevated(sounds, launcher, steps);
        else postLog(L"Test mode: elevated part not started.");
    }
    if (runAny) { delTree(AnyDir); delTree(StepDir); }
    // 3. models, schemes, sites ... only when every Phoenix found is at least 5.5.l
    if (!sel.empty() && !stop && !Cancel) {
        if (belowMin()) {
            postLog(Installs.empty() && OldInstalls.empty() ? L"Downloads NOT installed: no Phoenix installation found (needs Phoenix 5.5.l or newer)."
                                                             : L"Downloads NOT installed: Phoenix must first be updated to at least 5.5.l (tick \"Update Phoenix to 5.5.l\").");
            for (auto &d : Installs) postLog(L"  Phoenix " + w1252(readVer(d)) + L": " + d);
            for (auto &d : OldInstalls) postLog(L"  Phoenix 3/4: " + d);
            if (failed >= 0) failed++;
        } else fetchAll(sel, true);
    }
    wchar_t b[300];
    if (failed < 0) swprintf(b, 300, L"Nothing installed.");
    else swprintf(b, 300, L"%ls: %d installed, %d skipped, %d failed.%ls", Cancel ? L"Cancelled" : L"Done", ok, skipped, failed,
                       stop ? L" STOPPED (disk space)." : Cancel ? L" Unfinished downloads were discarded; start again to continue." : L"");
    postLog(b);
    if (!CliLog) PostMessageW(hWnd, WM_FINISHED, 0, (LPARAM) new std::wstring(b));
}

// ================================================================ worker: install Phoenix itself (no Phoenix found)
static void progress(unsigned long long done, unsigned long long total, const std::wstring &what) {
    static auto last = std::chrono::steady_clock::now();
    auto now = std::chrono::steady_clock::now();
    if (done < total && now - last < std::chrono::milliseconds(250)) return;
    last = now;
    if (!CliLog) PostMessageW(hWnd, WM_PROGRESS, total ? (WPARAM) (done * 1000 / total) : 0,
                              (LPARAM) new std::wstring(what + L"   " + fmtBytes(done) + L" of " + fmtBytes(total)));
}
// HTTPS GET into a file, with progress and cancel
// needFree: free disk space required for the download (0: room for a Phoenix setup zip, unpacked and installed)
// sha256 (optional): the download must have exactly this SHA-256, checked while it arrives
static bool httpGet(const wchar_t *host, const wchar_t *path, const std::wstring &file, const std::wstring &label, std::wstring &err, unsigned long long needFree = 0,
                    const char *sha256 = nullptr) {
    HINTERNET ses = WinHttpOpen(L"Phoenix RC Toolbox", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) {   // older than Windows 8.1 (no automatic proxy): WinHTTP there offers only TLS 1.0 unless asked; most sites need TLS 1.2
        ses = WinHttpOpen(L"Phoenix RC Toolbox", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        DWORD tls = 0x800 /*TLS1_2*/ | 0x200 /*TLS1_1*/ | 0x80 /*TLS1*/;
        if (ses && !WinHttpSetOption(ses, WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof tls))   // fails on Windows 7 without update KB3140245
            postLog(L"Note: this Windows cannot use TLS 1.2 for downloads (Windows 7: install update KB3140245).");
    }
    HINTERNET con = ses ? WinHttpConnect(ses, host, INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    bool ok = false; HANDLE f = INVALID_HANDLE_VALUE;
    auto done = [&](const std::wstring &e) { err = e; };
    if (!req || !WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(req, nullptr)) {
        wchar_t b[100]; swprintf(b, 100, L"cannot reach %ls (error %lu)", host, GetLastError()); done(b);
    } else {
        DWORD status = 0, sl = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sl, WINHTTP_NO_HEADER_INDEX);
        wchar_t lenTxt[32] = L"0"; DWORD ll = sizeof lenTxt;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, lenTxt, &ll, WINHTTP_NO_HEADER_INDEX);
        unsigned long long total = _wcstoui64(lenTxt, nullptr, 10), got = 0;
        if (total && !needFree) needFree = total * 3 + (total > (100u << 20) ? (4ull << 30) : 0);
        if (status != 200) { wchar_t b[100]; swprintf(b, 100, L"server answered %lu", status); done(b); }
        else if (total && freeBytes(file) < needFree) done(L"not enough free disk space (needs about " + fmtBytes(needFree) + L")");
        else if ((f = CreateFileW(longPath(file).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)) == INVALID_HANDLE_VALUE) done(L"cannot write " + file);
        else {
            std::vector<char> buf(1 << 20); ok = true;
            BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE hh = nullptr;
            if (sha256 && (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0 || BCryptCreateHash(alg, &hh, nullptr, 0, nullptr, 0, 0) != 0)) {
                ok = false; done(L"cannot check the download (SHA-256 not available)");
            }
            for (; ok;) {
                if (Cancel) { ok = false; done(L"cancelled"); break; }
                DWORD n = 0;
                if (!WinHttpReadData(req, buf.data(), (DWORD) buf.size(), &n)) { ok = false; done(L"download interrupted"); break; }
                if (n == 0) break;
                DWORD w = 0; if (!WriteFile(f, buf.data(), n, &w, nullptr) || w != n) { ok = false; done(L"cannot write " + file); break; }
                if (hh) BCryptHashData(hh, (PUCHAR) buf.data(), n, 0);
                got += n; progress(got, total, label);
            }
            if (ok && total && got != total) { ok = false; done(L"download incomplete"); }
            if (hh) {
                unsigned char out[32] = {}; BCryptFinishHash(hh, out, 32, 0); BCryptDestroyHash(hh);
                std::string hex; char t[3]; for (unsigned char c : out) { snprintf(t, 3, "%02x", c); hex += t; }
                if (ok && hex != sha256) { ok = false; done(L"the download is damaged or not the expected file (SHA-256) - nothing was started"); }
            }
            if (alg) BCryptCloseAlgorithmProvider(alg, 0);
            CloseHandle(f);
        }
    }
    if (req) WinHttpCloseHandle(req); if (con) WinHttpCloseHandle(con); if (ses) WinHttpCloseHandle(ses);
    return ok;
}
// engine sounds: the copy from last time if it is still the right one, else download it from www.flugsimulatoren.ch and check it
static bool fetchSounds(std::wstring &err) {
    std::vector<unsigned char> buf;
    if (readSoundsFile(SoundsCache, buf, err)) { postLog(L"Engine sounds: using the package downloaded earlier (checked)."); return true; }
    std::wstring part = SoundsCache + L".part";
    postLog(std::wstring(L"Engine sounds: downloading ") + fmtBytes(SOUNDS_SIZE) + L" from https://" + SOUNDS_HOST + SOUNDS_PATH + L" ...");
    if (!httpGet(SOUNDS_HOST, SOUNDS_PATH, part, L"Downloading engine sounds", err, SOUNDS_SIZE + (100ull << 20))) { DeleteFileW(longPath(part).c_str()); return false; }
    if (!readSoundsFile(part, buf, err)) { DeleteFileW(longPath(part).c_str()); return false; }
    buf.clear();
    if (!MoveFileExW(longPath(part).c_str(), longPath(SoundsCache).c_str(), MOVEFILE_REPLACE_EXISTING)) { DeleteFileW(longPath(part).c_str()); err = L"cannot write " + SoundsCache; return false; }
    postLog(L"Engine sounds: download complete (checked).");
    return true;
}
static bool httpDownload(const SetupZip &z, const std::wstring &file, std::wstring &err) {
    return httpGet(z.host, z.path, file, std::wstring(L"Downloading Phoenix ") + z.ver, err, 0, z.sha256);
}
// minimal zip reader (stored/deflate, no zip64): extracts everything below dir, checks every CRC
static bool unzipAll(const std::wstring &zip, const std::wstring &dir, std::wstring &err) {
    HANDLE f = CreateFileW(longPath(zip).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { err = L"cannot open " + zip; return false; }
    auto readAt = [&](unsigned long long off, void *b, DWORD n) {
        LARGE_INTEGER li; li.QuadPart = (LONGLONG) off; DWORD r = 0;
        return SetFilePointerEx(f, li, nullptr, FILE_BEGIN) && ReadFile(f, b, n, &r, nullptr) && r == n;
    };
    LARGE_INTEGER sz; GetFileSizeEx(f, &sz); unsigned long long size = (unsigned long long) sz.QuadPart;
    std::vector<unsigned char> tail((size_t) (size < 70000 ? size : 70000));
    bool ok = readAt(size - tail.size(), tail.data(), (DWORD) tail.size());
    long eocd = -1; for (long i = (long) tail.size() - 22; ok && i >= 0; i--) if (!memcmp(&tail[i], "PK\x05\x06", 4)) { eocd = i; break; }
    if (eocd < 0) { CloseHandle(f); err = L"not a zip file"; return false; }
    auto u16 = [](const unsigned char *p) { return (unsigned) (p[0] | (p[1] << 8)); };
    auto u32 = [](const unsigned char *p) { return (uint32_t) (p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t) p[3] << 24)); };
    unsigned count = u16(&tail[eocd + 10]); uint32_t cdSize = u32(&tail[eocd + 12]), cdOff = u32(&tail[eocd + 16]);
    std::vector<unsigned char> cd(cdSize);
    if (!readAt(cdOff, cd.data(), cdSize)) { CloseHandle(f); err = L"zip directory damaged"; return false; }
    unsigned long long totalOut = 0, doneOut = 0;
    for (size_t p = 0, i = 0; i < count && p + 46 <= cd.size(); i++) { totalOut += u32(&cd[p + 24]); p += 46 + u16(&cd[p + 28]) + u16(&cd[p + 30]) + u16(&cd[p + 32]); }
    std::vector<unsigned char> in, out;
    for (size_t p = 0, i = 0; i < count; i++) {
        if (Cancel) { err = L"cancelled"; ok = false; break; }
        if (p + 46 > cd.size() || u32(&cd[p]) != 0x02014b50) { err = L"zip directory damaged"; ok = false; break; }
        unsigned method = u16(&cd[p + 10]); uint32_t crc = u32(&cd[p + 16]), csize = u32(&cd[p + 20]), usize = u32(&cd[p + 24]);
        unsigned nlen = u16(&cd[p + 28]), elen = u16(&cd[p + 30]), clen = u16(&cd[p + 32]); uint32_t loff = u32(&cd[p + 42]);
        std::string name((const char *) &cd[p + 46], nlen); p += 46 + nlen + elen + clen;
        for (char &c : name) if (c == '\\') c = '/';
        bool isDir = !name.empty() && name.back() == '/';
        if (isDir) name.pop_back();
        std::wstring target = name.empty() ? dir : safeJoin(dir, name);
        if (target.empty()) { err = L"unsafe path in zip: " + w1252(name); ok = false; break; }
        if (isDir) { makeDirs(target); continue; }
        unsigned char lh[30];
        if (!readAt(loff, lh, 30) || u32(lh) != 0x04034b50) { err = L"zip damaged at " + w1252(name); ok = false; break; }
        in.resize(csize); out.resize(usize);
        if (csize && !readAt(loff + 30 + u16(lh + 26) + u16(lh + 28), in.data(), csize)) { err = L"zip damaged at " + w1252(name); ok = false; break; }
        if (method == 0) { if (csize != usize) { err = L"zip damaged at " + w1252(name); ok = false; break; } out = in; }
        else if (method == 8) {
            z_stream zs = {}; inflateInit2(&zs, -15);
            zs.next_in = in.data(); zs.avail_in = csize; zs.next_out = out.data(); zs.avail_out = usize;
            int r = inflate(&zs, Z_FINISH); inflateEnd(&zs);
            if (r != Z_STREAM_END || zs.total_out != usize) { err = L"zip damaged at " + w1252(name); ok = false; break; }
        } else { err = L"unsupported zip compression"; ok = false; break; }
        if (crc32(0, out.data(), usize) != crc) { err = L"damaged file in the download: " + w1252(name); ok = false; break; }
        if (!writeFile(target, out.data(), usize, true)) { err = L"cannot write " + target; ok = false; break; }
        doneOut += usize; progress(doneOut, totalOut, L"Unpacking");
    }
    CloseHandle(f);
    return ok;
}
static bool runningFrom(const std::wstring &dir) {   // any process started from below dir (setup.exe and its helpers)
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); if (s == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe = { sizeof pe }; bool run = false;
    for (BOOL ok = Process32FirstW(s, &pe); ok && !run; ok = Process32NextW(s, &pe)) {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID); if (!h) continue;
        wchar_t path[MAX_PATH * 2]; DWORD n = MAX_PATH * 2;
        if (QueryFullProcessImageNameW(h, 0, path, &n) && !_wcsnicmp(path, dir.c_str(), dir.size())) run = true;
        CloseHandle(h);
    }
    CloseHandle(s); return run;
}
static void rescan();
static void installPhoenix(int which, bool runSetup = true) {
    const SetupZip &z = SETUPS[which];
    std::wstring zip = SetupDir + L"\\" + z.folder + L".zip", err; bool ok = false;
    delTree(SetupDir); makeDirs(SetupDir);
    postLog(std::wstring(L"Downloading Phoenix ") + z.ver + L" from https://" + z.host + z.path + L" ...");
    if (!httpDownload(z, zip, err)) postLog(L"Phoenix " + std::wstring(z.ver) + L" NOT installed: " + err);
    else {
        postLog(L"Download complete and checked (SHA-256). Unpacking (every file is checked) ...");
        if (!unzipAll(zip, SetupDir, err)) postLog(L"Phoenix " + std::wstring(z.ver) + L" NOT installed: " + err);
        else {
            DeleteFileW(longPath(zip).c_str());
            if (!runSetup) {   // test mode: report what was unpacked
                std::wstring ver = SetupDir + L"\\" + z.folder + L"\\files\\#INSTALL";
                postLog(L"Test mode: unpacked, setup.exe " + std::wstring(exists(SetupDir + L"\\" + z.folder + L"\\setup.exe") ? L"found" : L"MISSING") +
                        L", PhoenixRC.ver = " + w1252(readVer(ver)) + L" (not started)");
                delTree(SetupDir); return;
            }
            std::wstring exe = SetupDir + L"\\" + z.folder + L"\\setup.exe", wd = SetupDir + L"\\" + z.folder;
            postLog(L"Starting the Phoenix installer. Follow its steps (the text says V5.5 - it installs " + std::wstring(z.ver) + L") ...");
            if (!CliLog) PostMessageW(hWnd, WM_PROGRESS, 1000, (LPARAM) new std::wstring(L"Phoenix installer running - follow its steps ..."));
            SHELLEXECUTEINFOW se = { sizeof se }; se.fMask = SEE_MASK_NOCLOSEPROCESS; se.lpVerb = L"runas"; se.lpFile = exe.c_str(); se.lpDirectory = wd.c_str(); se.nShow = SW_SHOWNORMAL;
            if (!ShellExecuteExW(&se) || !se.hProcess) postLog(L"Phoenix installer not started (administrator rights refused?).");
            else {
                WaitForSingleObject(se.hProcess, INFINITE); CloseHandle(se.hProcess);
                while (runningFrom(SetupDir)) Sleep(1000);   // helpers started by setup.exe
                ok = true;
            }
        }
    }
    delTree(SetupDir);
    if (ok) postLog(L"Phoenix installer finished. Looking for Phoenix again ...");
    rescan();
    if (!CliLog) PostMessageW(hWnd, WM_FINISHED, 0, (LPARAM) new std::wstring(ok ? L"Phoenix installer finished." : L"Phoenix was not installed - see the log."));
}

// ================================================================ BugfixPatcher (latest GitHub release, started for the user)
static std::wstring findFile(const std::wstring &dir, const std::wstring &prefix, const std::wstring &ext, int depth) {
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd); std::wstring hit;
    if (h == INVALID_HANDLE_VALUE) return hit;
    do {
        std::wstring n = fd.cFileName; if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { if (depth > 0 && hit.empty()) hit = findFile(dir + L"\\" + n, prefix, ext, depth - 1); }
        else if (n.size() > ext.size() && !_wcsnicmp(n.c_str(), prefix.c_str(), prefix.size()) && !_wcsicmp(n.c_str() + n.size() - ext.size(), ext.c_str())) hit = dir + L"\\" + n;
    } while (hit.empty() && FindNextFileW(h, &fd));
    FindClose(h); return hit;
}
// The patcher window itself is the BugfixPatcher's own code (../PhoenixD3D9Fix/patcher.c, built in with -DPATCHER_EMBED); it runs in an
// elevated instance of this program (/bugfix <dll>). The fix DLL (X3DAudio1_7.dll 2.8, signed, from the BugfixPatcher 1.1 release) is built in too
// (resource FIX_DLL) and written to PatchDir for that instance.
static void openPatcher(bool start) {
    delTree(PatchDir); makeDirs(PatchDir);
    std::wstring dll = PatchDir + L"\\X3DAudio1_7.dll", err;
    HRSRC r = FindResourceW(nullptr, L"FIX_DLL", MAKEINTRESOURCEW(10)); HGLOBAL g = r ? LoadResource(nullptr, r) : nullptr;
    const void *d = g ? LockResource(g) : nullptr; DWORD n = r ? SizeofResource(nullptr, r) : 0; bool ok = false;
    HANDLE f = d && n ? CreateFileW(dll.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr) : INVALID_HANDLE_VALUE;
    if (f != INVALID_HANDLE_VALUE) { DWORD w = 0; ok = WriteFile(f, d, n, &w, nullptr) && w == n; CloseHandle(f); }
    if (!ok || !exists(dll)) postLog(L"Bugfix Patcher NOT opened: cannot write the fix DLL to " + dll + L" (blocked by a virus scanner?)");
    else if (!start) postLog(L"Test mode: fix DLL ready: " + dll);
    else {
        postLog(L"Bugfix Patcher open (administrator rights needed) - choose the fixes, press Apply, then close it.");
        if (!CliLog) PostMessageW(hWnd, WM_PROGRESS, 1000, (LPARAM) new std::wstring(L"Bugfix Patcher open - choose the fixes, press Apply, then close it ..."));
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring args = L"/bugfix \"" + dll + L"\"";
        SHELLEXECUTEINFOW se = { sizeof se }; se.fMask = SEE_MASK_NOCLOSEPROCESS; se.lpVerb = L"runas"; se.lpFile = exe; se.lpParameters = args.c_str(); se.nShow = SW_SHOWNORMAL;
        if (!ShellExecuteExW(&se) || !se.hProcess) postLog(L"Bugfix Patcher not opened (administrator rights refused?).");
        else { WaitForSingleObject(se.hProcess, INFINITE); CloseHandle(se.hProcess); postLog(L"Bugfix Patcher closed."); }
    }
    delTree(PatchDir);
    if (!CliLog) PostMessageW(hWnd, WM_FINISHED, 0, (LPARAM) new std::wstring(L"Bugfix Patcher closed."));
}

// ================================================================ worker: PhoenixEmu on/off
static const wchar_t *EMU_LINK = L"Phoenix RC (Emu).lnk";
// the Emu files are built in (resources EMU_LAUNCHER, EMU_DLL); written to EmuDir for the elevated part
static bool emuExtract(std::wstring &err) {
    delTree(EmuDir); makeDirs(EmuDir);
    for (auto r : { std::make_pair(L"EMU_LAUNCHER", L"launcher.exe"), std::make_pair(L"EMU_DLL", L"phnxdll.dll") }) {
        HRSRC h = FindResourceW(nullptr, r.first, MAKEINTRESOURCEW(10)); HGLOBAL g = h ? LoadResource(nullptr, h) : nullptr;
        const void *d = g ? LockResource(g) : nullptr; DWORD n = h ? SizeofResource(nullptr, h) : 0;
        std::wstring p = EmuDir + L"\\" + r.second; HANDLE f;
        if (!d || !n || (f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)) == INVALID_HANDLE_VALUE) { err = L"cannot write " + p; return false; }
        DWORD w = 0; BOOL ok = WriteFile(f, d, n, &w, nullptr) && w == n; CloseHandle(f);
        if (!ok) { err = L"cannot write " + p + L" (blocked by a virus scanner?)"; return false; }
    }
    if (!exists(EmuDir + L"\\launcher.exe") || !exists(EmuDir + L"\\phnxdll.dll")) { err = L"the Emu files were removed right away (virus scanner?)"; return false; }
    return true;
}
static void emuShortcuts(const std::wstring &dir, bool make) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::wstring lau = dir + L"\\launcher.exe";
    for (int c : { CSIDL_DESKTOPDIRECTORY, CSIDL_COMMON_DESKTOPDIRECTORY }) {   // remove old ones pointing to this launcher
        std::wstring d = knownFolder(c); WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((d + L"\\*.lnk").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            std::wstring p = d + L"\\" + fd.cFileName; IShellLinkW *sl = nullptr; IPersistFile *pf = nullptr; wchar_t t[MAX_PATH] = L"";
            if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void **) &sl))) {
                if (SUCCEEDED(sl->QueryInterface(IID_IPersistFile, (void **) &pf))) { if (SUCCEEDED(pf->Load(p.c_str(), STGM_READ))) sl->GetPath(t, MAX_PATH, nullptr, SLGP_RAWPATH); pf->Release(); }
                sl->Release();
            }
            if (!_wcsicmp(t, lau.c_str()) && DeleteFileW(p.c_str())) postLog(L"Shortcut removed: " + p);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (make) {
        IShellLinkW *sl = nullptr; IPersistFile *pf = nullptr;
        std::wstring p = knownFolder(CSIDL_DESKTOPDIRECTORY) + L"\\" + EMU_LINK;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void **) &sl))) {
            sl->SetPath(lau.c_str()); sl->SetWorkingDirectory(dir.c_str()); sl->SetIconLocation((dir + L"\\PhoenixRC.exe").c_str(), 0);
            sl->SetDescription(L"Phoenix RC with the Emu (any joystick / transmitter instead of the Phoenix interface)");
            if (SUCCEEDED(sl->QueryInterface(IID_IPersistFile, (void **) &pf))) { if (SUCCEEDED(pf->Save(p.c_str(), TRUE))) postLog(L"Desktop shortcut created: " + p); pf->Release(); }
            sl->Release();
        }
    }
    CoUninitialize();
}
static void emuWorker(std::wstring dir, bool on, bool shortcut, bool test) {
    std::wstring err, src; bool ok = true;
    if (on) {
        if (!emuExtract(err)) { postLog(L"Emu NOT enabled: " + err); ok = false; }
        else { src = EmuDir; if (test) { postLog(L"Test mode: Emu files ready in " + src); delTree(EmuDir); return; } }
    }
    if (ok) {
        wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp); std::wstring logf = std::wstring(tmp) + L"PhoenixToolbox_emu.log";
        DeleteFileW(logf.c_str());
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring args = L"/emu \"" + logf + L"\" " + (on ? L"on" : L"off") + L" \"" + dir + L"\"" + (on ? L" \"" + src + L"\"" : L"");
        SHELLEXECUTEINFOW se = { sizeof se }; se.fMask = SEE_MASK_NOCLOSEPROCESS; se.lpVerb = L"runas"; se.lpFile = exe; se.lpParameters = args.c_str(); se.nShow = SW_HIDE;
        if (!ShellExecuteExW(&se) || !se.hProcess) { postLog(L"Emu: administrator rights refused - nothing changed."); ok = false; }
        else {
            WaitForSingleObject(se.hProcess, INFINITE); DWORD rc = 1; GetExitCodeProcess(se.hProcess, &rc); CloseHandle(se.hProcess); ok = rc == 0;
            FILE *f = _wfopen(logf.c_str(), L"r, ccs=UTF-8");
            if (f) { wchar_t line[1024]; while (fgetws(line, 1024, f)) { size_t n = wcslen(line); while (n && (line[n - 1] == L'\n' || line[n - 1] == L'\r')) line[--n] = 0; postLog(line); } fclose(f); }
            DeleteFileW(logf.c_str());
        }
        if (ok) { emuCompat(HKEY_CURRENT_USER, dir + L"\\launcher.exe", on); emuShortcuts(dir, on && shortcut); }
    }
    delTree(EmuDir);
    if (ok && on) postLog(L"Start Phoenix with " + std::wstring(shortcut ? L"the desktop shortcut \"Phoenix RC (Emu)\"" : L"launcher.exe in the Phoenix folder") +
                          L": choose your joystick / transmitter, then \"Run Phoenix\".");
    rescan();
    if (!CliLog) PostMessageW(hWnd, WM_FINISHED, 0, (LPARAM) new std::wstring(ok ? (on ? L"Emu enabled." : L"Emu disabled.") : L"Emu not changed - see the log."));
}

// ================================================================ worker: uninstall Phoenix
static void uninstallPhoenix(bool archive) {
    bool ok = true; std::wstring err;
    std::vector<std::wstring> dirs = Installs; for (auto &d : OldInstalls) dirs.push_back(d);
    {   // also the usual folder when only leftovers of an old version are in it
        std::wstring pf = knownFolder(CSIDL_PROGRAM_FILESX86) + L"\\PhoenixRC"; bool have = false;
        for (auto &d : dirs) if (!_wcsicmp(d.c_str(), pf.c_str())) have = true;
        if (!have && exists(pf + L"\\PhoenixRC.exe")) dirs.push_back(pf);
    }
    std::wstring settings = S.phx + L"\\Settings";
    if (archive && exists(settings)) {
        SYSTEMTIME t; GetLocalTime(&t); wchar_t nm[100];
        swprintf(nm, 100, L"\\PhoenixRC_Settings_%04d-%02d-%02d_%02d%02d.zip", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
        std::wstring zip = knownFolder(CSIDL_DESKTOPDIRECTORY) + nm; int n = 0;
        postLog(L"Archiving the settings to " + zip + L" ...");
        if (!zipFolder(settings, zip, "Settings/", n, err)) { postLog(L"Uninstall STOPPED, nothing removed: settings archive failed - " + err); ok = false; }
        else postLog(L"Settings archived: " + std::to_wstring(n) + L" files. To restore: unzip into Documents\\PhoenixRC after installing Phoenix again.");
    } else if (archive) postLog(L"No settings folder found - nothing to archive.");
    std::wstring builder = knownFolder(CSIDL_PERSONAL) + L"\\PhoenixBuilder";   // the user's own Phoenix Builder work (schemes)
    if (ok && archive && hasAnyFile(builder, 6)) {
        SYSTEMTIME t; GetLocalTime(&t); wchar_t nm[100];
        swprintf(nm, 100, L"\\PhoenixBuilder_%04d-%02d-%02d_%02d%02d.zip", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
        std::wstring zip = knownFolder(CSIDL_DESKTOPDIRECTORY) + nm; int n = 0;
        if (!zipFolder(builder, zip, "PhoenixBuilder/", n, err)) { postLog(L"Uninstall STOPPED, nothing removed: Phoenix Builder archive failed - " + err); ok = false; }
        else postLog(L"Phoenix Builder files archived: " + std::to_wstring(n) + L" files in " + zip);
    }
    if (ok) {
        postLog(L"Removing Phoenix (Windows asks for administrator rights) ...");
        wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp); std::wstring logf = std::wstring(tmp) + L"PhoenixToolbox_uninstall.log";
        DeleteFileW(logf.c_str());
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring args = L"/uninstall \"" + logf + L"\""; for (auto &d : dirs) args += L" \"" + d + L"\"";
        args += L" \"+" + knownFolder(CSIDL_APPDATA) + L"\\PhoenixRC\"";   // its Uninstall.exe has a start menu entry
        SHELLEXECUTEINFOW se = { sizeof se }; se.fMask = SEE_MASK_NOCLOSEPROCESS; se.lpVerb = L"runas"; se.lpFile = exe; se.lpParameters = args.c_str(); se.nShow = SW_HIDE;
        if (!ShellExecuteExW(&se) || !se.hProcess) { postLog(L"Uninstall cancelled: administrator rights refused. Nothing removed."); ok = false; }
        else {
            WaitForSingleObject(se.hProcess, INFINITE); CloseHandle(se.hProcess);
            FILE *f = _wfopen(logf.c_str(), L"r, ccs=UTF-8");
            if (f) { wchar_t line[1024]; while (fgetws(line, 1024, f)) { size_t n = wcslen(line); while (n && (line[n - 1] == L'\n' || line[n - 1] == L'\r')) line[--n] = 0; postLog(line); } fclose(f); }
            // the user's own part: documents, roaming data, virtual store, own shortcuts, own uninstall entries
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            auto L = [](const std::wstring &s) { postLog(s); };
            std::vector<std::wstring> userDirs = { S.phx, knownFolder(CSIDL_APPDATA) + L"\\PhoenixRC" };
            for (auto &d : dirs) { size_t c = d.find(L":\\"); if (c != std::wstring::npos) userDirs.push_back(knownFolder(CSIDL_LOCAL_APPDATA) + L"\\VirtualStore" + d.substr(c + 1)); }
            { size_t n = userDirs.size(); for (size_t i = 0; i < n; i++) userDirs.push_back(userDirs[i] + L"_backup"); }   // setup backups
            userDirs.push_back(builder); userDirs.push_back(knownFolder(CSIDL_PERSONAL) + L"\\PhoenixTemp");   // left by the Phoenix setup
            for (auto &d : userDirs) if (exists(d)) { delTree(d); postLog(exists(d) ? L"Could not remove everything in " + d : L"Removed " + d); }
            for (const wchar_t *f : { L"PhoenixLauncher.log", L"PhoenixManualInstaller.log" }) {
                std::wstring p = knownFolder(CSIDL_PERSONAL) + L"\\" + f;
                if (exists(p) && DeleteFileW(p.c_str())) postLog(L"Removed " + p);
            }
            { std::vector<std::wstring> all = dirs; all.push_back(knownFolder(CSIDL_APPDATA) + L"\\PhoenixRC");
              for (int c : { CSIDL_PROGRAMS, CSIDL_DESKTOPDIRECTORY }) removeShortcuts(knownFolder(c), all, 2, L); }
            removeUninstallEntries(HKEY_CURRENT_USER, false, dirs, L);
            CoUninitialize();
            DeleteFileW(S.skipDat.c_str()); S.installed.clear(); S.skipped.clear();
        }
    }
    rescan();
    if (!CliLog) PostMessageW(hWnd, WM_FINISHED, 0, (LPARAM) new std::wstring(ok ? L"Phoenix removed." : L"Phoenix was not removed - see the log."));
}

// ================================================================ window
// The tree shows one stage at a time:
//   no Phoenix found       -> only a hint + button "Download Phoenix RC"
//   Phoenix 3/4 or < 5.5.l -> only the updaters (3/4 -> 5.0.r, 5.x -> 5.5.l, optional 6.0.i)
//   all Phoenix >= 5.5.l   -> downloads, engine sounds, launcher (+ optional 6.0.i)
static void clearHandles(CatFolder &f) { f.h = nullptr; for (auto &k : f.kids) clearHandles(*k); }
static HTREEITEM addPlain(const std::wstring &text) {   // line without checkbox
    TVINSERTSTRUCTW ins = {}; ins.hParent = TVI_ROOT; ins.hInsertAfter = TVI_LAST;
    ins.item.mask = TVIF_TEXT | TVIF_STATE; ins.item.pszText = (LPWSTR) text.c_str();
    ins.item.stateMask = TVIS_STATEIMAGEMASK; ins.item.state = INDEXTOSTATEIMAGEMASK(0);
    HTREEITEM h = TreeView_InsertItem(hTree, &ins);
    TVITEMW tv = {}; tv.mask = TVIF_STATE; tv.hItem = h; tv.stateMask = TVIS_STATEIMAGEMASK; tv.state = INDEXTOSTATEIMAGEMASK(0); TreeView_SetItem(hTree, &tv);
    return h;
}
static HTREEITEM addCheck(const std::wstring &text, bool on) {
    TVINSERTSTRUCTW ins = {}; ins.hParent = TVI_ROOT; ins.hInsertAfter = TVI_LAST;
    ins.item.mask = TVIF_TEXT | TVIF_PARAM; ins.item.pszText = (LPWSTR) text.c_str(); ins.item.lParam = 0;
    HTREEITEM h = TreeView_InsertItem(hTree, &ins);
    if (on) TreeView_SetCheckState(hTree, h, TRUE);
    return h;
}
extern "C" int bugfix_patcher_main(HINSTANCE inst, const wchar_t *dllpath, PWSTR cmd, int show);   // ../PhoenixD3D9Fix/patcher.c
static bool patcherFits() {   // the BugfixPatcher is made for 5.5.l and 6.0.i
    for (auto &d : Installs) { std::string v = readVer(d); if (v == "5.5.l" || v == "6.0.i") return true; }
    return false;
}
static const wchar_t *SERVER_DOWN = L"Download server not reachable - Phoenix updates, models, schemes and sites are not available right now. "
                                    L"Check your internet connection and start the Toolbox again later.";
static void buildTree() {
    InCheck = true;
    SendMessageW(hTree, WM_SETREDRAW, FALSE, 0);
    TreeView_DeleteAllItems(hTree);
    for (auto &t : Root.kids) clearHandles(*t);
    hSoundsItem = hLauncherItem = hAnyItem = hStepItem[0] = hStepItem[1] = nullptr;
    bool none = Installs.empty() && OldInstalls.empty();
    for (HWND b : hSetupBtn) ShowWindow(b, none ? SW_SHOW : SW_HIDE);
    ShowWindow(hUninstall, none ? SW_HIDE : SW_SHOW);
    ShowWindow(hBugfix, !none && patcherFits() ? SW_SHOW : SW_HIDE);
    ShowWindow(hEmu, Installs.empty() ? SW_HIDE : SW_SHOW);   // the BugfixPatcher is made for 5.5.l and 6.0.i
    ShowWindow(hNoPhoenix, none ? SW_SHOW : SW_HIDE);   // text with a clickable link instead of the tree
    ShowWindow(hTree, none ? SW_HIDE : SW_SHOW);
    if (none) {
    } else if (belowMin()) {
        for (auto &d : OldInstalls) addPlain(L"Phoenix 3/4 found: " + d);
        for (auto &d : Installs) { std::string v = readVer(d); addPlain(L"Phoenix " + (v.empty() ? std::wstring(L"?") : w1252(v)) + L" found: " + d); }
        if (!CatalogOk) addPlain(SERVER_DOWN);
        else {
            if (!OldInstalls.empty()) hAnyItem = addCheck(anyLabel(), true);
            if (stepCount(0) || !OldInstalls.empty()) hStepItem[0] = addCheck(stepLabel(0), true);
            if (stepCount(1) || hStepItem[0]) hStepItem[1] = addCheck(stepLabel(1), false);
        }
        addPlain(L"Models, schemes, sites, engine sounds and the launcher are offered as soon as Phoenix is at least 5.5.l.");
    } else {
        for (auto &d : Installs) addPlain(L"Phoenix " + w1252(readVer(d)) + L" found: " + d);
        if (!CatalogOk) addPlain(SERVER_DOWN);
        if (CatalogOk && stepCount(1)) hStepItem[1] = addCheck(stepLabel(1), false);
        if (CatalogOk) for (auto &t : Root.kids) addTree(*t, TVI_ROOT, t->name);
        hSoundsItem = addCheck(soundsLabel(), false);
        hLauncherItem = addCheck(launcherLabel(), false);
        for (auto &t : Root.kids) if (t->h) TreeView_Expand(hTree, t->h, TVE_EXPAND);
    }
    SendMessageW(hTree, WM_SETREDRAW, TRUE, 0); InvalidateRect(hTree, nullptr, TRUE);
    InCheck = false;
}
static void rescan() {   // after the user installed Phoenix (window activated again, or our own setup run)
    auto inst = findInstalls(); auto old = findInstalls(true);
    PostMessageW(hWnd, WM_RESCANNED, 0, (LPARAM) new std::pair<std::vector<std::wstring>, std::vector<std::wstring>>(inst, old));
}

static void layout() {
    RECT rc; GetClientRect(hWnd, &rc); int W = rc.right, H = rc.bottom, m = 10;
    UINT dpi = GetDpiForWindow(hWnd); auto D = [&](int v) { return MulDiv(v, dpi, 96); };
    HDC dc = GetDC(hWnd); HGDIOBJ of = SelectObject(dc, hFont); TEXTMETRICW tm; GetTextMetricsW(dc, &tm); SelectObject(dc, of); ReleaseDC(hWnd, dc);
    int fh = tm.tmHeight + tm.tmExternalLeading;
    m = D(10); int bh = fh + D(14), bw = D(150), ih = 2 * fh + D(6), sh = fh + D(6);
    int lh = H / 3; if (lh < D(160)) lh = D(160);
    MoveWindow(hTree, m, m, W - 2 * m, H - 5 * m - bh - ih - lh - sh - D(18), TRUE);
    int y = H - m - bh - lh - m - sh - D(18) - m - ih;
    MoveWindow(hInfo, m, y, W - 2 * m, ih, TRUE); y += ih + m;
    MoveWindow(hProg, m, y, W - 2 * m, D(18), TRUE); y += D(18) + 2;
    MoveWindow(hStatus, m, y, W - 2 * m, sh, TRUE); y += sh + m / 2;
    MoveWindow(hLog, m, y, W - 2 * m, lh, TRUE);
    RECT tr; GetWindowRect(hTree, &tr); MapWindowPoints(nullptr, hWnd, (POINT *) &tr, 2);
    MoveWindow(hNoPhoenix, tr.left + D(12), tr.top + D(12), tr.right - tr.left - D(24), tr.bottom - tr.top - D(24), TRUE);
    MoveWindow(hInstall, W - 2 * m - 2 * bw, H - m - bh, bw, bh, TRUE);
    int gw = bw + D(30), gx = W - 3 * m - 2 * bw - 2 * gw - m;
    MoveWindow(hSetupBtn[0], gx, H - m - bh, gw, bh, TRUE);
    MoveWindow(hSetupBtn[1], gx + gw + m, H - m - bh, gw, bh, TRUE);
    MoveWindow(hUninstall, gx + gw + m, H - m - bh, gw, bh, TRUE);
    MoveWindow(hBugfix, gx, H - m - bh, gw, bh, TRUE);
    MoveWindow(hEmu, gx - gw - m, H - m - bh, gw, bh, TRUE);
    MoveWindow(hClose, W - m - bw, H - m - bh, bw, bh, TRUE);
}

// "www.rcgroups.com" at the end of the window title opens the RCGroups simulator forum (a title bar cannot show a coloured link,
// so only the click and the hand cursor). The text position is worked out from the caption font; a little slack on both sides.
static const wchar_t *TITLE_LINK = L"www.rcgroups.com", *TITLE_URL = L"https://www.rcgroups.com/simulators-172/";
static bool overTitleLink(HWND h, LPARAM lp) {
    POINT p = { (short) LOWORD(lp), (short) HIWORD(lp) };
    RECT wr; GetWindowRect(h, &wr);
    UINT dpi = GetDpiForWindow(h);
    TITLEBARINFOEX ti = { sizeof ti }; SendMessageW(h, WM_GETTITLEBARINFOEX, 0, (LPARAM) &ti);
    if (p.y < ti.rcTitleBar.top || p.y > ti.rcTitleBar.bottom) return false;
    NONCLIENTMETRICSW nm = { sizeof nm }; SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0, dpi);
    wchar_t title[300]; GetWindowTextW(h, title, 300);
    std::wstring t = title; size_t at = t.rfind(TITLE_LINK); if (at == std::wstring::npos) return false;
    HDC dc = GetDC(nullptr); HFONT f = CreateFontIndirectW(&nm.lfCaptionFont); HGDIOBJ of = SelectObject(dc, f);
    SIZE pre = {}, lnk = {}; GetTextExtentPoint32W(dc, t.c_str(), (int) at, &pre); GetTextExtentPoint32W(dc, TITLE_LINK, (int) wcslen(TITLE_LINK), &lnk);
    SelectObject(dc, of); DeleteObject(f); ReleaseDC(nullptr, dc);
    int frame = GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    int textX = wr.left + frame + MulDiv(4, dpi, 96) + GetSystemMetricsForDpi(SM_CXSMICON, dpi) + MulDiv(5, dpi, 96);
    int slack = MulDiv(12, dpi, 96);
    return p.x >= textX + pre.cx - slack && p.x <= textX + pre.cx + lnk.cx + slack;
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        hWnd = h;
        hTree = CreateWindowExW(WS_EX_CLIENTEDGE, WC_TREEVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT | TVS_SHOWSELALWAYS, 0, 0, 0, 0, h, (HMENU) 1, nullptr, nullptr);
        SetWindowLongW(hTree, GWL_STYLE, GetWindowLongW(hTree, GWL_STYLE) | TVS_CHECKBOXES);
        hInfo = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, h, nullptr, nullptr, nullptr);
        hProg = CreateWindowExW(0, PROGRESS_CLASSW, L"", WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, h, nullptr, nullptr, nullptr);
        SendMessageW(hProg, PBM_SETRANGE32, 0, 1000);
        hStatus = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 0, 0, h, nullptr, nullptr, nullptr);
        hLog = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, 0, 0, 0, 0, h, nullptr, nullptr, nullptr);
        SendMessageW(hLog, EM_SETLIMITTEXT, 0x7FFFFFFE, 0);   // default limit is only ~30000 characters
        hInstall = CreateWindowExW(0, L"BUTTON", L"Install selected", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON | WS_DISABLED, 0, 0, 0, 0, h, (HMENU) 2, nullptr, nullptr);
        hClose = CreateWindowExW(0, L"BUTTON", L"Close", WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 0, 0, h, (HMENU) 3, nullptr, nullptr);
        hSetupBtn[0] = CreateWindowExW(0, L"BUTTON", L"Install Phoenix 5.5.l", WS_CHILD | WS_TABSTOP, 0, 0, 0, 0, h, (HMENU) 4, nullptr, nullptr);
        hSetupBtn[1] = CreateWindowExW(0, L"BUTTON", L"Install Phoenix 6.0.i", WS_CHILD | WS_TABSTOP, 0, 0, 0, 0, h, (HMENU) 7, nullptr, nullptr);
        hUninstall = CreateWindowExW(0, L"BUTTON", L"Uninstall Phoenix...", WS_CHILD | WS_TABSTOP, 0, 0, 0, 0, h, (HMENU) 8, nullptr, nullptr);
        hBugfix = CreateWindowExW(0, L"BUTTON", L"Bugfix Patcher...", WS_CHILD | WS_TABSTOP, 0, 0, 0, 0, h, (HMENU) 9, nullptr, nullptr);
        hEmu = CreateWindowExW(0, L"BUTTON", L"Enable/Disable Emu...", WS_CHILD | WS_TABSTOP, 0, 0, 0, 0, h, (HMENU) 10, nullptr, nullptr);
        hNoPhoenix = CreateWindowExW(0, WC_LINK,
            L"No Phoenix RC installation was found on this PC.\n\n"
            L"Install Phoenix RC first: press \"Install Phoenix 5.5.l\" or \"Install Phoenix 6.0.i\" below. The installer (about 1.5 GB) "
            L"is downloaded from <a href=\"https://www.flugsimulatoren.ch/Files/\">www.flugsimulatoren.ch</a> and started.\n\n"
            L"5.5.l or 6.0.i? Both work online, but 5.5.l and 6.0.i cannot fly together in one session. 5.5.l can be updated to 6.0.i later.\n\n"
            L"After the Phoenix installation this window offers the models, schemes, sites and engine sounds.",
            WS_CHILD | WS_TABSTOP, 0, 0, 0, 0, h, (HMENU) 5, nullptr, nullptr);
        for (HWND c : { hTree, hInfo, hProg, hStatus, hLog, hInstall, hClose, hSetupBtn[0], hSetupBtn[1], hUninstall, hBugfix, hEmu, hNoPhoenix }) SendMessageW(c, WM_SETFONT, (WPARAM) hFont, TRUE);
        layout();
        addLog(L"Phoenix RC Toolbox " PROGRAM_VERSION_W);
        addLog(L"Installs into " + S.phx);
        addLog(L"Complete log: " + knownFolder(CSIDL_LOCAL_APPDATA) + L"\\Phoenix RC Toolbox\\install.log");
        addLog(L"Tick the categories you want and press \"Install selected\". Already installed items are not downloaded again.");
        Busy = true;
        std::thread(loadCatalog).detach();
        return 0;
    }
    case WM_SIZE: layout(); return 0;
    case WM_GETMINMAXINFO: { auto *mm = (MINMAXINFO *) lp; mm->ptMinTrackSize = { 640, 520 }; return 0; }
    case WM_LOG: { auto *s = (std::wstring *) lp; addLog(*s); delete s; return 0; }
    case WM_BUSYBAR: {   // wp 1: moving bar (marquee), 0: normal bar
        LONG st = GetWindowLongW(hProg, GWL_STYLE);
        SetWindowLongW(hProg, GWL_STYLE, wp ? st | PBS_MARQUEE : st & ~PBS_MARQUEE);
        SendMessageW(hProg, PBM_SETMARQUEE, wp ? TRUE : FALSE, 30);
        if (!wp) SendMessageW(hProg, PBM_SETPOS, 1000, 0);
        return 0;
    }
    case WM_PROGRESS: { auto *s = (std::wstring *) lp; SendMessageW(hProg, PBM_SETPOS, wp, 0); SetWindowTextW(hStatus, s->c_str()); delete s; return 0; }
    case WM_CATALOG:
        Busy = false; CatalogOk = wp != 0;
        buildTree();
        if (Installs.empty() && OldInstalls.empty()) addLog(L"No Phoenix RC installation found. Install Phoenix first (button \"Download Phoenix RC\"), then come back here.");
        else if (belowMin()) addLog(L"Phoenix is older than 5.5.l: first update it (ticked above). The downloads are offered after that.");
        if (CatalogOk) addLog(L"Ready."); else SetWindowTextW(hStatus, L"Download server not reachable - try again later.");
        updateInfo();
        if (!CatalogOk && MessageBoxW(h, L"The Phoenix download server is not reachable.\n\nPhoenix updates, models, schemes and sites cannot be "
                                         L"downloaded right now. Check your internet connection and try again.\n\n"
                                         L"Retry: connect again.   Cancel: continue without the download server.",
                                      L"Phoenix RC Toolbox", MB_RETRYCANCEL | MB_ICONWARNING) == IDRETRY) {
            Busy = true; addLog(L"Connecting again ..."); std::thread(loadCatalog).detach(); return 0;
        }
        if (hStepItem[1] && !belowMin()) PostMessageW(h, WM_ASK60, 0, 0);   // Phoenix 5.5.l: offer 6.0.i right at the start
        return 0;
    case WM_ASK60: {
        if (Busy || !hStepItem[1]) return 0;
        std::wstring list; for (auto &d : Installs) { std::string v = readVer(d); if (needsStep(v, 1)) list += L"   Phoenix " + w1252(v) + L":  " + d + L"\n"; }
        int r = MessageBoxW(h, (L"Phoenix 5.5.l was found:\n\n" + list +
                                L"\nDo you want to update it to Phoenix 6.0.i now? (download " + fmtBytes(STEPS[1].size) + L")\n\n"
                                L"Note: 5.5.l and 6.0.i cannot fly together online. You can also do this later - "
                                L"\"Update Phoenix 5.5.l to 6.0.i\" stays at the top of the list.").c_str(),
                            L"Phoenix RC Toolbox - update to 6.0.i?", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
        if (r == IDYES) {
            TreeView_SetCheckState(hTree, hStepItem[1], TRUE); updateInfo();
            addLog(L"Update to 6.0.i chosen.");
            PostMessageW(h, WM_COMMAND, 2, 0);   // same as pressing "Install selected" (only the update is ticked)
        } else addLog(L"Update to 6.0.i not chosen - you can tick it later at the top of the list.");
        return 0;
    }
    case WM_RESCANNED: {
        auto *r = (std::pair<std::vector<std::wstring>, std::vector<std::wstring>> *) lp;
        bool changed = r->first != Installs || r->second != OldInstalls;
        Installs = r->first; OldInstalls = r->second; delete r; Busy = false;
        if (changed) {
            SoundsMissing = 0; for (auto &d : Installs) SoundsMissing += missingSounds(d);
            countLaunchers();
            for (auto &d : Installs) addLog(L"Phoenix " + w1252(readVer(d)) + L" found: " + d);
            for (auto &d : OldInstalls) addLog(L"Phoenix 3/4 found: " + d);
            buildTree();
        }
        updateInfo();
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCAPTION) { DWORD pos = GetMessagePos(); if (overTitleLink(h, (LPARAM) pos)) { SetCursor(LoadCursor(nullptr, IDC_HAND)); return TRUE; } }
        break;
    case WM_NCLBUTTONDOWN: case WM_NCLBUTTONDBLCLK:
        if (wp == HTCAPTION && overTitleLink(h, lp)) {
            if (msg == WM_NCLBUTTONDOWN) ShellExecuteW(h, L"open", TITLE_URL, nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        break;
    case WM_ACTIVATEAPP:
        if (wp && !Busy && hSoundsItem == nullptr && Installs.empty() && OldInstalls.empty() && IsWindowVisible(hSetupBtn[0])) { Busy = true; std::thread(rescan).detach(); }
        return 0;
    case WM_FINISHED:
        Busy = false; Cancel = false;
        if (lp) { auto *s = (std::wstring *) lp; SetWindowTextW(hStatus, s->c_str()); delete s; }
        SendMessageW(hWnd, WM_BUSYBAR, 1, 0);        // moving bar while the list is rebuilt
        UpdateWindow(hWnd);
        {   auto t = std::chrono::steady_clock::now(); SetCursor(LoadCursor(nullptr, IDC_WAIT));
            buildTree();
            long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
            addLog(L"Ready. List updated (" + std::to_wstring(ms) + L" ms) - you can choose more or close the installer.");
            SetCursor(LoadCursor(nullptr, IDC_ARROW)); }
        SendMessageW(hWnd, WM_BUSYBAR, 0, 0);
        {   wchar_t st[400]; GetWindowTextW(hStatus, st, 400);
            std::wstring t = st; t += L"   -   READY";
            SetWindowTextW(hStatus, t.c_str());
            FLASHWINFO fw = { sizeof fw, h, FLASHW_TRAY | FLASHW_TIMERNOFG, 3, 0 }; FlashWindowEx(&fw);
            if (t.rfind(L"Done:", 0) == 0 || t.rfind(L"Cancelled:", 0) == 0)
                MessageBoxW(h, (std::wstring(st) + L"\n\nThe installer is ready again: you can choose more or close it.").c_str(), L"Phoenix RC Toolbox", MB_OK | MB_ICONINFORMATION);
        }
        SetWindowTextW(hClose, L"Close"); EnableWindow(hTree, TRUE);
        for (HWND b : hSetupBtn) EnableWindow(b, TRUE);
        EnableWindow(hUninstall, TRUE); EnableWindow(hBugfix, TRUE); EnableWindow(hEmu, TRUE);
        updateInfo();
        return 0;
    case WM_CHECKCHANGED: {
        HTREEITEM it = (HTREEITEM) lp;
        if (it) { InCheck = true; checkChildren(it, isChecked(it)); InCheck = false; }
        updateInfo();
        return 0;
    }
    case WM_NOTIFY: {
        auto *nm = (NMHDR *) lp;
        if (nm->hwndFrom == hNoPhoenix && (nm->code == NM_CLICK || nm->code == NM_RETURN)) {
            ShellExecuteW(h, L"open", ((NMLINK *) lp)->item.szUrl, nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (nm->hwndFrom == hTree && nm->code == TVN_ITEMCHANGEDW && !InCheck) {
            auto *ic = (NMTVITEMCHANGE *) lp;
            if ((ic->uStateNew ^ ic->uStateOld) & TVIS_STATEIMAGEMASK) PostMessageW(h, WM_CHECKCHANGED, 0, (LPARAM) ic->hItem);
        }
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == 2 && !Busy) {
            auto sel = selection(); bool snd = isChecked(hSoundsItem) && SoundsMissing > 0, lau = isChecked(hLauncherItem) && LauncherOld > 0, any = isChecked(hAnyItem);
            static bool steps[2]; steps[0] = isChecked(hStepItem[0]); steps[1] = isChecked(hStepItem[1]);
            if (sel.empty() && !snd && !lau && !any && !steps[0] && !steps[1]) return 0;
            if (steps[0] || steps[1]) for (auto &d : Installs) if (emuActive(d)) {
                MessageBoxW(h, (L"The Emu is enabled in " + d + L".\n\nPhoenix updates replace Simulator.exe and PhoenixRC.exe. "
                                L"Please disable the Emu first (\"Enable/Disable Emu...\"), then enable it again after the update.").c_str(),
                            L"Phoenix RC Toolbox", MB_OK | MB_ICONINFORMATION);
                return 0;
            }
            if (!sel.empty() && Installs.empty() && OldInstalls.empty()) {
                MessageBoxW(h, L"No Phoenix RC installation was found on this PC.\n\nModels, schemes and sites need Phoenix 5.5.l or newer. "
                               L"Please install Phoenix first, then start this installer again.", L"Phoenix RC Toolbox", MB_OK | MB_ICONINFORMATION);
                return 0;
            }
            if (!sel.empty() && belowMin() && (!steps[0] || (!OldInstalls.empty() && !any))) {
                MessageBoxW(h, OldInstalls.empty()
                    ? L"Your Phoenix is older than 5.5.l. Models, schemes and sites need at least 5.5.l.\n\nPlease also tick \"Update Phoenix to 5.5.l\" - it is installed first."
                    : L"An old Phoenix 3/4 was found. Models, schemes and sites need at least 5.5.l.\n\nPlease also tick \"Upgrade Phoenix 3/4 to 5.0.r\" and \"Update Phoenix to 5.5.l\" - they are installed first.",
                    L"Phoenix RC Toolbox", MB_OK | MB_ICONINFORMATION);
                return 0;
            }
            if (!sel.empty() || lau || any || steps[0] || steps[1]) {
                while (phoenixRunning())
                    if (MessageBoxW(h, L"Phoenix RC is running. Please close it first (it keeps its own list of installed items).", L"Phoenix RC Toolbox", MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY) return 0;
                double disk = 0; for (auto &s : sel) disk += s.first->size * ratioFor(s.second);
                if (disk > (double) freeBytes(S.phx) &&
                    MessageBoxW(h, L"There is probably not enough free disk space for everything you selected.\nInstall anyway? It stops when the disk gets full.",
                                L"Phoenix RC Toolbox", MB_YESNO | MB_ICONWARNING) != IDYES) return 0;
            }
            Busy = true; Cancel = false; EnableWindow(hInstall, FALSE); EnableWindow(hTree, FALSE); SetWindowTextW(hClose, L"Cancel");
            std::thread(runInstall, sel, snd, lau, any, true, steps).detach();
        } else if (LOWORD(wp) == 10 && !Busy && !Installs.empty()) {
            static std::vector<std::wstring> labels; labels.clear();
            std::vector<TASKDIALOG_BUTTON> radios;
            for (size_t i = 0; i < Installs.size(); i++)
                labels.push_back(L"Phoenix " + w1252(readVer(Installs[i])) + L":  " + Installs[i] + (emuActive(Installs[i]) ? L"   -   Emu ACTIVE" : L"   -   Emu off"));
            for (size_t i = 0; i < labels.size(); i++) radios.push_back({ (int) (1000 + i), labels[i].c_str() });
            TASKDIALOG_BUTTON btns[] = {
                { 201, L"Enable Emu\nUse any joystick or USB transmitter instead of the Phoenix interface cable. "
                       L"Simulator.exe becomes PhoenixRC.exe, the original PhoenixRC.exe becomes updates.exe." },
                { 202, L"Disable Emu\nBack to the original files (for the Phoenix interface cable, and before installing Phoenix updates)." },
            };
            TASKDIALOGCONFIG tc = { sizeof tc }; tc.hwndParent = h;
            tc.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_VERIFICATION_FLAG_CHECKED;
            tc.dwCommonButtons = TDCBF_CANCEL_BUTTON; tc.pszWindowTitle = L"Phoenix RC Toolbox - Emu"; tc.pszMainIcon = TD_INFORMATION_ICON;
            tc.pszMainInstruction = L"Enable or disable the Emu";
            tc.pszContent = L"Choose the Phoenix installation. Phoenix must be closed.";
            tc.cRadioButtons = (UINT) radios.size(); tc.pRadioButtons = radios.data(); tc.nDefaultRadioButton = 1000;
            tc.cButtons = 2; tc.pButtons = btns; tc.nDefaultButton = IDCANCEL;
            tc.pszVerificationText = L"Create a desktop shortcut \"Phoenix RC (Emu)\"";
            tc.pfCallback = [](HWND d, UINT n, WPARAM w, LPARAM, LONG_PTR) -> HRESULT {   // only the button that makes sense for the chosen installation
                if (n == TDN_CREATED) w = 1000;
                if (n == TDN_CREATED || n == TDN_RADIO_BUTTON_CLICKED) {
                    size_t i = w - 1000; bool on = i < Installs.size() && emuActive(Installs[i]);
                    SendMessageW(d, TDM_ENABLE_BUTTON, 201, !on); SendMessageW(d, TDM_ENABLE_BUTTON, 202, on);
                    SendMessageW(d, TDM_CLICK_VERIFICATION, !on, FALSE);
                }
                return S_OK;
            };
            int pick = 0, radio = 1000; BOOL shortcut = TRUE;
            if (FAILED(TaskDialogIndirect(&tc, &pick, &radio, &shortcut)) || (pick != 201 && pick != 202)) return 0;
            size_t i = radio - 1000; if (i >= Installs.size()) return 0;
            while (phoenixRunning())
                if (MessageBoxW(h, L"Phoenix RC is running. Please close it first.", L"Phoenix RC Toolbox", MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY) return 0;
            Busy = true; Cancel = false;
            EnableWindow(hEmu, FALSE); EnableWindow(hBugfix, FALSE); EnableWindow(hUninstall, FALSE); EnableWindow(hInstall, FALSE); EnableWindow(hTree, FALSE);
            addLog(pick == 201 ? L"Enabling the Emu in " + Installs[i] + L" ..." : L"Disabling the Emu in " + Installs[i] + L" ...");
            std::thread(emuWorker, Installs[i], pick == 201, shortcut != FALSE, false).detach();
        } else if (LOWORD(wp) == 9 && !Busy) {
            Busy = true; Cancel = false;
            EnableWindow(hBugfix, FALSE); EnableWindow(hUninstall, FALSE); EnableWindow(hInstall, FALSE); EnableWindow(hTree, FALSE);
            std::thread(openPatcher, true).detach();
        } else if (LOWORD(wp) == 8 && !Busy) {
            std::wstring list; for (auto &d : Installs) list += L"Phoenix " + w1252(readVer(d)) + L":  " + d + L"\n";
            for (auto &d : OldInstalls) list += L"Phoenix 3/4:  " + d + L"\n";
            TASKDIALOG_BUTTON btns[] = {
                { 101, L"Remove Phoenix, archive my settings\nTransmitter profiles, options and logbook (Documents\\PhoenixRC\\Settings) and your Phoenix Builder files are saved as zips on the desktop first." },
                { 102, L"Remove everything\nNo archive. Program, settings and all downloaded models, schemes and sites are deleted." },
            };
            std::wstring content = list + L"\nRemoved: the program folder(s), the separate Phoenix Builder, Documents\\PhoenixRC (settings and all downloads), Documents\\PhoenixBuilder and PhoenixTemp, "
                                          L"start menu entries and shortcuts, and the uninstall entries in Windows.";
            TASKDIALOGCONFIG tc = { sizeof tc }; tc.hwndParent = h; tc.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION;
            tc.dwCommonButtons = TDCBF_CANCEL_BUTTON; tc.pszWindowTitle = L"Phoenix RC Toolbox - uninstall Phoenix"; tc.pszMainIcon = TD_WARNING_ICON;
            tc.pszMainInstruction = L"Uninstall Phoenix RC?"; tc.pszContent = content.c_str(); tc.cButtons = 2; tc.pButtons = btns; tc.nDefaultButton = IDCANCEL;
            int pick = 0; if (FAILED(TaskDialogIndirect(&tc, &pick, nullptr, nullptr)) || (pick != 101 && pick != 102)) return 0;
            while (phoenixRunning())
                if (MessageBoxW(h, L"Phoenix RC is running. Please close it first.", L"Phoenix RC Toolbox", MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY) return 0;
            Busy = true; Cancel = false;
            EnableWindow(hUninstall, FALSE); EnableWindow(hInstall, FALSE); EnableWindow(hTree, FALSE);
            addLog(pick == 101 ? L"Uninstall Phoenix (settings are archived first) ..." : L"Uninstall Phoenix (everything) ...");
            std::thread(uninstallPhoenix, pick == 101).detach();
        } else if ((LOWORD(wp) == 4 || LOWORD(wp) == 7) && !Busy) {
            int which = LOWORD(wp) == 4 ? 0 : 1;
            Busy = true; Cancel = false;
            for (HWND b : hSetupBtn) EnableWindow(b, FALSE);
            EnableWindow(hInstall, FALSE); SetWindowTextW(hClose, L"Cancel");
            std::thread(installPhoenix, which, true).detach();
        } else if (LOWORD(wp) == 3) {
            if (Busy && hStatus && GetWindowTextLengthW(hClose) == 6) { Cancel = true; addLog(L"Cancelling after the current packages ..."); }
            else DestroyWindow(h);
        }
        return 0;
    case WM_CLOSE:
        if (Busy && GetWindowTextLengthW(hClose) == 6) { if (MessageBoxW(h, L"Installation is running. Cancel it?", L"Phoenix RC Toolbox", MB_YESNO) == IDYES) Cancel = true; return 0; }
        DestroyWindow(h); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}


// ================================================================ test mode without window (for ssh):
//   /cli <logfile> [catalog folder path, e.g. "Sites>Official"]  -> catalog summary, optionally installs that folder
//        (or ANY, STEPS, SETUP55, SETUP60, PATCHER, EMU, SOUNDS: test of that part without the elevated step)
static CatFolder *findPath(CatFolder &f, const std::string &path) {
    if (!_stricmp(f.path.c_str(), path.c_str())) return &f;
    for (auto &k : f.kids) if (CatFolder *r = findPath(*k, path)) return r;
    return nullptr;
}
static void collectAll(CatFolder &f, std::vector<std::pair<CatItem *, std::string>> &out, const std::string &top) {
    for (auto &it : f.files) if (S.status(it) != ST_HAVE) out.push_back({ &it, top });
    for (auto &k : f.kids) collectAll(*k, out, top);
}
static int runCli(const wchar_t *logPath, const wchar_t *folder) {
    CliLog = _wfopen(logPath, L"w, ccs=UTF-8"); if (!CliLog) return 2;
    postLog(L"Phoenix RC Toolbox " PROGRAM_VERSION_W L" test mode, target " + S.phx);
    loadCatalog();
    if (Root.kids.empty()) { fclose(CliLog); return 1; }
    for (auto &t : Root.kids) {
        Counts c; countFolder(*t, c, t->name);
        wchar_t b[300]; swprintf(b, 300, L"  %ls: %d items, %d installed, %d to install, %ls download, ~%ls on disk", w1252(t->name).c_str(), c.all, c.have, c.todo, fmtBytes(c.dl).c_str(), fmtBytes((unsigned long long) c.disk).c_str());
        postLog(b);
    }
    postLog(soundsLabel());
    postLog(launcherLabel());
    int rc = 0;
    if (folder && *folder) {
        std::string p; for (const wchar_t *q = folder; *q; q++) p += (char) *q;
        CatFolder *f = p == "ANY" || p == "STEPS" || p == "SOUNDS" || p.rfind("SETUP", 0) == 0 ? nullptr : findPath(Root, p);
        static const bool noSteps[2] = { false, false }, bothSteps[2] = { true, true };
        if (p == "ANY") runInstall({}, false, false, true, false, noSteps);
        else if (p == "STEPS") runInstall({}, false, false, false, false, bothSteps);
        else if (p == "SOUNDS") runInstall({}, true, false, false, false, noSteps);   // download + check only, the elevated part is not started
        else if (p == "SETUP55" || p == "SETUP60") installPhoenix(p == "SETUP55" ? 0 : 1, false);
        else if (p == "PATCHER") openPatcher(false);
        else if (p == "EMU") { auto in = findInstalls(); if (!in.empty()) emuWorker(in[0], true, false, true); }
        else if (!f) { postLog(L"folder not found: " + std::wstring(folder)); rc = 1; }
        else { std::vector<std::pair<CatItem *, std::string>> sel; collectAll(*f, sel, p.substr(0, p.find('>'))); runInstall(sel, false, false, false, false, noSteps); }
    }
    fclose(CliLog); return rc;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int show) {
    int argc = 0; wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++) {
        if (!_wcsicmp(argv[i], L"/ziptest") && i + 2 < argc) { int n = 0; std::wstring e; return zipFolder(argv[i + 1], argv[i + 2], "Settings/", n, e) ? 0 : 1; }
        if (!_wcsicmp(argv[i], L"/emu") && i + 3 < argc) return emuElevated(argv[i + 1], !_wcsicmp(argv[i + 2], L"on"), argv[i + 3], i + 4 < argc ? argv[i + 4] : L"");
        if (!_wcsicmp(argv[i], L"/bugfix") && i + 1 < argc) return bugfix_patcher_main(GetModuleHandleW(nullptr), argv[i + 1], i + 2 < argc ? argv[i + 2] : nullptr, SW_SHOWNORMAL);   // "/list": test without window
        if (!_wcsicmp(argv[i], L"/uninstall") && i + 1 < argc) {
            std::vector<std::wstring> dirs; for (int j = i + 2; j < argc; j++) dirs.push_back(argv[j]);
            return uninstallElevated(argv[i + 1], dirs);
        }
        if (!_wcsicmp(argv[i], L"/elevated") && i + 1 < argc) {
            bool snd = false, lau = false; std::wstring step[2], docs = knownFolder(CSIDL_PERSONAL) + L"\\PhoenixRC", sndPkg;
            for (int j = i + 2; j < argc; j++) {
                if (!_wcsicmp(argv[j], L"sounds")) snd = true; if (!_wcsicmp(argv[j], L"launcher")) lau = true;
                if (!_wcsnicmp(argv[j], L"docs=", 5)) docs = argv[j] + 5;
                if (!_wcsnicmp(argv[j], L"step0=", 6)) step[0] = argv[j] + 6;
                if (!_wcsnicmp(argv[j], L"step1=", 6)) step[1] = argv[j] + 6;
                if (!_wcsnicmp(argv[j], L"sndpkg=", 7)) sndPkg = argv[j] + 7;
            }
            return installElevated(argv[i + 1], snd, lau, step, docs, sndPkg);
        }
        if (!_wcsicmp(argv[i], L"/server") && i + 1 < argc) {
            std::wstring s = argv[++i]; size_t c = s.find(L':');
            if (c != std::wstring::npos) { Port = (unsigned short) _wtoi(s.c_str() + c + 1); s.resize(c); }
            Host.assign(s.begin(), s.end());
        }
    }
    S.docs = knownFolder(CSIDL_PERSONAL);
    S.phx = S.docs + L"\\PhoenixRC";
    S.instDat = S.phx + L"\\Downloaded\\installed.dat";
    std::wstring app = knownFolder(CSIDL_LOCAL_APPDATA) + L"\\Phoenix RC Toolbox";
    {   // earlier names "Phoenix RC Content Installer" / "Phoenix RC aio Installer": keep their skip list and log
        for (const wchar_t *o : { L"\\Phoenix RC aio Installer", L"\\Phoenix RC Content Installer" }) {
            std::wstring old = knownFolder(CSIDL_LOCAL_APPDATA) + o;
            if (!exists(app) && exists(old)) MoveFileW(old.c_str(), app.c_str()); else if (exists(old)) delTree(old);
        }
        delTree(knownFolder(CSIDL_PERSONAL) + L"\\PhoenixRC\\~ContentInstaller.tmp");
        delTree(knownFolder(CSIDL_PERSONAL) + L"\\PhoenixRC\\~AioInstaller.tmp");
    }
    makeDirs(app); S.skipDat = app + L"\\skipped.txt"; SoundsCache = app + L"\\Engine_Sounds_Collection.pkg";
    S.stage = S.phx + L"\\~Toolbox.tmp";
    AnyDir = app + L"\\ANY_to_5.0.r";
    for (int i = 0; i < 6; i++) {
        AnyItems[i].name = ANY_FILES[i].name; AnyItems[i].id = ANY_FILES[i].name; AnyItems[i].size = ANY_FILES[i].size; AnyItems[i].md5 = ANY_FILES[i].md5;
        AnyItems[i].file = std::string("Program\\ANY_to_5.0.r\\") + ANY_FILES[i].name;
        AnyItems[i].rawTarget = AnyDir + L"\\" + w1252(ANY_FILES[i].name);
        AnyItems[i].blockCrc = ANY_CRC[i];
    }
    StepDir = app + L"\\Program"; SetupDir = app + L"\\PhoenixSetup"; PatchDir = app + L"\\BugfixPatcher"; EmuDir = app + L"\\PhoenixEmu";
    for (int i = 0; i < 2; i++) {
        StepItems[i].name = STEPS[i].name; StepItems[i].id = STEPS[i].name; StepItems[i].size = STEPS[i].size; StepItems[i].md5 = STEPS[i].md5;
        StepItems[i].file = std::string("Program\\") + STEPS[i].name; StepItems[i].rawTarget = StepDir + L"\\" + w1252(STEPS[i].name);
    }
    { WIN32_FILE_ATTRIBUTE_DATA fa; std::wstring lf = app + L"\\install.log";
      bool big = GetFileAttributesExW(lf.c_str(), GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow > 20u * 1024 * 1024);
      LogFile = _wfopen(lf.c_str(), big ? L"w, ccs=UTF-8" : L"a, ccs=UTF-8"); }
    if (LogFile) { SYSTEMTIME t; GetLocalTime(&t); fwprintf(LogFile, L"\n===== %04d-%02d-%02d =====\n", t.wYear, t.wMonth, t.wDay); }
    delTree(S.stage);      // left over from an interrupted installation
    delTree(AnyDir); delTree(StepDir); delTree(SetupDir);   // update files are always downloaded fresh
    readIdList(S.instDat, S.installed); readIdList(S.skipDat, S.skipped);

    for (int i = 1; i < argc; i++) if (!_wcsicmp(argv[i], L"/cli") && i + 1 < argc) return runCli(argv[i + 1], i + 2 < argc ? argv[i + 2] : nullptr);
    INITCOMMONCONTROLSEX ic = { sizeof ic, ICC_TREEVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES | ICC_LINK_CLASS }; InitCommonControlsEx(&ic);
    NONCLIENTMETRICSW ncm = { sizeof ncm }; SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    hFont = CreateFontIndirectW(&ncm.lfMessageFont);
    WNDCLASSEXW wc = { sizeof wc }; wc.lpfnWndProc = WndProc; wc.hInstance = inst; wc.lpszClassName = L"PhoenixRCToolbox";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.hbrBackground = (HBRUSH) (COLOR_BTNFACE + 1);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1)); wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);
    HWND w = CreateWindowExW(0, wc.lpszClassName, L"Phoenix RC Toolbox v" PROGRAM_VERSION_W L" - by cpt sunday flyer - many thanks to www.rcgroups.com", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1000, 800, nullptr, nullptr, inst, nullptr);
    {   // always top left of the screen's work area: the visible frame 10 px from the edges; 1200 x 800 (at 100 %), never bigger than the screen
        UINT dpi = GetDpiForWindow(w); int gap = MulDiv(10, dpi, 96);
        RECT wa; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        int cw = MulDiv(1200, dpi, 96), ch = MulDiv(800, dpi, 96);
        if (cw > wa.right - wa.left - 2 * gap) cw = wa.right - wa.left - 2 * gap;
        if (ch > wa.bottom - wa.top - 2 * gap) ch = wa.bottom - wa.top - 2 * gap;
        SetWindowPos(w, nullptr, wa.left + gap, wa.top + gap, cw, ch, SWP_NOZORDER);
        if (show == SW_SHOWMAXIMIZED || show == SW_MAXIMIZE) show = SW_SHOWNORMAL;
        ShowWindow(w, show);
        // Windows 10/11 draw an invisible resize border around the window (known only once it is shown): shift by it so the visible edge is at 10 px
        RECT wr, vis; GetWindowRect(w, &wr);
        if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &vis, sizeof vis))) {
            int l = vis.left - wr.left, t = vis.top - wr.top, r = wr.right - vis.right, b = wr.bottom - vis.bottom;
            if (l || t || r || b) SetWindowPos(w, nullptr, wa.left + gap - l, wa.top + gap - t, cw + l + r, ch + t + b, SWP_NOZORDER);
        }
    }
    UpdateWindow(w);
    MSG m; while (GetMessageW(&m, nullptr, 0, 0)) { if (!IsDialogMessageW(w, &m)) { TranslateMessage(&m); DispatchMessageW(&m); } }
    return 0;
}
