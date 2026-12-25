// fm — Folder 檔案管理器。
//
// 左側是釘選資料夾，右側是目前資料夾的內容。鍵盤焦點固定在上方的過濾框：
// 隨時打字就同時在「目前資料夾」「釘選資料夾底下的檔案」「全部資料夾」裡找。
// 檔案操作全部交給 Windows Shell（IFileOperation、原生右鍵選單），行為與檔案總管一致。
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <exdisp.h>
#include <exdispid.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <sddl.h>
#include <tlhelp32.h>
#include <propkey.h>
#include <propvarutil.h>
#include <uxtheme.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <cmath>
#include <ctime>
#include <future>
#include <unordered_map>

#include "index.h"

#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using Microsoft::WRL::ComPtr;
using namespace fjx;

namespace {

constexpr wchar_t kClassMain[] = L"FolderFm", kClassDemo[] = L"FolderFmDemo";
// 工作列靠這個 ID 把視窗和釘選的圖示歸在一起。沒設的話用執行檔路徑判斷，而自動更新時執行中的檔案會被改名，就對不上了。
constexpr wchar_t kAppId[] = L"Folder", kAppIdDemo[] = L"Folder.Demo";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"FolderFm";
enum : UINT { WM_APP_TRAY = WM_APP + 1, WM_APP_INDEX, WM_APP_FOCUS, WM_APP_ICONS, WM_APP_THUMB, WM_APP_SHELLWIN, WM_APP_LOCAL, WM_APP_DISK, WM_APP_DELETED };
enum : UINT { IDM_SHOW = 100, IDM_REINDEX, IDM_EXIT, IDM_SETTINGS };
enum : UINT_PTR { T_PROGRESS = 1, T_RECRAWL, T_RELOAD, T_SAVE, T_UPDATE, T_SHELL, T_ICONS, T_WARM, T_INITIAL_CRAWL };
enum : ULONG_PTR { CD_OPEN = 1, CD_TEST_NAV, CD_TEST_FILTER };
enum { Z_NAV = 1, Z_UP, Z_BACK, Z_FWD, Z_SORT, Z_TAB, Z_TABCLOSE, Z_TABNEW, Z_VIEW, Z_TERM, Z_SETTINGS, Z_MIN, Z_MAX, Z_CLOSE, Z_FIND, Z_PATHEDIT, Z_TABMORE };

struct Item {
    std::wstring name, path, loc;
    bool locLater = false;  // 搜尋結果的「位置」還沒整理成文字：畫到這一列時才做（見 DrawRow）
    bool dir = false, hidden = false, stat = false, missing = false;
    bool custom = false;  // 資料夾有唯讀或系統屬性：Windows 只對這種資料夾讀 desktop.ini，可能設了自訂圖示
    uint64_t size = 0;
    FILETIME mtime{};
    int icon = -1;
};
struct LocalEntry {  // Ctrl+F 搜尋用：目前資料夾底下（含子資料夾）的所有項目
    std::wstring path, lname;
    int depth;
    bool dir = false, hidden = false;
};
struct LocalScan {
    uint32_t gen = 0;
    std::vector<LocalEntry> v;
};
struct Pin {
    std::wstring label, path;
    bool drive = false;
    uint64_t total = 0, free = 0;  // 磁碟機的容量與剩餘空間；0 表示還沒查到或查不到
};
struct DiskSpace {
    std::wstring path;
    uint64_t total, free;
};
struct Hist {
    std::wstring path;
    uint32_t count;
    int64_t last;
};
struct SortPref {
    int col = 0;  // 0 名稱 1 修改日期 2 大小
    bool desc = false;
    int view = -1;  // -1 自動（本機磁碟用縮圖，雲端或外接磁碟用清單） 0 清單 1 縮圖
};
struct Tab {
    std::wstring dir;
    std::vector<std::wstring> nav;
    int navPos = -1;
    std::wstring focus;
};
struct Thumb {
    HBITMAP bmp = nullptr;
    int w = 0, h = 0;
    bool alpha = false;
};
struct ThumbJob {
    std::wstring key, path;
    SIZE size;
    unsigned iconEpoch = 0;  // 非零表示側欄或分頁的圖示，不隨資料夾切換取消
};
struct ThumbDone {
    std::wstring key;
    HBITMAP bmp;
    unsigned iconEpoch;
};
struct Zone {
    RECT rc;
    int kind;
    int n;
    std::wstring arg;
};
struct Lay {
    int side;
    RECT tabs, filter, crumb, header, list, status;
    RECT caption;  // 右上角的最小化／最大化／關閉；系統標題列拿掉了，這一整列（高度 TitleH()）就是標題列
};
struct Cols {
    int nameL, nameR, locL, locR, dateL, dateR, sizeL, sizeR;
};

struct App {
    HWND wnd = nullptr, edit = nullptr;
    HWND listRows = nullptr, listGrid = nullptr, list = nullptr;  // 清單檢視、縮圖檢視各一個控制項；list 指向目前顯示的那個
    UINT dpi = 96;
    HFONT fUi = nullptr, fSmall = nullptr, fEdit = nullptr;
    HFONT fIcon = nullptr, fIconSm = nullptr, fCaption = nullptr;  // Segoe Fluent Icons／MDL2 Assets；系統沒有時為 nullptr，改畫文字
    POINT mouse{-1, -1};                       // 滑鼠在主視窗的位置，用來畫懸停效果
    bool tracking = false, ncTracking = false;
    WPARAM ncPressed = 0;  // 在哪個標題列按鈕上按下滑鼠（HTMINBUTTON 等），放開時在同一個上才算數
    HWND pathEdit = nullptr;  // 點路徑列空白處出現的完整路徑輸入框
    bool pathEditing = false;
    HWND tip = nullptr;  // 分頁名字顯示不全時，滑鼠停上去出現的完整路徑小提示
    int dropFolder = -1, dropPin = -1;
    int dragTab = -1, dragX = 0;  // 正在拖曳的分頁；移動超過一點距離才算拖曳
    bool dragging = false;
    bool windowLoaded = false, startMaximized = false, sizing = false;  // 視窗位置讀進來之前不要存，免得建立時的預設大小蓋掉
    HICON appIcon = nullptr, appIconSm = nullptr;
    HBRUSH brEdit = nullptr;
    HIMAGELIST sysIml = nullptr;
    int iconW = 16, iconH = 16, iconDir = 0, iconFile = 0;
    std::unordered_map<std::wstring, int> iconCache;
    bool iconsPosted = false;
    std::wstring dataDir;

    std::shared_ptr<Index> ix;
    std::atomic<uint32_t> crawlCount{0};
    std::atomic<bool> crawling{false};
    std::wstring boostDir;
    uint32_t boostId = NONE;
    std::vector<uint32_t> favIds;  // 釘選資料夾在索引裡的編號；換索引或改釘選後重查（favDirty）
    bool favDirty = true;

    std::vector<Pin> pins;
    std::vector<Hist> hist;
    bool histDirty = false, frecDirty = true;
    std::unordered_map<std::wstring, SortPref> sortPrefs;

    std::wstring dir;
    std::vector<Item> dirItems, items;  // dirItems：目前資料夾；items：畫面上顯示的
    std::vector<std::wstring> dirLow;   // dirItems 各項名稱的小寫，搜尋時才算
    std::vector<std::wstring> terms;
    bool searching() const { return !terms.empty(); }
    size_t total = 0;
    double ms = 0;
    std::wstring note;
    bool localSearch = false;  // Ctrl+F：只搜尋目前資料夾（含子資料夾）；Ctrl+L 或換資料夾就回到全部搜尋
    std::vector<LocalEntry> local;
    bool localReady = false;
    std::atomic<uint32_t> localGen{0};  // 每次重新掃描加一；背景執行緒看到不一樣就停
    std::vector<std::wstring> nav;
    int navPos = -1;
    std::vector<Zone> zones;
    HANDLE watch = INVALID_HANDLE_VALUE;
    bool quiet = false, renaming = false, demo = false;
    std::wstring selectAfterReload;

    std::vector<Tab> tabs;  // 作用中分頁的即時狀態在 dir / nav / navPos，切換時才存回這裡
    int tab = 0;

    bool grid = false, autoGrid = false, thumbWorkers = false;
    HIMAGELIST thumbIml = nullptr;
    std::unordered_map<std::wstring, Thumb> thumbs;
    std::unordered_set<std::wstring> thumbPending;
    std::wstring hotkey;
    HANDLE mutex = nullptr;
    std::wstring exePath;  // 啟動時的執行檔路徑；build.bat 換上新版後，這個路徑上的檔案就變了
    FILETIME exeTime{};
    bool updateReady = false, restarting = false;

    // 接管檔案總管新開的視窗（見 ScanExplorer）
    struct Catch {
        ULONGLONG seen, pathAt;
    };
    bool intercept = false;
    HWINEVENTHOOK explorerEvents = nullptr;
    std::unordered_map<HWND, ULONGLONG> transparentUntil;
    ComPtr<IShellWindows> shellWins;
    ComPtr<IConnectionPoint> shellCP;
    DWORD shellCookie = 0;
    std::unordered_set<HWND> knownExplorer;  // 已經判斷過、不接管的檔案總管視窗
    std::unordered_map<HWND, Catch> catching;  // 等待資料夾與選取項目載入
    ULONGLONG scanUntil = 0, explorerAllowUntil = 0;
    ComPtr<IContextMenu2> cm2;
    ComPtr<IContextMenu3> cm3;
} g;

const COLORREF cBg = RGB(30, 31, 34), cSide = RGB(24, 25, 28), cEdit = RGB(43, 45, 49), cText = RGB(232, 232, 235),
               cDim = RGB(140, 144, 153), cFaint = RGB(98, 102, 110), cAccent = RGB(255, 180, 84),
               cSel = RGB(52, 56, 64), cLine = RGB(44, 46, 51), cHover = RGB(40, 42, 47), cHoverSide = RGB(34, 36, 41),
               cSelHi = RGB(70, 75, 86);
const COLORREF cFull = RGB(232, 80, 72);   // 磁碟快滿
const COLORREF cDemo = RGB(214, 64, 160);  // 測試版（--demo）的標記色，和正式版一眼分得出來

// ---------------------------------------------------------------- 小工具

int S(int v) { return MulDiv(v, g.dpi, 96); }

std::string U8(std::wstring_view w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
std::wstring W16(std::string_view s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
std::wstring Num(uint64_t v) {
    std::wstring s = std::to_wstring(v);
    for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert(i, L",");
    return s;
}
std::wstring Fmt(const wchar_t* f, double v) {
    wchar_t b[48];
    swprintf_s(b, f, v);
    return b;
}
std::wstring SizeText(uint64_t b) {
    if (b < 1024) return Num(b) + L" B";
    if (b < 1024ull * 1024) return Fmt(L"%.0f KB", b / 1024.0);
    if (b < 1024ull * 1024 * 1024) return Fmt(L"%.1f MB", b / 1048576.0);
    return Fmt(L"%.2f GB", b / 1073741824.0);
}
std::wstring DateText(const FILETIME& ft) {
    SYSTEMTIME utc, t;
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &t)) return L"";
    wchar_t b[32];
    swprintf_s(b, L"%04d-%02d-%02d  %02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    return b;
}
void NormalizeOpenPath(std::wstring& p) {
    if (!_wcsnicmp(p.c_str(), L"file://", 7)) {
        // 先分離網址片段，再解碼一次，保留路徑中的 %23、%25 等字元。
        auto path = p.substr(5, p.find_first_of(L"?#", 5) - 5);
        if (!_wcsnicmp(path.c_str(), L"//localhost/", 12)) path.erase(0, 12);
        else if (path.starts_with(L"///")) path.erase(0, 3);
        if (SUCCEEDED(UrlUnescapeW(path.data(), nullptr, nullptr, URL_UNESCAPE_INPLACE | URL_UNESCAPE_AS_UTF8))) {
            path.resize(wcslen(path.c_str()));
            std::replace(path.begin(), path.end(), L'/', L'\\');
            if (!PathIsRelativeW(path.c_str())) p = std::move(path);
        }
    }
    // 保留 UNC 與延伸路徑開頭的兩個反斜線。
    auto first = p.begin() + (p.starts_with(L"\\\\") ? 1 : 0);
    p.erase(std::unique(first, p.end(), [](wchar_t a, wchar_t b) {
        return a == L'\\' && b == L'\\';
    }), p.end());
}
std::wstring Trim(std::wstring p) {
    std::replace(p.begin(), p.end(), L'/', L'\\');  // \\?\ 前綴不會幫忙轉斜線，D:/a/b 這種路徑得自己轉
    while (p.size() > 3 && p.back() == L'\\') p.pop_back();
    if (p.size() == 2 && p[1] == L':') p += L'\\';
    return p;
}
std::wstring ParentOf(std::wstring p) {
    p = Trim(std::move(p));
    if (p.size() <= 3) return L"";
    size_t k = p.find_last_of(L'\\');
    if (k == std::wstring::npos) return L"";
    return k <= 2 ? p.substr(0, 3) : p.substr(0, k);
}
std::wstring NameOf(std::wstring p) {
    p = Trim(std::move(p));
    if (p.size() <= 3) return p;
    size_t k = p.find_last_of(L'\\');
    return k == std::wstring::npos ? p : p.substr(k + 1);
}
std::wstring Crumb(const std::wstring& path) {
    std::wstring out;
    for (wchar_t c : Trim(path)) {
        if (c == L'\\') out += L"  \u203A  ";
        else out += c;
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'\u203A')) out.pop_back();
    return out;
}
void Logf(const std::wstring& line) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, (g.dataDir + L"\\fm.log").c_str(), L"ab") || !f) return;
    std::string s = U8(line) + "\n";
    fwrite(s.data(), 1, s.size(), f);
    fclose(f);
}
double MsSince(const LARGE_INTEGER& a) {
    LARGE_INTEGER b, f;
    QueryPerformanceCounter(&b);
    QueryPerformanceFrequency(&f);
    return double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart);
}
std::string ReadAll(const std::wstring& file) {
    std::string all;
    FILE* f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"rb") || !f) return all;
    char buf[8192];
    for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) all.append(buf, n);
    fclose(f);
    if (all.rfind("\xEF\xBB\xBF", 0) == 0) all.erase(0, 3);
    return all;
}
void WriteAll(const std::wstring& file, const std::string& data) {
    std::wstring tmp = file + L".tmp";
    FILE* f = nullptr;
    if (_wfopen_s(&f, tmp.c_str(), L"wb") || !f) return;
    fwrite(data.data(), 1, data.size(), f);
    fclose(f);
    MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING);
}
std::vector<std::vector<std::string>> ReadTsv(const std::wstring& file) {
    std::vector<std::vector<std::string>> rows;
    std::string all = ReadAll(file);
    for (size_t i = 0; i < all.size();) {
        size_t e = all.find('\n', i);
        if (e == std::string::npos) e = all.size();
        std::string line = all.substr(i, e - i);
        i = e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        std::vector<std::string> cols;
        for (size_t a = 0;;) {
            size_t b = line.find('\t', a);
            cols.push_back(line.substr(a, b == std::string::npos ? b : b - a));
            if (b == std::string::npos) break;
            a = b + 1;
        }
        rows.push_back(std::move(cols));
    }
    return rows;
}

// ---------------------------------------------------------------- 使用紀錄與偏好

void LoadHistory() {
    for (auto& r : ReadTsv(g.dataDir + L"\\history.tsv"))
        if (r.size() >= 3 && !r[0].empty())
            g.hist.push_back({W16(r[0]), (uint32_t)strtoul(r[1].c_str(), nullptr, 10), _strtoi64(r[2].c_str(), nullptr, 10)});
}
void SaveHistory() {
    std::string out;
    for (const Hist& h : g.hist) out += U8(h.path) + "\t" + std::to_string(h.count) + "\t" + std::to_string(h.last) + "\n";
    WriteAll(g.dataDir + L"\\history.tsv", out);
    g.histDirty = false;
}
float HistScore(const Hist& h, int64_t now) {
    const double days = double(now - h.last) / 86400.0;
    const double recency = days < 1 ? 1.0 : days < 7 ? 0.8 : days < 30 ? 0.55 : days < 120 ? 0.35 : 0.2;
    return float((std::log2(1.0 + h.count) * 12.0 + 8.0) * recency);
}
void ApplyHistory(Index& ix) {
    const int64_t now = time(nullptr);
    std::vector<std::pair<uint32_t, float>> v;
    for (const Hist& h : g.hist)
        if (const uint32_t id = Resolve(ix, h.path); id != NONE) v.push_back({id, HistScore(h, now)});
    ix.SetFrec(v);
}
// 只改記憶體並標記，寫檔與套用到索引都延後，導航才不會被拖慢。
void Bump(const std::wstring& path) {
    const int64_t now = time(nullptr);
    auto it = std::find_if(g.hist.begin(), g.hist.end(), [&](const Hist& h) { return _wcsicmp(h.path.c_str(), path.c_str()) == 0; });
    if (it != g.hist.end()) {
        ++it->count;
        it->last = now;
    } else {
        g.hist.push_back({path, 1, now});
    }
    g.histDirty = g.frecDirty = true;
}

// 不是本機磁碟、但使用者仍要預設用縮圖的磁碟代號（小寫）。存在 fm-grid-drives.txt，一行一個，例如 P:
std::wstring g_gridDrives;
void LoadSortPrefs() {
    for (auto& r : ReadTsv(g.dataDir + L"\\fm-sort.tsv"))
        if (r.size() >= 3) g.sortPrefs[W16(r[0])] = {atoi(r[1].c_str()), r[2] == "1", r.size() >= 4 ? atoi(r[3].c_str()) : -1};
    for (auto& r : ReadTsv(g.dataDir + L"\\fm-grid-drives.txt"))
        if (const std::wstring d = W16(r[0]); !d.empty()) g_gridDrives += (wchar_t)towlower(d[0]);
}
void SaveSortPrefs() {
    std::string out;
    for (auto& kv : g.sortPrefs)
        out += U8(kv.first) + "\t" + std::to_string(kv.second.col) + "\t" + (kv.second.desc ? "1" : "0") + "\t" +
               std::to_string(kv.second.view) + "\n";
    WriteAll(g.dataDir + L"\\fm-sort.tsv", out);
}
SortPref PrefFor(const std::wstring& dir) {
    auto it = g.sortPrefs.find(Lower(dir));
    return it == g.sortPrefs.end() ? SortPref{} : it->second;
}

// 釘選資料夾：存在 fm-pins.txt（一行一個路徑），由使用者自己在右鍵選單加入、移除、排序。
// 第一次執行還沒有這個檔案時，從檔案總管「快速存取」帶入一份當起點。磁碟機一律接在後面，不存檔。
void SavePins() {
    std::string out;
    for (const Pin& p : g.pins)
        if (!p.drive) out += U8(p.path) + "\n";
    WriteAll(g.dataDir + L"\\fm-pins.txt", out);
}
void LoadPins() {
    const std::wstring file = g.dataDir + L"\\fm-pins.txt";
    if (PathFileExistsW(file.c_str())) {
        const std::wstring all = W16(ReadAll(file));
        for (size_t i = 0; i < all.size();) {
            size_t e = all.find(L'\n', i);
            if (e == std::wstring::npos) e = all.size();
            std::wstring line = all.substr(i, e - i);
            i = e + 1;
            while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) line.pop_back();
            if (!line.empty()) g.pins.push_back({NameOf(line), Trim(line), false});
        }
    } else {
        ComPtr<IShellItem> home;
        ComPtr<IEnumShellItems> en;
        if (SUCCEEDED(SHCreateItemFromParsingName(L"shell:::{3936E9E4-D92C-4EEE-A85A-BC16D5EA0819}", nullptr, IID_PPV_ARGS(&home))) &&
            SUCCEEDED(home->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&en)))) {
            ComPtr<IShellItem> it;
            while (g.pins.size() < 14 && en->Next(1, &it, nullptr) == S_OK) {
                PWSTR p = nullptr;
                if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p && PathIsDirectoryW(p)) g.pins.push_back({NameOf(p), Trim(p), false});
                CoTaskMemFree(p);
            }
        }
        if (g.pins.empty()) {
            for (const KNOWNFOLDERID* id : {&FOLDERID_Desktop, &FOLDERID_Downloads, &FOLDERID_Documents}) {
                PWSTR p = nullptr;
                if (SUCCEEDED(SHGetKnownFolderPath(*id, 0, nullptr, &p))) g.pins.push_back({NameOf(p), Trim(p), false});
                CoTaskMemFree(p);
            }
        }
        SavePins();
    }
    DWORD drives = GetLogicalDrives();
    for (int d = 0; d < 26; ++d) {
        wchar_t root[] = {wchar_t(L'A' + d), L':', L'\\', 0};
        if (!(drives & (1u << d))) continue;
        const UINT type = GetDriveTypeW(root);
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_REMOTE) continue;
        wchar_t vol[128] = L"";
        GetVolumeInformationW(root, vol, _countof(vol), nullptr, nullptr, nullptr, nullptr, 0);
        g.pins.push_back({std::wstring(root, 2) + (vol[0] ? std::wstring(L"  ") + vol : L""), root, true});
    }
}
// 側欄磁碟機的容量。GetDiskFreeSpaceExW 遇到斷線的網路磁碟會卡好幾秒，所以在背景查，查完送 WM_APP_DISK 回來。
std::wstring FreeText(uint64_t b) {
    const double gb = b / 1073741824.0;
    if (gb >= 1000) return Fmt(L"%.1f TB", gb / 1024);
    return Fmt(gb >= 10 ? L"%.0f GB" : L"%.1f GB", gb);
}
void RefreshDiskSpace() {
    std::vector<std::wstring> roots;
    for (const Pin& p : g.pins)
        if (p.drive) roots.push_back(p.path);
    if (roots.empty()) return;
    std::thread([roots, wnd = g.wnd] {
        auto* out = new std::vector<DiskSpace>;
        for (const auto& r : roots) {
            ULARGE_INTEGER fr{}, tot{};
            if (GetDiskFreeSpaceExW(r.c_str(), &fr, &tot, nullptr)) out->push_back({r, tot.QuadPart, fr.QuadPart});
        }
        if (!PostMessageW(wnd, WM_APP_DISK, 0, (LPARAM)out)) delete out;
    }).detach();
}

int PinIndex(const std::wstring& path) {
    for (size_t i = 0; i < g.pins.size(); ++i)
        if (!g.pins[i].drive && _wcsicmp(g.pins[i].path.c_str(), path.c_str()) == 0) return (int)i;
    return -1;
}
void PinsChanged() {
    SavePins();
    g.favDirty = true;  // 搜尋加權的釘選根目錄要重算
    InvalidateRect(g.wnd, nullptr, FALSE);
}
void TogglePin(const std::wstring& path) {
    const int i = PinIndex(path);
    if (i >= 0) {
        g.pins.erase(g.pins.begin() + i);
    } else {
        size_t at = 0;  // 加在自己的釘選最後、磁碟機之前
        while (at < g.pins.size() && !g.pins[at].drive) ++at;
        g.pins.insert(g.pins.begin() + at, {NameOf(path), Trim(path), false});
    }
    PinsChanged();
}
void MovePin(int i, int delta) {
    const int j = i + delta;
    if (i < 0 || j < 0 || j >= (int)g.pins.size() || g.pins[i].drive || g.pins[j].drive) return;
    std::swap(g.pins[i], g.pins[j]);
    PinsChanged();
}

// 圖示快取的鍵：執行檔、捷徑與可能有自訂圖示的資料夾各有自己的圖示（用完整路徑），其他類型同副檔名共用一個。
std::wstring IconKey(const Item& it) {
    if (it.dir) return it.custom ? Lower(it.path) : L"<dir>";
    std::wstring ext = Lower(PathFindExtensionW(it.name.c_str()));
    if (ext == L".exe" || ext == L".lnk" || ext == L".ico" || ext == L".url") return Lower(it.path);
    return ext;
}

// 向系統查圖示可能要幾十毫秒（讀登錄檔或執行檔），所以不在畫面繪製時做：
// 繪製時只查快取，查不到先畫通用圖示，之後由 ResolveIcons 補上。
int IconLookup(Item& it) {
    const std::wstring key = IconKey(it);
    SHFILEINFOW sfi{};
    if (key.size() > 1 && key[1] == L':')
        SHGetFileInfoW(it.path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX | SHGFI_SMALLICON);
    else
        SHGetFileInfoW(it.dir ? L"folder" : (L"x" + key).c_str(), it.dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL, &sfi,
                       sizeof(sfi), SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
    g.iconCache[key] = sfi.iIcon;
    return it.icon = sfi.iIcon;
}

int IconForDraw(Item& it) {
    if (it.icon >= 0) return it.icon;
    auto f = g.iconCache.find(IconKey(it));
    if (f != g.iconCache.end()) return it.icon = f->second;
    if (!g.iconsPosted) {
        g.iconsPosted = true;
        PostMessageW(g.wnd, WM_APP_ICONS, 0, 0);
    }
    return it.dir ? g.iconDir : g.iconFile;
}

// 補上畫面上還沒查過的圖示；每次最多花 8 毫秒，沒做完就排下一輪，介面不會卡住。
void ResolveIcons() {
    g.iconsPosted = false;
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    const int top = ListView_GetTopIndex(g.list), end = std::min<int>((int)g.items.size(), top + ListView_GetCountPerPage(g.list) + 2);
    for (int i = top; i < end; ++i) {
        Item& it = g.items[i];
        if (it.icon >= 0) continue;
        auto f = g.iconCache.find(IconKey(it));
        if (f != g.iconCache.end()) it.icon = f->second;
        else IconLookup(it);
        ListView_RedrawItems(g.list, i, i);
        if (MsSince(t0) > 8.0) {
            g.iconsPosted = true;
            PostMessageW(g.wnd, WM_APP_ICONS, 0, 0);
            break;
        }
    }
}

// ---------------------------------------------------------------- 縮圖

std::mutex g_thumbMutex;
std::condition_variable g_thumbCv;
std::vector<ThumbJob> g_thumbQueue;  // 後進先出：剛捲到畫面上的先做

// 產生縮圖要讀檔案內容（影片還要解碼），可能花上幾百毫秒，所以放在背景執行緒。
void ThumbWorker() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    for (;;) {
        ThumbJob job;
        {
            std::unique_lock<std::mutex> lk(g_thumbMutex);
            g_thumbCv.wait(lk, [] { return !g_thumbQueue.empty(); });
            job = std::move(g_thumbQueue.back());
            g_thumbQueue.pop_back();
        }
        HBITMAP bmp = nullptr;
        ComPtr<IShellItemImageFactory> factory;
        if (SUCCEEDED(SHCreateItemFromParsingName(job.path.c_str(), nullptr, IID_PPV_ARGS(&factory))))
            factory->GetImage(job.size, job.iconEpoch ? SIIGBF_ICONONLY : SIIGBF_RESIZETOFIT, &bmp);
        auto* done = new ThumbDone{std::move(job.key), bmp, job.iconEpoch};
        if (!PostMessageW(g.wnd, WM_APP_THUMB, 0, (LPARAM)done)) {
            if (bmp) DeleteObject(bmp);
            delete done;
        }
    }
}

SIZE ThumbSize() { return {S(160), S(108)}; }

void QueueImage(ThumbJob job) {
    if (!g.thumbWorkers) {
        g.thumbWorkers = true;
        for (int i = 0; i < 3; ++i) std::thread(ThumbWorker).detach();
    }
    {
        std::lock_guard<std::mutex> lk(g_thumbMutex);
        g_thumbQueue.push_back(std::move(job));
    }
    g_thumbCv.notify_one();
}

// 鍵包含修改時間：檔案內容變了就會重新產生。
std::wstring ThumbKey(const Item& it) {
    return Lower(it.path) + L"|" + std::to_wstring(((uint64_t)it.mtime.dwHighDateTime << 32) | it.mtime.dwLowDateTime);
}

// 有就回傳；沒有就排入背景工作並回傳 nullptr，做好後會重畫。
const Thumb* ThumbFor(const Item& it) {
    const std::wstring key = ThumbKey(it);
    auto f = g.thumbs.find(key);
    if (f != g.thumbs.end()) return &f->second;
    if (g.thumbPending.insert(key).second) {
        // 資料夾拿到的是圖示，系統縮放的品質差、邊緣有鋸齒：要兩倍大，OnThumbDone 再自己平滑縮小
        // 圖示是正方形，而且超過 256 系統會退回小圖示，所以上限 256
        SIZE size = ThumbSize();
        if (it.dir) size.cx = size.cy = std::min<int>(256, size.cy * 2);
        QueueImage({key, it.path, size});
    }
    return nullptr;
}

void ClearThumbs() {
    for (auto& kv : g.thumbs)
        if (kv.second.bmp) DeleteObject(kv.second.bmp);
    g.thumbs.clear();
}

// 換資料夾時：還沒開始做的縮圖不用做了；快取太大就整個清掉。
void DropThumbRequests() {
    {
        std::lock_guard<std::mutex> lk(g_thumbMutex);
        std::erase_if(g_thumbQueue, [](const ThumbJob& job) { return !job.iconEpoch; });
    }
    g.thumbPending.clear();
    if (g.thumbs.size() > 600) ClearThumbs();
}

// 把 32 位元點陣圖以面積平均縮小到 w×h。顏色要已乘上透明度，平均起來邊緣才不會有雜色。
HBITMAP Shrink(HBITMAP srcBmp, int sw, int sh, int w, int h) {
    // 系統給的點陣圖可能是由下往上存的；GetDIBits 指定負高度，一律讀成由上往下
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), sw, -sh, 1, 32, BI_RGB};
    std::vector<uint8_t> src((size_t)sw * sh * 4);
    HDC sdc = GetDC(nullptr);
    const int got = GetDIBits(sdc, srcBmp, 0, sh, src.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, sdc);
    if (got != sh) return nullptr;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    void* bits = nullptr;
    HBITMAP out = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!out) return nullptr;
    const int stride = sw * 4;
    auto* dst = (uint8_t*)bits;
    for (int y = 0; y < h; ++y) {
        const int y0 = y * sh / h, y1 = std::max(y0 + 1, (y + 1) * sh / h);
        for (int x = 0; x < w; ++x) {
            const int x0 = x * sw / w, x1 = std::max(x0 + 1, (x + 1) * sw / w);
            uint32_t acc[4] = {};
            for (int yy = y0; yy < y1; ++yy)
                for (int xx = x0; xx < x1; ++xx)
                    for (int c = 0; c < 4; ++c) acc[c] += src[(size_t)yy * stride + xx * 4 + c];
            const uint32_t n = uint32_t(y1 - y0) * uint32_t(x1 - x0);
            for (int c = 0; c < 4; ++c) dst[((size_t)y * w + x) * 4 + c] = uint8_t(acc[c] / n);
        }
    }
    return out;
}

// 取得點陣圖的尺寸，並把透明度整理成 AlphaBlend 要的格式。
Thumb MakeThumb(HBITMAP bmp) {
    Thumb t;
    t.bmp = bmp;
    DIBSECTION ds{};
    if (!bmp || GetObjectW(bmp, sizeof(ds), &ds) < (int)sizeof(BITMAP)) return t;
    t.w = ds.dsBm.bmWidth;
    t.h = ds.dsBm.bmHeight;
    // 有些縮圖的透明度通道全是 0（其實是不透明的），要分辨出來，否則畫出來會是空白。
    if (ds.dsBm.bmBitsPixel == 32 && ds.dsBm.bmBits) {
        auto* px = (uint32_t*)ds.dsBm.bmBits;
        const size_t n = (size_t)t.w * t.h;
        bool straight = false;  // 有顏色分量大於透明度，代表顏色還沒乘上透明度
        for (size_t i = 0; i < n && !(t.alpha && straight); ++i) {
            const uint32_t v = px[i], al = v >> 24;
            t.alpha = t.alpha || al != 0;
            straight = straight || (v & 0xFF) > al || ((v >> 8) & 0xFF) > al || ((v >> 16) & 0xFF) > al;
        }
        // AlphaBlend 要的是已乘上透明度的顏色；圖示類的縮圖有些沒乘，半透明的邊緣會變成亮色雜邊。
        if (t.alpha && straight) {
            for (size_t i = 0; i < n; ++i) {
                const uint32_t v = px[i], al = v >> 24;
                px[i] = (al << 24) | ((((v >> 16) & 0xFF) * al / 255) << 16) | ((((v >> 8) & 0xFF) * al / 255) << 8) |
                        ((v & 0xFF) * al / 255);
            }
        }
    }
    return t;
}

// 把 t 畫成 w×h（通常就是原尺寸）。
void DrawThumb(HDC dc, const Thumb& t, int x, int y, int w, int h) {
    static HDC mdc = CreateCompatibleDC(nullptr);  // 只在介面執行緒畫；留著重複用，不必每畫一張就建一個
    HGDIOBJ old = SelectObject(mdc, t.bmp);
    if (t.alpha) {
        const BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        AlphaBlend(dc, x, y, w, h, mdc, 0, 0, t.w, t.h, bf);
    } else if (w == t.w && h == t.h) {
        BitBlt(dc, x, y, w, h, mdc, 0, 0, SRCCOPY);  // 原尺寸：直接貼，不必經過縮放
    } else {
        SetStretchBltMode(dc, HALFTONE);
        StretchBlt(dc, x, y, w, h, mdc, 0, 0, t.w, t.h, SRCCOPY);
    }
    SelectObject(mdc, old);
}

void OnThumbDone(ThumbDone* d) {
    Thumb t = MakeThumb(d->bmp);
    const SIZE ts = ThumbSize();
    if (t.w > 0 && t.h > 0) {
        const double k = std::min(double(ts.cx) / t.w, double(ts.cy) / t.h);
        if (k < 1.0) {  // 比格子大（資料夾要的是兩倍大）：在這裡平滑縮小，畫的時候就不用縮放
            const int w = std::max(1, int(t.w * k + 0.5)), h = std::max(1, int(t.h * k + 0.5));
            if (HBITMAP s = Shrink(t.bmp, t.w, t.h, w, h)) {
                DeleteObject(t.bmp);
                t.bmp = s;
                t.w = w;
                t.h = h;
            }
        }
    }
    auto old = g.thumbs.find(d->key);
    if (old != g.thumbs.end() && old->second.bmp) DeleteObject(old->second.bmp);
    g.thumbs[d->key] = t;
    g.thumbPending.erase(d->key);
    delete d;
    if (g.grid) InvalidateRect(g.list, nullptr, FALSE);
}

// ---------------------------------------------------------------- 側欄與分頁的資料夾圖示
// 比清單的 16px 大，所以不用系統小圖示清單，而是直接要指定尺寸的圖示（資料夾有自訂圖示就用自訂的）。

struct PathImg {
    Thumb t;
    HICON icon = nullptr;
};
std::unordered_map<std::wstring, PathImg> g_pathImgs;
unsigned g_pathImgGen = 0;  // 每清一次加一：用這些圖示畫好的快取（側欄）要跟著重畫
unsigned g_iconEpoch = 1;  // 重新整理或變更顯示比例後，忽略舊尺寸的背景結果

int PathIconSize() { return S(20); }
int PathIconX(const RECT& row) { return row.left + S(10); }  // 側欄與分頁裡圖示的左緣；區段標題的圖示也對齊這裡

// 本機固定磁碟。雲端或外接磁碟讀檔案內容（縮圖、自訂圖示）可能要下載或等很久。
bool IsFixedDrive(const std::wstring& path) {
    if (path.size() < 2 || path[1] != L':') return false;
    const wchar_t root[4] = {path[0], L':', L'\\', 0};
    return GetDriveTypeW(root) == DRIVE_FIXED;
}

// 分頁和格狀檢視共用同一個本機 ICO 來源，略過 Shell 依尺寸分開的快取。
struct FolderArt {
    std::wstring file;
    uint64_t iniTime = 0, iconTime = 0;
    HICON tabIcon = nullptr, gridIcon = nullptr;
    int cell = -1;
    ~FolderArt() {
        if (tabIcon) DestroyIcon(tabIcon);
        if (gridIcon) DestroyIcon(gridIcon);
    }
};
std::unordered_map<std::wstring, FolderArt> g_folderArt;

uint64_t ArtTime(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return 0;
    return (uint64_t(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
}

std::wstring LocalIconFile(const std::wstring& dir, const std::wstring& ini) {
    wchar_t buf[4096]{}, full[4096]{};
    if (GetPrivateProfileStringW(L".ShellClassInfo", L"IconResource", L"", buf, ARRAYSIZE(buf), ini.c_str()))
        PathParseIconLocationW(buf);
    else
        GetPrivateProfileStringW(L".ShellClassInfo", L"IconFile", L"", buf, ARRAYSIZE(buf), ini.c_str());
    PathUnquoteSpacesW(buf);
    if (_wcsicmp(PathFindExtensionW(buf), L".ico")) return {};
    DWORD n = ExpandEnvironmentStringsW(buf, full, ARRAYSIZE(full));
    if (!n || n > ARRAYSIZE(full)) return {};
    std::wstring file = PathIsRelativeW(full) ? dir + L"\\" + full : std::wstring(full);
    return IsFixedDrive(file) ? file : L"";
}

HICON FolderIcon(const std::wstring& dir, int cell = -1) {
    auto [it, fresh] = g_folderArt.try_emplace(dir);
    auto& art = it->second;
    if (cell >= 0) art.cell = cell;
    if (fresh && IsFixedDrive(dir)) {
        const std::wstring ini = dir + L"\\desktop.ini";
        art.iniTime = ArtTime(ini);
        if (art.iniTime) {
            art.file = LocalIconFile(dir, ini);
            art.iconTime = ArtTime(art.file);
        }
    }
    if (!art.iconTime) return nullptr;
    HICON& icon = cell < 0 ? art.tabIcon : art.gridIcon;
    const int size = cell < 0 ? PathIconSize() : ThumbSize().cy;
    if (!icon) icon = (HICON)LoadImageW(nullptr, art.file.c_str(), IMAGE_ICON, size, size, LR_LOADFROMFILE);
    return icon;
}

void CheckFolderIcons() {
    bool changed = false;
    for (auto it = g_folderArt.begin(); it != g_folderArt.end();) {
        const auto& [dir, art] = *it;
        int i = art.cell;
        bool visible = g.grid && i >= 0 && i < (int)g.items.size() && g.items[i].path == dir && ListView_IsItemVisible(g.list, i);
        if (!visible) {
            for (const auto& t : g.tabs) if (t.dir == dir) visible = true;
            for (const auto& p : g.pins) if (p.path == dir) visible = true;
        }
        if (!visible) {
            it = g_folderArt.erase(it);
        } else if (IsFixedDrive(dir) && (ArtTime(dir + L"\\desktop.ini") != art.iniTime || ArtTime(art.file) != art.iconTime)) {
            it = g_folderArt.erase(it);
            changed = true;
        } else ++it;
    }
    if (changed) {
        ++g_pathImgGen;
        InvalidateRect(g.wnd, nullptr, FALSE);
        InvalidateRect(g.list, nullptr, FALSE);
    }
}

void ClearPathImages() {
    ++g_iconEpoch;
    g_folderArt.clear();
    for (auto& kv : g_pathImgs) {
        if (kv.second.t.bmp) DeleteObject(kv.second.t.bmp);
        if (kv.second.icon) DestroyIcon(kv.second.icon);
    }
    g_pathImgs.clear();
    ++g_pathImgGen;
}

// 查過就記住。只向系統查本機固定磁碟上的：網路或雲端磁碟可能一查就卡很久，改用通用的資料夾／磁碟圖示。
const PathImg& PathImage(const std::wstring& path) {
    const std::wstring key = Lower(path);
    auto [it, fresh] = g_pathImgs.try_emplace(key);
    auto& pi = it->second;
    if (!fresh) return pi;
    const int sz = PathIconSize();
    if (IsFixedDrive(path)) {
        QueueImage({key, path, {sz, sz}, g_iconEpoch});
    } else {
        SHSTOCKICONINFO si{sizeof(si)};
        const SHSTOCKICONID id = path.size() <= 3 ? SIID_DRIVENET : SIID_FOLDER;
        if (SUCCEEDED(SHGetStockIconInfo(id, SHGSI_ICONLOCATION, &si))) SHDefExtractIconW(si.szPath, si.iIcon, 0, &pi.icon, nullptr, sz);
    }
    return pi;
}

void OnPathImage(ThumbDone* done) {
    auto it = g_pathImgs.find(done->key);
    if (done->bmp && done->iconEpoch == g_iconEpoch && it != g_pathImgs.end()) {
        it->second.t = MakeThumb(done->bmp);
        ++g_pathImgGen;
        InvalidateRect(g.wnd, nullptr, FALSE);
    } else if (done->bmp) DeleteObject(done->bmp);
    delete done;
}

// 畫在 r 的左邊、垂直置中；回傳文字可以開始的 x。
int DrawPathIcon(HDC dc, const std::wstring& path, const RECT& r) {
    const int sz = PathIconSize(), x = PathIconX(r), y = (r.top + r.bottom - sz) / 2;
    if (HICON icon = FolderIcon(path)) {
        DrawIconEx(dc, x, y, icon, sz, sz, 0, nullptr, DI_NORMAL);
        return x + sz + S(8);
    }
    const PathImg& pi = PathImage(path);
    if (pi.icon) {
        DrawIconEx(dc, x, y, pi.icon, sz, sz, 0, nullptr, DI_NORMAL);
    } else if (pi.t.bmp) {
        DrawThumb(dc, pi.t, x + (sz - pi.t.w) / 2, y + (sz - pi.t.h) / 2, pi.t.w, pi.t.h);
    } else if (g.sysIml) {
        ImageList_Draw(g.sysIml, g.iconDir, dc, x + (sz - g.iconW) / 2, y + (sz - g.iconH) / 2, ILD_TRANSPARENT);
    }
    return x + sz + S(8);
}

// ---------------------------------------------------------------- 資料夾內容

bool LoadDir(const std::wstring& dir, std::vector<Item>& out) {
    out.clear();
    std::wstring base = dir;
    if (base.back() != L'\\') base += L'\\';
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((L"\\\\?\\" + base + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        const DWORD at = fd.dwFileAttributes;
        const wchar_t* nm = fd.cFileName;
        if (nm[0] == L'.' && (!nm[1] || (nm[1] == L'.' && !nm[2]))) continue;
        if ((at & FILE_ATTRIBUTE_HIDDEN) && (at & FILE_ATTRIBUTE_SYSTEM)) continue;
        Item it;
        it.name = nm;
        it.path = base + it.name;
        it.dir = (at & FILE_ATTRIBUTE_DIRECTORY) != 0;
        it.hidden = (at & FILE_ATTRIBUTE_HIDDEN) != 0;
        it.custom = it.dir && (at & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM));
        it.size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        it.mtime = fd.ftLastWriteTime;
        it.stat = true;
        out.push_back(std::move(it));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return true;
}

void SortItems(std::vector<Item>& v, SortPref sp) {
    std::sort(v.begin(), v.end(), [&](const Item& a, const Item& b) {
        if (a.dir != b.dir) return a.dir;
        int c = 0;
        if (sp.col == 1) c = CompareFileTime(&a.mtime, &b.mtime);
        else if (sp.col == 2) c = a.size < b.size ? -1 : a.size > b.size ? 1 : 0;
        if (c != 0) return sp.desc ? c > 0 : c < 0;
        c = StrCmpLogicalW(a.name.c_str(), b.name.c_str());
        return sp.col == 0 && sp.desc ? c > 0 : c < 0;
    });
}

void Stat(Item& it) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    it.stat = true;
    if (!GetFileAttributesExW(it.path.c_str(), GetFileExInfoStandard, &d)) {
        it.missing = true;
        return;
    }
    it.missing = false;
    it.dir = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    it.hidden = (d.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
    it.custom = it.dir && (d.dwFileAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM));
    it.size = ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    it.mtime = d.ftLastWriteTime;
}

// 搜尋模式一定有焦點項目（第一筆）；瀏覽模式沒有選取時回傳 -1，避免 Enter 誤開第一個項目。
int Focused() {
    int i = ListView_GetNextItem(g.list, -1, LVNI_FOCUSED);
    if (i < 0) i = ListView_GetNextItem(g.list, -1, LVNI_SELECTED);
    return i;
}

std::vector<std::wstring> SelectedPaths() {
    std::vector<std::wstring> out;
    for (int i = -1; (i = ListView_GetNextItem(g.list, i, LVNI_SELECTED)) >= 0;)
        if (i < (int)g.items.size()) out.push_back(g.items[i].path);
    return out;
}

void FitGrid() {
    RECT rc;
    GetClientRect(g.listGrid, &rc);
    const SIZE ts = ThumbSize();
    const int cols = std::max(1, (int)rc.right / (int)(ts.cx + S(20)));
    ListView_SetIconSpacing(g.listGrid, rc.right / cols, ts.cy + S(46));
}

// focusName：把焦點放在該項目上但不選取（例如回上層後停在剛離開的資料夾）。
// 不自動選取是刻意的：Delete 只作用於使用者自己選的項目。
void SetItems(const std::wstring& focusName, bool selectFirst) {
    const int n = (int)g.items.size();
    ListView_SetItemCountEx(g.list, n, 0);
    if (g.grid) FitGrid();  // 項目數決定有沒有捲軸，捲軸又影響可用寬度，所以設完數量再排
    ListView_SetItemState(g.list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    int f = selectFirst && n ? 0 : -1;
    if (!focusName.empty())
        for (int i = 0; i < n; ++i)
            if (_wcsicmp(g.items[i].name.c_str(), focusName.c_str()) == 0) {
                f = i;
                break;
            }
    if (f >= 0) {
        ListView_SetItemState(g.list, f, LVIS_FOCUSED | (selectFirst ? LVIS_SELECTED : 0), LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(g.list, f, FALSE);
    }
    if (!g.grid) ListView_SetColumnWidth(g.listRows, 0, LVSCW_AUTOSIZE_USEHEADER);  // 縮圖檢視時清單是藏著的，切回來會再經過這裡
    InvalidateRect(g.list, nullptr, FALSE);
    InvalidateRect(g.wnd, nullptr, FALSE);
}

// 搜尋結果一律用清單；資料夾依使用者設定，沒設定過的預設縮圖（見 g.autoGrid）。
// 切換後呼叫端要接著呼叫 SetItems，把項目數交給新顯示的控制項。
void ApplyViewMode() {
    const int pref = PrefFor(g.dir).view;
    const bool want = !g.searching() && (pref == 1 || (pref == -1 && g.autoGrid));
    if (want == g.grid) return;
    g.grid = want;
    HWND old = g.list;
    g.list = want ? g.listGrid : g.listRows;
    ListView_SetItemCountEx(old, 0, 0);
    ShowWindow(old, SW_HIDE);
    ShowWindow(g.list, SW_SHOWNA);
}


void SetViewPref(int view) {
    SortPref sp = PrefFor(g.dir);
    sp.view = view;
    g.sortPrefs[Lower(g.dir)] = sp;
    SaveSortPrefs();
    const int f = ListView_GetNextItem(g.list, -1, LVNI_FOCUSED);
    const std::wstring focus = f >= 0 && f < (int)g.items.size() ? g.items[f].name : L"";
    ApplyViewMode();
    SetItems(focus, false);
}

void UpdateView() {
    wchar_t buf[512];
    GetWindowTextW(g.edit, buf, _countof(buf));
    g.terms = SplitLower(buf, L" \u3000\\/");
    if (g.terms.size() > 8) g.terms.resize(8);
    g.note.clear();
    if (!g.searching()) {
        g.items = g.dirItems;
        ApplyViewMode();
        SetItems(L"", false);
        return;
    }
    ApplyViewMode();
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    std::vector<Item> out;
    // 目前資料夾裡直接符合的：即時讀取，不依賴索引的新舊。
    if (g.dirLow.empty()) {  // 小寫的名稱每個資料夾只轉一次，之後每打一個字都重複用
        g.dirLow.resize(g.dirItems.size());
        for (size_t i = 0; i < g.dirItems.size(); ++i) g.dirLow[i] = Lower(g.dirItems[i].name);
    }
    std::vector<uint32_t> here;  // 符合的是 dirItems 的第幾個
    for (size_t i = 0; i < g.dirItems.size(); ++i) {
        const std::wstring& low = g.dirLow[i];
        bool all = true;
        for (const auto& t : g.terms) all = all && low.find(t) != std::wstring::npos;
        if (!all) continue;
        out.push_back(g.dirItems[i]);
        out.back().loc = L"這個資料夾";
        here.push_back((uint32_t)i);
    }
    size_t total = out.size();
    if (g.localSearch) {
        std::vector<std::pair<float, const LocalEntry*>> m;
        for (const LocalEntry& e : g.local) {
            float s = -e.depth * 2.0f - e.lname.size() * 0.3f;
            bool all = true;
            for (const auto& t : g.terms) {
                const size_t at = e.lname.find(t);
                if (at == std::wstring::npos) { all = false; break; }
                if (at == 0) s += 10.0f;
                if (e.lname == t) s += 40.0f;
            }
            if (all) m.push_back({s, &e});
        }
        const size_t k = std::min<size_t>(m.size(), 500);
        std::partial_sort(m.begin(), m.begin() + k, m.end(), [](const auto& x, const auto& y) {
            return x.first != y.first ? x.first > y.first : StrCmpLogicalW(x.second->path.c_str(), y.second->path.c_str()) < 0;
        });
        for (size_t i = 0; i < k; ++i) {
            const LocalEntry& e = *m[i].second;
            Item it;
            it.path = e.path;
            it.name = NameOf(e.path);
            it.dir = e.dir;
            it.hidden = e.hidden;
            it.loc = Crumb(ParentOf(e.path));
            out.push_back(std::move(it));
        }
        total = out.size() + (m.size() - k);
    } else if (g.ix) {
        if (g.frecDirty) {
            ApplyHistory(*g.ix);
            g.frecDirty = false;
        }
        const Index& ix = *g.ix;
        if (g.boostDir != g.dir) {
            g.boostId = Resolve(ix, g.dir);
            g.boostDir = g.dir;
        }
        if (g.favDirty) {
            g.favIds.clear();
            for (const Pin& p : g.pins)
                if (!p.drive)
                    if (const uint32_t id = Resolve(ix, p.path); id != NONE) g.favIds.push_back(id);
            g.favDirty = false;
        }
        std::vector<Hit> hits;
        size_t found = 0;
        Search(ix, g.terms, g.boostId, g.favIds, 500, hits, found);
        // 目前資料夾裡的項目上面已經列過了（即時讀的），索引裡的同一筆不要再出現一次。
        // 只有父節點就是目前資料夾的結果才可能重複，碰到了才把上面那些名稱整理成集合。
        std::unordered_set<std::wstring> seen;
        bool seenReady = false;
        out.reserve(out.size() + hits.size());
        for (const Hit& h : hits) {
            const uint32_t par = ix.parent[h.id];
            if (par == g.boostId && par != NONE) {
                if (!seenReady) {
                    for (uint32_t i : here) seen.insert(g.dirLow[i]);
                    seenReady = true;
                }
                if (seen.count(Lower(std::wstring(ix.name(h.id))))) continue;
            }
            Item it;
            it.path = ix.path(h.id);
            it.name = par == NONE ? it.path : std::wstring(ix.name(h.id));
            it.dir = ix.isDir(h.id);
            it.locLater = par != NONE;  // 一次最多五百筆，畫面上只看得到二三十筆：位置文字等畫到了再整理
            out.push_back(std::move(it));
        }
        total = out.size() + (found - hits.size());
    }
    g.items = std::move(out);
    g.total = total;
    g.ms = MsSince(t0);
    SetItems(L"", true);
    if (g.demo) Logf(L"search	" + std::wstring(g.localSearch ? L"[here] " : L"") + buf + L"	" + Num(total) + L" hits	" + Fmt(L"%.2f ms", g.ms));
}

void Watch() {
    if (g.watch != INVALID_HANDLE_VALUE) FindCloseChangeNotification(g.watch);
    g.watch = FindFirstChangeNotificationW(g.dir.c_str(), FALSE,
                                           FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                                               FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
}

// 背景列出 g.dir 底下所有項目（含子資料夾）。不跟著連結（junction）走，避免繞圈。
void StartLocalScan() {
    g.local.clear();
    g.localReady = false;
    const uint32_t gen = ++g.localGen;
    std::thread([gen, root = g.dir, wnd = g.wnd] {
        auto* r = new LocalScan{gen, {}};
        std::vector<std::pair<std::wstring, int>> stack{{root, 0}};
        WIN32_FIND_DATAW fd;
        size_t scanned = 0;
        while (!stack.empty() && scanned < 3000000 && gen == g.localGen) {
            auto [d, depth] = std::move(stack.back());
            stack.pop_back();
            if (d.back() != L'\\') d += L'\\';
            HANDLE h = FindFirstFileExW((L"\\\\?\\" + d + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                        FIND_FIRST_EX_LARGE_FETCH);
            if (h == INVALID_HANDLE_VALUE) continue;
            do {
                const DWORD at = fd.dwFileAttributes;
                const wchar_t* nm = fd.cFileName;
                if (nm[0] == L'.' && (!nm[1] || (nm[1] == L'.' && !nm[2]))) continue;
                if ((at & FILE_ATTRIBUTE_HIDDEN) && (at & FILE_ATTRIBUTE_SYSTEM)) continue;
                ++scanned;
                const bool dir = (at & FILE_ATTRIBUTE_DIRECTORY) != 0;
                const bool descend = dir && !(at & FILE_ATTRIBUTE_REPARSE_POINT);
                if (!depth && !descend) continue;
                std::wstring path = d + nm;
                if (descend) stack.emplace_back(path, depth + 1);
                if (depth)  // 目前資料夾的項目已由 g.dirItems 提供。
                    r->v.push_back({std::move(path), Lower(nm), depth, dir, (at & FILE_ATTRIBUTE_HIDDEN) != 0});
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        PostMessageW(wnd, WM_APP_LOCAL, 0, (LPARAM)r);
    }).detach();
}

void SetSearchScope(bool local) {
    g.localSearch = local;
    SendMessageW(g.edit, EM_SETCUEBANNER, TRUE, (LPARAM)(local ? L"搜尋這個資料夾" : L"搜尋"));
    if (local) StartLocalScan();
    else {
        ++g.localGen;  // 讓還在跑的掃描停下
        g.local.clear();
        g.local.shrink_to_fit();
        g.localReady = false;
    }
}

bool Navigate(std::wstring path, bool push = true, const std::wstring& focusName = L"") {
    path = Trim(std::move(path));
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    std::vector<Item> items;
    if (path.empty() || !LoadDir(path, items)) {
        g.note = L"無法開啟：" + path;
        InvalidateRect(g.wnd, nullptr, FALSE);
        return false;
    }
    SortItems(items, PrefFor(path));
    const double listMs = MsSince(t0);
    g.dir = path;
    g.dirItems = std::move(items);
    g.dirLow.clear();
    if (push) {
        if (g.navPos + 1 < (int)g.nav.size()) g.nav.resize(g.navPos + 1);
        if (g.nav.empty() || _wcsicmp(g.nav.back().c_str(), path.c_str()) != 0) g.nav.push_back(path);
        g.navPos = (int)g.nav.size() - 1;
    }
    g.quiet = true;
    SetWindowTextW(g.edit, L"");
    g.quiet = false;
    g.terms.clear();
    g.note.clear();
    if (g.localSearch) SetSearchScope(false);
    g.items = g.dirItems;
    if (g.tab < (int)g.tabs.size()) g.tabs[g.tab].dir = path;
    DropThumbRequests();
    // 沒設定過的資料夾預設用縮圖；雲端或外接磁碟產生縮圖要下載檔案內容，例外（除非列在 g_gridDrives）
    g.autoGrid = IsFixedDrive(path) || (path.size() >= 2 && path[1] == L':' && g_gridDrives.find((wchar_t)towlower(path[0])) != std::wstring::npos);
    ApplyViewMode();
    SetItems(focusName, false);
    Watch();
    SetWindowTextW(g.wnd, (NameOf(path) + (g.demo ? L" — Folder 測試版" : L" — Folder")).c_str());
    if (IsWindowVisible(g.wnd)) {
        UpdateWindow(g.wnd);
        UpdateWindow(g.list);
    }
    const double totalMs = MsSince(t0);
    Bump(path);
    wchar_t b[96];
    swprintf_s(b, L"\t%zu items\tlist %.2f ms\ttotal %.2f ms", g.items.size(), listMs, totalMs);
    Logf(L"nav\t" + path + b);
    return true;
}

void GoUp() {
    const std::wstring parent = ParentOf(g.dir);
    if (!parent.empty()) Navigate(parent, true, NameOf(g.dir));
}
void GoHistory(int delta) {
    const int p = g.navPos + delta;
    if (p < 0 || p >= (int)g.nav.size()) return;
    g.navPos = p;
    Navigate(g.nav[p], false);
}

// ---------------------------------------------------------------- 分頁

// 把作用中分頁的即時狀態存回 tabs。
void StashTab() {
    if (g.tab >= (int)g.tabs.size()) return;
    Tab& t = g.tabs[g.tab];
    t.dir = g.dir;
    t.nav = g.nav;
    t.navPos = g.navPos;
    const int f = g.searching() ? -1 : ListView_GetNextItem(g.list, -1, LVNI_FOCUSED);
    t.focus = f >= 0 && f < (int)g.items.size() ? g.items[f].name : L"";
}

int bgTabs = 0;  // 目前分頁後面已經用中鍵在背景開了幾個：下一個排在它們後面

void LoadTab(int i) {
    bgTabs = 0;
    g.tab = i;
    g.nav = g.tabs[i].nav;
    g.navPos = g.tabs[i].navPos;
    std::wstring d = g.tabs[i].dir;
    while (!d.empty() && !PathIsDirectoryW(d.c_str())) d = ParentOf(d);  // 資料夾在背景被刪掉了：退到還存在的上層
    if (d.empty()) d = L"C:\\";
    if (!Navigate(d, g.nav.empty(), g.tabs[i].focus)) InvalidateRect(g.wnd, nullptr, FALSE);
}

void SwitchTab(int i) {
    if (i < 0 || i >= (int)g.tabs.size() || i == g.tab) return;
    StashTab();
    LoadTab(i);
}

void NewTab(const std::wstring& path, const std::wstring& focus = L"") {
    StashTab();
    Tab t;
    t.dir = path;
    t.focus = focus;
    g.tabs.insert(g.tabs.begin() + g.tab + 1, t);
    LoadTab(g.tab + 1);
}

void Reload();

// 開資料夾：已經有分頁開著它就切過去（停在 focus 上），沒有才開新分頁。
void OpenTab(std::wstring path, const std::wstring& focus = L"") {
    path = Trim(std::move(path));
    StashTab();
    for (int i = 0; i < (int)g.tabs.size(); ++i) {
        if (_wcsicmp(g.tabs[i].dir.c_str(), path.c_str()) != 0) continue;
        if (g.demo) Logf(L"tab	reuse " + std::to_wstring(i + 1) + L" of " + std::to_wstring(g.tabs.size()) + L"	" + path);
        if (i != g.tab) {
            if (!focus.empty()) g.tabs[i].focus = focus;
            LoadTab(i);
        } else if (g.searching()) {
            Navigate(g.tabs[i].dir, false, focus);  // 就是這個分頁：收起搜尋，回到資料夾
        } else if (!focus.empty()) {
            Reload();  // 剛下載的檔案可能還沒被變動通知讀進來
            SetItems(focus, false);
        }
        InvalidateRect(g.wnd, nullptr, FALSE);
        return;
    }
    NewTab(path, focus);
    if (g.demo) Logf(L"tab	new, now " + std::to_wstring(g.tabs.size()) + L"	" + path);
}

// 中鍵：在背景開分頁，畫面留在原地；已經有分頁開著這個資料夾就什麼都不做。
void OpenTabBackground(std::wstring path) {
    path = Trim(std::move(path));
    for (const Tab& t : g.tabs)
        if (_wcsicmp(t.dir.c_str(), path.c_str()) == 0) {
            if (g.demo) Logf(L"tab	background: already open	" + path);
            return;
        }
    Tab t;
    t.dir = path;
    const int at = std::min(g.tab + 1 + bgTabs, (int)g.tabs.size());
    g.tabs.insert(g.tabs.begin() + at, t);
    ++bgTabs;
    if (g.demo) Logf(L"tab	background: new at " + std::to_wstring(at + 1) + L" of " + std::to_wstring(g.tabs.size()) + L", current " +
                     std::to_wstring(g.tab + 1) + L"	" + path);
    InvalidateRect(g.wnd, nullptr, FALSE);
}

void CloseTab(int i) {
    bgTabs = 0;
    if (g.tabs.size() <= 1 || i < 0 || i >= (int)g.tabs.size()) return;
    if (i == g.tab) {
        g.tabs.erase(g.tabs.begin() + i);
        LoadTab(std::min(i, (int)g.tabs.size() - 1));
    } else {
        StashTab();
        g.tabs.erase(g.tabs.begin() + i);
        if (i < g.tab) --g.tab;
        InvalidateRect(g.wnd, nullptr, FALSE);
    }
}

// 拖曳分頁：把 from 移到 to，作用中分頁跟著移動後的位置走。
void MoveTab(int from, int to) {
    const int n = (int)g.tabs.size();
    if (from == to || from < 0 || to < 0 || from >= n || to >= n) return;
    bgTabs = 0;
    Tab t = std::move(g.tabs[from]);
    g.tabs.erase(g.tabs.begin() + from);
    g.tabs.insert(g.tabs.begin() + to, std::move(t));
    if (g.tab == from) g.tab = to;
    else if (from < g.tab && g.tab <= to) --g.tab;
    else if (to <= g.tab && g.tab < from) ++g.tab;
}

// 第一行是作用中分頁的編號，之後每行一個分頁：資料夾 \t 上一頁位置 \t 焦點項目 \t 上一頁／下一頁清單…
// （路徑和檔名都不可能含 Tab，所以直接用 Tab 分隔）。舊版只存資料夾，讀取時兩種都認得。
void SaveState() {
    StashTab();
    std::string out = std::to_string(g.tab) + "\n";
    for (const Tab& t : g.tabs) {
        out += U8(t.dir) + "\t" + std::to_string(t.navPos) + "\t" + U8(t.focus);
        for (const auto& p : t.nav) out += "\t" + U8(p);
        out += "\n";
    }
    WriteAll(g.dataDir + L"\\fm-state.txt", out);
}

// 自動更新重啟時，分頁之外還要接上的東西：過濾文字、捲動位置、選取的項目。只在重啟那一刻寫，新版讀完就刪。
void SaveResume() {
    wchar_t buf[512];
    GetWindowTextW(g.edit, buf, _countof(buf));
    const int f = ListView_GetNextItem(g.list, -1, LVNI_FOCUSED);
    std::string out = U8(buf) + "\n" + std::to_string(ListView_GetTopIndex(g.list)) + "\n" +
                      (f >= 0 && f < (int)g.items.size() ? U8(g.items[f].path) : "") + "\n";
    for (int i = -1; (i = ListView_GetNextItem(g.list, i, LVNI_SELECTED)) >= 0;)  // 用完整路徑：搜尋結果裡同名的很多
        if (i < (int)g.items.size()) out += U8(g.items[i].path) + "\n";
    WriteAll(g.dataDir + L"\\fm-resume.txt", out);
}

void LoadResume() {
    const std::wstring file = g.dataDir + L"\\fm-resume.txt";
    const std::wstring all = W16(ReadAll(file));
    DeleteFileW(file.c_str());
    std::vector<std::wstring> lines;
    for (size_t i = 0; i <= all.size();) {
        size_t e = all.find(L'\n', i);
        if (e == std::wstring::npos) e = all.size();
        lines.push_back(all.substr(i, e - i));
        i = e + 1;
    }
    if (lines.size() < 3) return;
    if (!lines[0].empty()) {
        SetWindowTextW(g.edit, lines[0].c_str());  // EN_CHANGE 會跑 UpdateView
        SendMessageW(g.edit, EM_SETSEL, lines[0].size(), lines[0].size());
    }
    std::unordered_set<std::wstring> sel;
    for (size_t i = 3; i < lines.size(); ++i)
        if (!lines[i].empty()) sel.insert(Lower(lines[i]));
    const std::wstring focus = Lower(lines[2]);
    const int n = (int)g.items.size();
    ListView_SetItemState(g.list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    for (int i = 0; i < n; ++i) {
        const std::wstring p = Lower(g.items[i].path);
        UINT st = (sel.count(p) ? LVIS_SELECTED : 0) | (p == focus ? LVIS_FOCUSED : 0);
        if (st) ListView_SetItemState(g.list, i, st, st);
    }
    const int top = _wtoi(lines[1].c_str());
    if (top > 0 && top < n) {  // 先捲到底再捲回來，原本最上面那一項就會在最上面
        ListView_EnsureVisible(g.list, n - 1, FALSE);
        ListView_EnsureVisible(g.list, top, FALSE);
    }
}

void SelectByName(const std::wstring& name);

// 資料夾內容變動後重新讀取，保留選取與捲動位置。
void Reload() {
    if (ListView_GetEditControl(g.list)) {  // 正在重新命名，稍後再試
        SetTimer(g.wnd, T_RELOAD, 500, nullptr);
        return;
    }
    std::vector<Item> items;
    if (!LoadDir(g.dir, items) || !PathIsDirectoryW(g.dir.c_str())) {  // 資料夾被刪掉或改名了
        std::wstring p = ParentOf(g.dir);
        while (!p.empty() && !PathIsDirectoryW(p.c_str())) p = ParentOf(p);
        if (!p.empty()) Navigate(p);
        return;
    }
    SortItems(items, PrefFor(g.dir));
    g.dirItems = std::move(items);
    g.dirLow.clear();
    if (g.searching()) {
        for (Item& it : g.items) it.stat = false;  // 重新檢查搜尋結果是否還存在
        InvalidateRect(g.list, nullptr, FALSE);
        return;
    }
    std::unordered_set<std::wstring> sel;
    for (int i = -1; (i = ListView_GetNextItem(g.list, i, LVNI_SELECTED)) >= 0;) sel.insert(Lower(g.items[i].name));
    const int fi = ListView_GetNextItem(g.list, -1, LVNI_FOCUSED);
    const std::wstring focus = fi >= 0 ? Lower(g.items[fi].name) : L"";
    g.items = g.dirItems;
    ListView_SetItemCountEx(g.list, (int)g.items.size(), LVSICF_NOSCROLL);
    ListView_SetItemState(g.list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    for (int i = 0; i < (int)g.items.size(); ++i) {
        const std::wstring low = Lower(g.items[i].name);
        const UINT st = (sel.count(low) ? LVIS_SELECTED : 0) | (low == focus && !focus.empty() ? LVIS_FOCUSED : 0);
        if (st) ListView_SetItemState(g.list, i, st, LVIS_SELECTED | LVIS_FOCUSED);
    }
    if (!g.grid) ListView_SetColumnWidth(g.listRows, 0, LVSCW_AUTOSIZE_USEHEADER);
    if (!g.selectAfterReload.empty()) {
        SelectByName(g.selectAfterReload);
        g.selectAfterReload.clear();
    }
    InvalidateRect(g.list, nullptr, FALSE);
    InvalidateRect(g.wnd, nullptr, FALSE);
}

void SelectByName(const std::wstring& name) {
    for (int i = 0; i < (int)g.items.size(); ++i) {
        if (_wcsicmp(g.items[i].name.c_str(), name.c_str()) != 0) continue;
        ListView_SetItemState(g.list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_SetItemState(g.list, i, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(g.list, i, FALSE);
        return;
    }
}

// ---------------------------------------------------------------- 檔案操作（都交給 Shell）

ComPtr<IFileOperation> NewOp(DWORD flags, HWND owner = g.wnd) {
    ComPtr<IFileOperation> op;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op)))) {
        if (owner) op->SetOwnerWindow(owner);
        op->SetOperationFlags(flags);
    }
    return op;
}

bool OpRename(const std::wstring& path, const std::wstring& newName, bool silent = false) {
    ComPtr<IShellItem> item;
    auto op = NewOp(FOF_ALLOWUNDO | (silent ? FOF_NO_UI : 0));
    if (!op || FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item)))) return false;
    return SUCCEEDED(op->RenameItem(item.Get(), newName.c_str(), nullptr)) && SUCCEEDED(op->PerformOperations());
}

// 刪除到資源回收筒，permanent 則永久刪除。確認由呼叫端自己問過，這裡不再讓系統問第二次；
// 但無法放進資源回收筒、會變成永久刪除時，系統仍會警告（FOF_WANTNUKEWARNING）。
bool OpDelete(const std::vector<std::wstring>& paths, bool silent = false, bool permanent = false) {
    const DWORD mode = permanent ? 0 : FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE | FOF_WANTNUKEWARNING;
    auto op = NewOp(mode | FOF_NOCONFIRMATION | (silent ? FOF_NO_UI : 0), nullptr);
    if (!op) return false;
    int queued = 0;
    for (const auto& p : paths) {
        ComPtr<IShellItem> item;
        if (SUCCEEDED(SHCreateItemFromParsingName(p.c_str(), nullptr, IID_PPV_ARGS(&item))) &&
            SUCCEEDED(op->DeleteItem(item.Get(), nullptr)))
            ++queued;
    }
    return queued && SUCCEEDED(op->PerformOperations());
}

std::wstring OpNewFolder(const std::wstring& dir) {
    std::wstring base = dir;
    if (base.back() != L'\\') base += L'\\';
    for (int i = 1; i < 1000; ++i) {
        std::wstring p = base + L"新增資料夾" + (i > 1 ? L" (" + std::to_wstring(i) + L")" : L"");
        if (CreateDirectoryW(p.c_str(), nullptr)) return p;
        if (GetLastError() != ERROR_ALREADY_EXISTS) break;
    }
    return L"";
}

ComPtr<IDataObject> DataObjectFor(const std::vector<std::wstring>& paths) {
    std::vector<PIDLIST_ABSOLUTE> pidls;
    for (const auto& p : paths) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(SHParseDisplayName(p.c_str(), nullptr, &pidl, 0, nullptr))) pidls.push_back(pidl);
    }
    ComPtr<IDataObject> obj;
    ComPtr<IShellItemArray> arr;
    if (!pidls.empty() &&
        SUCCEEDED(SHCreateShellItemArrayFromIDLists((UINT)pidls.size(), (PCIDLIST_ABSOLUTE_ARRAY)pidls.data(), &arr)))
        arr->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&obj));
    for (auto p : pidls) CoTaskMemFree(p);
    return obj;
}

FORMATETC EffectFormat() {
    return {(CLIPFORMAT)RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
}

void CopySelection(bool cut) {
    auto obj = DataObjectFor(SelectedPaths());
    if (!obj) return;
    FORMATETC fe = EffectFormat();
    STGMEDIUM sm{};
    sm.tymed = TYMED_HGLOBAL;
    sm.hGlobal = GlobalAlloc(GHND, sizeof(DWORD));
    if (sm.hGlobal) {
        *(DWORD*)GlobalLock(sm.hGlobal) = cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        GlobalUnlock(sm.hGlobal);
        if (FAILED(obj->SetData(&fe, &sm, TRUE))) GlobalFree(sm.hGlobal);
    }
    OleSetClipboard(obj.Get());
    g.note = (cut ? L"已剪下 " : L"已複製 ") + Num(SelectedPaths().size()) + L" 個項目";
    InvalidateRect(g.wnd, nullptr, FALSE);
}

// 遠端桌面（VPS）、壓縮檔、手機等複製來的是「虛擬檔案」：只有 FileGroupDescriptor + FileContents，沒有 CF_HDROP 路徑。
bool ClipboardHasFiles() {
    static const UINT desc = RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW);
    return IsClipboardFormatAvailable(CF_HDROP) || IsClipboardFormatAvailable(desc);
}

void Paste() {
    if (g.searching()) return;
    ComPtr<IDataObject> obj;
    ComPtr<IShellItem> dest;
    if (FAILED(OleGetClipboard(&obj)) || !obj) return;
    if (FAILED(SHCreateItemFromParsingName(g.dir.c_str(), nullptr, IID_PPV_ARGS(&dest)))) return;
    if (!IsClipboardFormatAvailable(CF_HDROP)) {
        // 虛擬檔案交給目的資料夾的 drop target，和檔案總管貼上走同一條路；完成後由資料夾監看自動重新整理。
        ComPtr<IDropTarget> dt;
        if (FAILED(dest->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(&dt)))) return;
        POINTL pt{};
        DWORD effect = DROPEFFECT_COPY;
        if (SUCCEEDED(dt->DragEnter(obj.Get(), MK_LBUTTON, pt, &effect)) && (effect & DROPEFFECT_COPY)) {
            effect = DROPEFFECT_COPY;
            dt->Drop(obj.Get(), MK_LBUTTON, pt, &effect);
        } else {
            dt->DragLeave();
        }
        return;
    }
    DWORD effect = DROPEFFECT_COPY;
    FORMATETC fe = EffectFormat();
    STGMEDIUM sm{};
    if (SUCCEEDED(obj->GetData(&fe, &sm))) {
        if (auto* p = (DWORD*)GlobalLock(sm.hGlobal)) {
            effect = *p;
            GlobalUnlock(sm.hGlobal);
        }
        ReleaseStgMedium(&sm);
    }
    const bool move = (effect & DROPEFFECT_MOVE) != 0;
    // 貼回原本的資料夾時自動加上「- 複製」，和檔案總管一樣。
    bool same = false;
    ComPtr<IShellItemArray> arr;
    ComPtr<IShellItem> first;
    PWSTR p = nullptr;
    if (SUCCEEDED(SHCreateShellItemArrayFromDataObject(obj.Get(), IID_PPV_ARGS(&arr))) && SUCCEEDED(arr->GetItemAt(0, &first)) &&
        SUCCEEDED(first->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
        same = _wcsicmp(ParentOf(p).c_str(), g.dir.c_str()) == 0;
        CoTaskMemFree(p);
    }
    if (move && same) return;
    auto op = NewOp(FOF_ALLOWUNDO | (same ? FOF_RENAMEONCOLLISION : 0));
    if (!op) return;
    if (SUCCEEDED(move ? op->MoveItems(obj.Get(), dest.Get()) : op->CopyItems(obj.Get(), dest.Get()))) op->PerformOperations();
    Reload();
}

void BeginRename() {
    const int i = Focused();
    if (i < 0) return;
    g.renaming = true;
    SetFocus(g.list);
    if (!ListView_EditLabel(g.list, i)) {
        g.renaming = false;
        SetFocus(g.edit);
    }
}

bool ConfirmBox(const std::wstring& text);

// ---------------------------------------------------------------- 從資源回收筒還原
// 每個磁碟的 $Recycle.Bin\<使用者 SID>\ 裡，$Ixxxx 記錄原本路徑與刪除時間，$Rxxxx 是內容本身；還原就是把 $R 搬回原處。

std::wstring UserSid() {
    static std::wstring sid;
    if (!sid.empty()) return sid;
    HANDLE t;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) {
        alignas(8) BYTE buf[256];
        DWORD n = 0;
        LPWSTR s = nullptr;
        if (GetTokenInformation(t, TokenUser, buf, sizeof(buf), &n) && ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &s)) {
            sid = s;
            LocalFree(s);
        }
        CloseHandle(t);
    }
    return sid;
}

// $I 檔：版本(8) 大小(8) 刪除時間(8)，版本 1 接 MAX_PATH 個字元的路徑，版本 2 接字元數(4)與路徑。
bool ReadRecycleInfo(const std::wstring& file, std::wstring& orig, uint64_t& when) {
    const std::string d = ReadAll(file);
    if (d.size() < 24) return false;
    uint64_t ver = 0;
    memcpy(&ver, d.data(), 8);
    memcpy(&when, d.data() + 16, 8);
    size_t off = 24, len = (d.size() - 24) / 2;
    if (ver == 2) {
        if (d.size() < 28) return false;
        uint32_t n = 0;
        memcpy(&n, d.data() + 24, 4);
        off = 28, len = n;
    } else if (ver != 1) {
        return false;
    }
    if (off + len * 2 > d.size()) return false;
    orig.assign((const wchar_t*)(d.data() + off), len);
    orig.resize(wcsnlen(orig.data(), orig.size()));
    return !orig.empty();
}

// 每個路徑還原刪除時間最新的那一筆；原位置已經有同名項目就略過。回傳還原了幾個。
int RestoreFromRecycleBin(const std::vector<std::wstring>& paths) {
    const std::wstring sid = UserSid();
    if (sid.empty()) return 0;
    std::vector<std::wstring> low, info(paths.size());
    std::vector<uint64_t> best(paths.size(), 0);
    std::vector<std::wstring> drives;
    for (const auto& p : paths) {
        low.push_back(Lower(p));
        if (p.size() >= 3 && p[1] == L':' && std::find(drives.begin(), drives.end(), Lower(p.substr(0, 3))) == drives.end())
            drives.push_back(Lower(p.substr(0, 3)));
    }
    for (const auto& dr : drives) {
        const std::wstring bin = dr + L"$Recycle.Bin\\" + sid + L"\\";
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW((bin + L"$I*").c_str(), &fd);
        if (f == INVALID_HANDLE_VALUE) continue;
        do {
            std::wstring orig;
            uint64_t when = 0;
            if (!ReadRecycleInfo(bin + fd.cFileName, orig, when)) continue;
            const auto it = std::find(low.begin(), low.end(), Lower(orig));
            if (it == low.end()) continue;
            const size_t i = it - low.begin();
            if (when >= best[i]) best[i] = when, info[i] = bin + fd.cFileName;
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    int n = 0;
    for (size_t i = 0; i < paths.size(); ++i) {
        if (info[i].empty() || PathFileExistsW(paths[i].c_str())) continue;
        std::wstring data = info[i];
        data[data.size() - wcslen(PathFindFileNameW(data.c_str())) + 1] = L'R';  // $Ixxxx → $Rxxxx
        if (!MoveFileExW(data.c_str(), paths[i].c_str(), 0)) continue;
        DeleteFileW(info[i].c_str());
        SHChangeNotify(PathIsDirectoryW(paths[i].c_str()) ? SHCNE_MKDIR : SHCNE_CREATE, SHCNF_PATHW, paths[i].c_str(), nullptr);
        SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW, ParentOf(info[i]).c_str(), nullptr);
        ++n;
    }
    return n;
}

std::vector<std::vector<std::wstring>> g_undoDeletes;  // Ctrl+Z 依序復原的刪除，最後一次在最後面

// Delete 直接移到資源回收筒（Ctrl+Z 可復原）；Shift+Delete 永久刪除，先確認，預設按鈕是「是」。
struct DeleteResult {
    std::wstring dir;
    std::vector<std::wstring> gone;
    bool permanent;
    bool ok = false;
};

int activeDeletes = 0;
bool exitAfterDeletes = false;

void StartDelete(std::vector<std::wstring> paths, bool permanent) {
    if (paths.empty()) return;
    const std::wstring what = paths.size() == 1 ? NameOf(paths[0]) : Num(paths.size()) + L" 個項目";
    if (permanent && !ConfirmBox(L"永久刪除 " + what)) return;
    ++activeDeletes;
    try {
        // Shell 物件和進度視窗只在背景 STA 建立，不讓主視窗成為模態對話框的擁有者。
        std::thread([wnd = g.wnd, dir = g.dir, paths = std::move(paths), permanent] {
            DeleteResult result{dir, {}, permanent};
            if (SUCCEEDED(OleInitialize(nullptr))) {
                result.ok = OpDelete(paths, false, permanent);
                if (!permanent) {
                    for (const auto& path : paths) {
                        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
                        const DWORD error = GetLastError();
                        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
                            result.gone.push_back(path);
                    }
                }
                OleUninitialize();
            }
            auto* done = new DeleteResult(std::move(result));
            if (!PostMessageW(wnd, WM_APP_DELETED, 0, (LPARAM)done))
                SendMessageW(wnd, WM_APP_DELETED, 0, (LPARAM)done);
        }).detach();
    } catch (const std::system_error&) {
        --activeDeletes;
        MessageBoxW(g.wnd, L"無法啟動背景刪除。", L"Folder", MB_ICONERROR);
    }
}

void FinishDelete(DeleteResult& result) {
    --activeDeletes;
    const bool here = _wcsicmp(g.dir.c_str(), result.dir.c_str()) == 0;
    if (!result.gone.empty()) {
        if (here) {
            const auto what = result.gone.size() == 1 ? NameOf(result.gone[0]) : Num(result.gone.size()) + L" 個項目";
            g.note = L"已刪除 " + what + L"（Ctrl+Z 復原）";
        }
        g_undoDeletes.push_back(std::move(result.gone));
    } else if (!result.ok) {
        g.note = L"刪除未完成";
    }
    if (!activeDeletes && exitAfterDeletes) {
        DestroyWindow(g.wnd);
        return;
    }
    if (here || g.searching()) Reload();
    InvalidateRect(g.wnd, nullptr, FALSE);
}

void UndoDelete() {
    if (g_undoDeletes.empty()) {
        g.note = L"沒有可以復原的刪除";
    } else {
        const auto paths = std::move(g_undoDeletes.back());
        g_undoDeletes.pop_back();
        const int n = RestoreFromRecycleBin(paths);
        g.note = n ? L"已復原 " + Num(n) + L" 個項目" : L"資源回收筒裡找不到要復原的項目";
        for (const auto& p : paths)
            if (_wcsicmp(ParentOf(p).c_str(), g.dir.c_str()) == 0 && PathFileExistsW(p.c_str())) {
                g.selectAfterReload = NameOf(p);
                break;
            }
        Reload();
    }
    InvalidateRect(g.wnd, nullptr, FALSE);
}

void NewFolder() {
    if (g.searching()) return;
    const std::wstring p = OpNewFolder(g.dir);
    if (p.empty()) {
        g.note = L"無法在這裡建立資料夾";
        InvalidateRect(g.wnd, nullptr, FALSE);
        return;
    }
    Reload();
    SelectByName(NameOf(p));
    BeginRename();
}

void OpenTerminal() {
    std::wstring arg = L"-d \"" + g.dir + (g.dir.back() == L'\\' ? L"\\\"" : L"\"");  // 結尾的反斜線會吃掉引號
    if ((INT_PTR)ShellExecuteW(g.wnd, L"open", L"wt.exe", arg.c_str(), g.dir.c_str(), SW_SHOWNORMAL) <= 32)
        ShellExecuteW(g.wnd, L"open", L"cmd.exe", nullptr, g.dir.c_str(), SW_SHOWNORMAL);
}

void Activate(int i) {
    if (i < 0 || i >= (int)g.items.size()) return;
    const Item it = g.items[i];
    if (it.dir) {
        Navigate(it.path);
        return;
    }
    const std::wstring dir = ParentOf(it.path);
    SHELLEXECUTEINFOW ei{sizeof(ei)};
    ei.hwnd = g.wnd;
    ei.lpFile = it.path.c_str();
    ei.lpDirectory = dir.c_str();  // .bat 之類的要在自己的資料夾裡執行
    ei.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&ei)) Bump(it.path);
}

// 搜尋結果：跳到該項目所在的資料夾並停在它上面。
void Reveal(int i) {
    if (i < 0 || i >= (int)g.items.size()) return;
    const std::wstring name = NameOf(g.items[i].path);
    Navigate(ParentOf(g.items[i].path), true, name);
    SelectByName(name);
}

// parent 資料夾裡 names 這些項目的 Shell 右鍵選單；names 是空的就是資料夾空白處的選單（新增、貼上…）。
ComPtr<IContextMenu> MenuFor(HWND owner, const std::wstring& parent, std::vector<std::wstring> names) {
    PIDLIST_ABSOLUTE pidl = nullptr;
    ComPtr<IShellFolder> folder;
    ComPtr<IContextMenu> cm;
    if (FAILED(SHParseDisplayName(parent.c_str(), nullptr, &pidl, 0, nullptr))) return cm;
    const HRESULT bound = SHBindToObject(nullptr, pidl, nullptr, IID_PPV_ARGS(&folder));
    CoTaskMemFree(pidl);
    if (FAILED(bound)) return cm;
    if (names.empty()) {
        folder->CreateViewObject(owner, IID_PPV_ARGS(&cm));
        return cm;
    }
    std::vector<PITEMID_CHILD> kids;
    for (auto& name : names) {
        PIDLIST_RELATIVE kid = nullptr;
        if (SUCCEEDED(folder->ParseDisplayName(owner, nullptr, name.data(), nullptr, &kid, nullptr))) kids.push_back((PITEMID_CHILD)kid);
    }
    if (!kids.empty())
        folder->GetUIObjectOf(owner, (UINT)kids.size(), (PCUITEMID_CHILD_ARRAY)kids.data(), IID_IContextMenu, nullptr, (void**)cm.GetAddressOf());
    for (auto k : kids) CoTaskMemFree(k);
    return cm;
}

// 第一次建立右鍵選單時，Windows 要把所有右鍵擴充（壓縮軟體、雲端硬碟、編輯器…）的 DLL 載入這個程式，
// 會卡一下。啟動後在背景先各建一次（檔案、資料夾、空白處），之後第一次按右鍵就不用等。
void WarmMenus() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::thread([file = std::wstring(exe)] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        LARGE_INTEGER t0;
        QueryPerformanceCounter(&t0);
        const std::wstring dir = ParentOf(file);
        for (int kind = 0; kind < 3; ++kind) {
            ComPtr<IContextMenu> cm = kind == 0   ? MenuFor(nullptr, dir, {NameOf(file)})
                                      : kind == 1 ? MenuFor(nullptr, ParentOf(dir), {NameOf(dir)})
                                                  : MenuFor(nullptr, dir, {});
            if (!cm) continue;
            HMENU menu = CreatePopupMenu();
            cm->QueryContextMenu(menu, 0, 1, 0x7FFF, CMF_NORMAL);
            DestroyMenu(menu);
        }
        Logf(L"menu warm-up\t" + Fmt(L"%.0f ms", MsSince(t0)));
        CoUninitialize();
    }).detach();
}

void ShowMenu(POINT pt, bool background) {
    std::vector<std::wstring> paths;
    if (!background) paths = SelectedPaths();
    if (paths.empty() && g.searching()) return;
    const std::wstring parent = paths.empty() ? g.dir : ParentOf(paths[0]);
    std::vector<std::wstring> names;
    for (const auto& p : paths)  // 搜尋結果可能來自不同資料夾，只取和第一個同資料夾的
        if (_wcsicmp(ParentOf(p).c_str(), parent.c_str()) == 0) names.push_back(NameOf(p));
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    ComPtr<IContextMenu> cm = MenuFor(g.wnd, parent, names);
    if (!cm) return;
    HMENU menu = CreatePopupMenu();
    const UINT flags = CMF_NORMAL | CMF_CANRENAME | (GetKeyState(VK_SHIFT) < 0 ? CMF_EXTENDEDVERBS : 0);
    const HRESULT built = cm->QueryContextMenu(menu, 0, 1, 0x7FFF, flags);
    // 自己的「釘選到側欄」放最上面：對象是選取的單一資料夾，或在空白處按右鍵時的目前資料夾
    constexpr UINT kPinCmd = 0x8000;
    std::wstring pinTarget;
    if (paths.empty()) pinTarget = g.dir;
    else if (paths.size() == 1 && PathIsDirectoryW(paths[0].c_str())) pinTarget = paths[0];
    if (!pinTarget.empty()) {
        InsertMenuW(menu, 0, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
        InsertMenuW(menu, 0, MF_BYPOSITION | MF_STRING, kPinCmd, PinIndex(pinTarget) >= 0 ? L"從側欄取消釘選" : L"釘選到側欄");
    }
    Logf(L"menu\t" + Fmt(L"%.0f ms", MsSince(t0)));
    if (SUCCEEDED(built)) {
        cm.As(&g.cm2);
        cm.As(&g.cm3);
        const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, g.wnd, nullptr);
        g.cm2.Reset();
        g.cm3.Reset();
        if (cmd == kPinCmd) {
            TogglePin(pinTarget);
        } else if (cmd) {
            char verb[80] = "";
            cm->GetCommandString(cmd - 1, GCS_VERBA, nullptr, verb, sizeof(verb));
            if (!paths.empty() && _stricmp(verb, "delete") == 0) {
                DestroyMenu(menu);
                // 與右鍵選單相同，只操作第一個資料夾內的選取項目。
                std::erase_if(paths, [&](const auto& p) { return _wcsicmp(ParentOf(p).c_str(), parent.c_str()) != 0; });
                StartDelete(std::move(paths), GetKeyState(VK_SHIFT) < 0);
                return;
            }
            if (_stricmp(verb, "rename") == 0) {
                BeginRename();  // Shell 的重新命名需要檢視配合，改用我們自己的
            } else {
                CMINVOKECOMMANDINFOEX ci{sizeof(ci)};
                ci.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
                ci.hwnd = g.wnd;
                ci.lpVerb = MAKEINTRESOURCEA(cmd - 1);
                ci.lpVerbW = MAKEINTRESOURCEW(cmd - 1);
                const std::string dirA = U8(parent);
                ci.lpDirectory = dirA.c_str();
                ci.lpDirectoryW = parent.c_str();
                ci.nShow = SW_SHOWNORMAL;
                ci.ptInvoke = pt;
                // 「新增」子選單建好項目後會請檢視讓它進入改名，但我們不是 Shell 檢視；
                // 自己比對前後內容，剛好多出一個項目就選它並開始改名，和檔案總管一樣。
                const bool here = !g.searching() && _wcsicmp(parent.c_str(), g.dir.c_str()) == 0;
                std::unordered_set<std::wstring> before;
                std::vector<Item> items;
                if (here && LoadDir(g.dir, items))
                    for (const auto& it : items) before.insert(Lower(it.name));
                cm->InvokeCommand((CMINVOKECOMMANDINFO*)&ci);
                std::wstring added;
                int n = 0;
                if (here && LoadDir(g.dir, items))
                    for (const auto& it : items)
                        if (!before.count(Lower(it.name))) added = it.name, ++n;
                if (n == 1) {
                    DestroyMenu(menu);
                    Reload();
                    SelectByName(added);
                    BeginRename();
                    return;
                }
            }
        }
    }
    DestroyMenu(menu);
    SetTimer(g.wnd, T_RELOAD, 300, nullptr);
}

void StartCrawl(bool lowPriority) {
    KillTimer(g.wnd, T_INITIAL_CRAWL);
    if (g.crawling.exchange(true)) return;
    SetTimer(g.wnd, T_PROGRESS, 300, nullptr);
    CrawlOptions opt;
    opt.lowPriority = lowPriority;
    opt.threads = lowPriority ? 4 : std::clamp((int)std::thread::hardware_concurrency(), 4, 16);
    for (const Pin& p : g.pins)
        if (!p.drive) opt.fileRoots.insert(Lower(p.path));
    std::thread([opt] {
        const ULONGLONG t0 = GetTickCount64();
        auto ix = Crawl(g.crawlCount, opt);
        const ULONGLONG t1 = GetTickCount64();
        SaveIndex(*ix, g.dataDir + L"\\fm-index.bin");
        uint32_t dirs = 0;
        for (uint8_t f : ix->flags) dirs += f & F_DIR;
        Logf(L"crawl\t" + std::to_wstring(dirs) + L" folders\t" + std::to_wstring(ix->size() - dirs) + L" files\t" +
             std::to_wstring(t1 - t0) + L" ms" + (opt.lowPriority ? L"\t(background)" : L""));
        PostMessageW(g.wnd, WM_APP_INDEX, 0, (LPARAM) new std::shared_ptr<Index>(std::move(ix)));
    }).detach();
}

// ---------------------------------------------------------------- 繪製

int TitleH() { return S(40); }  // 標題列（分頁、搜尋框、視窗按鈕那一列）的高度

Lay GetLay() {
    RECT rc;
    GetClientRect(g.wnd, &rc);
    Lay L;
    L.side = S(216);
    const int x0 = L.side;
    L.caption = {rc.right - 3 * S(46), 0, rc.right, TitleH()};
    L.tabs = {x0 + S(12), S(6), L.caption.left - S(48), S(38)};  // 右邊留一段空白給拖曳視窗
    L.filter = {S(8), S(6), L.side - S(8), S(38)};  // 搜尋框在側欄頂端，與分頁同一列
    L.crumb = {x0 + S(12), S(46), rc.right - S(12), S(76)};
    L.header = {x0, S(78), rc.right, S(102)};
    L.status = {x0, rc.bottom - S(34), rc.right, rc.bottom};
    L.list = {x0 + S(6), L.header.bottom, rc.right, L.status.top};
    return L;
}

// 分頁列怎麼排：分頁先一起變窄（最窄只剩圖示），還放不下就只顯示其中一段，其餘收進「»」按鈕。
// 分頁、»、＋ 都排在 L.tabs 之內，不會蓋到右邊的測試版標籤與視窗按鈕。
struct TabStrip {
    int tw = 0, first = 0, count = 0;  // 每個分頁的寬（含間隔）、顯示的第一個、顯示幾個
    RECT more{}, plus{};               // more 只在 count 少於分頁數時有用
};
TabStrip GetStrip(const Lay& L) {
    const int n = (int)g.tabs.size(), minW = S(44), maxW = S(190), plusW = S(32), moreW = S(44);
    const int avail = (int)(L.tabs.right - L.tabs.left) - plusW;
    TabStrip s;
    if (n * minW <= avail) {
        s.tw = std::clamp(avail / std::max(1, n), minW, maxW);
        s.count = n;
    } else {
        s.tw = minW;
        s.count = std::clamp((avail - moreW) / minW, 1, n);
        s.first = std::clamp(g.tab - s.count + 1, 0, n - s.count);  // 作用中的分頁一定看得到
    }
    int x = L.tabs.left + s.count * s.tw;
    if (s.count < n) {
        s.more = {x, L.tabs.top, x + moreW - S(4), L.tabs.bottom};
        x += moreW;
    }
    s.plus = {x, L.tabs.top, x + plusW, L.tabs.bottom};
    return s;
}

// 路徑列裡，上一頁／下一頁／上一層三個按鈕之後的位置
int CrumbTextX(const Lay& L) { return L.crumb.left + 3 * S(30) + S(8); }

// 欄位位置，相對於清單的左邊；標題列與每一列共用，才會對齊。
Cols GetCols(int w) {
    Cols c{};
    c.sizeR = w - S(14);
    c.sizeL = c.sizeR - S(84);
    c.dateR = c.sizeL - S(8);
    c.dateL = c.dateR - S(136);
    c.nameL = S(8) + g.iconW + S(8);
    if (g.searching()) {
        c.nameR = c.nameL + (c.dateL - c.nameL) * 48 / 100;
        c.locL = c.nameR + S(14);
        c.locR = c.dateL - S(12);
    } else {
        c.nameR = c.dateL - S(12);
    }
    return c;
}

void Fill(HDC dc, const RECT& r, COLORREF fill, int radius = 0) {
    SetDCBrushColor(dc, fill);
    SetDCPenColor(dc, fill);
    if (radius) RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    else Rectangle(dc, r.left, r.top, r.right, r.bottom);
}

// 只畫框線不填色：用來標示鍵盤焦點所在、但沒有選取的項目。
void Outline(HDC dc, const RECT& r, COLORREF color, int radius) {
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    SetDCPenColor(dc, color);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, oldBrush);
}

void Text(HDC dc, const std::wstring& s, RECT r, COLORREF color, UINT flags = DT_LEFT) {
    SetTextColor(dc, color);
    DrawTextW(dc, s.c_str(), (int)s.size(), &r, flags | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
}

bool Hot(const RECT& r) { return PtInRect(&r, g.mouse) != FALSE; }

int ZoneAt(POINT pt) {
    for (size_t i = 0; i < g.zones.size(); ++i)
        if (PtInRect(&g.zones[i].rc, pt)) return (int)i;
    return -1;
}

// 圖示字型的一個字符，置中畫在 r 裡；沒有圖示字型時改畫 fallback 文字。會換掉 DC 目前的字型。
// font：圖示字型的哪一個尺寸（g.fIconSm／g.fCaption）。
void Glyph(HDC dc, wchar_t icon, const wchar_t* fallback, const RECT& r, COLORREF color, HFONT font) {
    if (g.fIcon) {
        SelectObject(dc, font);
        Text(dc, std::wstring(1, icon), r, color, DT_CENTER);
    } else {
        SelectObject(dc, g.fUi);
        Text(dc, fallback, r, color, DT_CENTER);
    }
}

int TextW(HDC dc, const std::wstring& s) {
    SIZE sz{};
    GetTextExtentPoint32W(dc, s.c_str(), (int)s.size(), &sz);
    return sz.cx;
}

// 畫一行文字：符合關鍵字的部分用強調色，副檔名用暗色，超出寬度以「…」截斷。
// center：放得下的話在 maxW 裡置中（放不下就從 x 開始、截斷）。
void DrawMarked(HDC dc, int x, int y, int maxW, std::wstring_view text, COLORREF base, bool dimExt, bool center = false) {
    if (text.empty() || maxW <= 0) return;
    const int n = (int)text.size();
    // 一次量出每個字元結尾的位置：截斷、置中、各段從哪裡開始都從這裡來，不必一段一段再量。
    static std::vector<int> ends;  // 只在介面執行緒畫，所以這幾個暫存區可以留著重複用
    if ((int)ends.size() < n) ends.resize(n);
    int fit = 0;
    SIZE sz{};
    if (!GetTextExtentExPointW(dc, text.data(), n, maxW, &fit, ends.data(), &sz)) return;
    const bool cut = fit < n;
    if (cut) fit = std::max(0, fit - 1);
    else if (center) x += (maxW - sz.cx) / 2;
    // 每個字元的顏色：0 一般、1 副檔名、2 符合關鍵字
    size_t dot = std::wstring_view::npos;
    if (dimExt) {
        dot = text.rfind(L'.');
        if (dot == 0) dot = std::wstring_view::npos;
    }
    static std::vector<char> mark;
    static std::wstring low;
    const bool marked = g.searching();
    if (marked) {
        low.assign(text);
        CharLowerBuffW(low.data(), (DWORD)low.size());
        mark.assign(n, 0);
        if (dot != std::wstring_view::npos) std::fill(mark.begin() + dot, mark.end(), 1);
        for (const auto& t : g.terms)
            for (size_t p = 0; (p = low.find(t, p)) != std::wstring::npos; p += t.size())
                std::fill(mark.begin() + p, mark.begin() + p + t.size(), 2);
    }
    auto kind = [&](int i) -> int { return marked ? mark[i] : (size_t)i >= dot ? 1 : 0; };
    const COLORREF colors[3] = {base, base == cText ? cDim : cFaint, cAccent};
    for (int i = 0; i < fit;) {
        const int k = kind(i);
        int j = i + 1;
        while (j < fit && kind(j) == k) ++j;
        SetTextColor(dc, colors[k]);
        TextOutW(dc, x + (i ? ends[i - 1] : 0), y, text.data() + i, j - i);
        i = j;
    }
    if (cut) {
        SetTextColor(dc, base);
        TextOutW(dc, x + (fit ? ends[fit - 1] : 0), y, L"\u2026", 1);
    }
}

int RowDropRight(HDC dc, const RECT& rc, const Item& item) {
    const Cols c = GetCols(rc.right - rc.left);
    auto old = SelectObject(dc, g.fUi);
    int width = TextW(dc, item.name);
    if (old) SelectObject(dc, old);
    return rc.left + c.nameL + std::clamp(width, 0, std::max(0, c.nameR - c.nameL)) + S(4);
}

void DrawRow(const DRAWITEMSTRUCT* d) {
    if (d->itemID >= g.items.size()) return;
    Item& it = g.items[d->itemID];
    if (!it.stat) Stat(it);
    if (it.locLater) {
        it.loc = Crumb(ParentOf(it.path));
        it.locLater = false;
    }
    HDC dc = d->hDC;
    const RECT rc = d->rcItem;
    const UINT st = ListView_GetItemState(g.list, d->itemID, LVIS_SELECTED | LVIS_FOCUSED);
    SelectObject(dc, GetStockObject(DC_BRUSH));
    SelectObject(dc, GetStockObject(DC_PEN));
    Fill(dc, rc, cBg);
    if (g.dropFolder == (int)d->itemID) {
        Outline(dc, {rc.left, rc.top + 1, RowDropRight(dc, rc, it), rc.bottom - 1}, cAccent, S(8));
    } else if (st & LVIS_SELECTED) {
        Fill(dc, {rc.left, rc.top + 1, rc.right - S(6), rc.bottom - 1}, cSel, S(8));
    } else if (st & LVIS_FOCUSED) {
        Outline(dc, {rc.left, rc.top + 1, rc.right - S(6), rc.bottom - 1}, cSelHi, S(8));  // 有焦點但未選取
    }
    SetBkMode(dc, TRANSPARENT);
    const int h = rc.bottom - rc.top;
    const Cols c = GetCols(rc.right - rc.left);
    if (g.sysIml) ImageList_Draw(g.sysIml, IconForDraw(it), dc, rc.left + S(8), rc.top + (h - g.iconH) / 2, ILD_TRANSPARENT);

    SelectObject(dc, g.fUi);
    TEXTMETRICW tm;
    GetTextMetricsW(dc, &tm);
    const bool faded = it.missing || it.hidden;
    DrawMarked(dc, rc.left + c.nameL, rc.top + (h - tm.tmHeight) / 2, c.nameR - c.nameL, it.name, faded ? cDim : cText, !it.dir);

    SelectObject(dc, g.fSmall);
    GetTextMetricsW(dc, &tm);
    const int sy = rc.top + (h - tm.tmHeight) / 2;
    if (g.searching()) DrawMarked(dc, rc.left + c.locL, sy, c.locR - c.locL, it.loc, cDim, false);
    if (it.missing) {
        Text(dc, L"已不存在", {rc.left + c.dateL, rc.top, rc.left + c.dateR, rc.bottom}, cFaint);
    } else {
        Text(dc, DateText(it.mtime), {rc.left + c.dateL, rc.top, rc.left + c.dateR, rc.bottom}, cDim);
        if (!it.dir) Text(dc, SizeText(it.size), {rc.left + c.sizeL, rc.top, rc.left + c.sizeR, rc.bottom}, cDim, DT_RIGHT);
    }
}

// 縮圖檢視重畫時的狀態。
// 清單控制項除了真的重畫，量標籤大小時也會送出一樣的 NM_CUSTOMDRAW 通知：設定項目數、調整間距、
// 問某一格的位置時會，重畫途中每畫一格之前也會先量一次（用的是另一個、直接連到螢幕的 DC）。
// 那種「假的」如果也照樣整格畫一遍，每一格就畫了兩次以上，其中一次還是最慢的直接畫螢幕。
// 所以重畫時由我們準備記憶體裡的緩衝（見 ListProc 的 WM_PAINT）：真的重畫一定是畫進記憶體，
// 收到要畫在「直接連著視窗的 DC」上的通知就知道是量測用的，不理它；畫一格的途中又收到的通知也一律不理。
struct GridPaint {
    bool painting = false;  // 縮圖清單正在處理 WM_PAINT／WM_PRINTCLIENT
    HDC realDc = nullptr; // 這一輪我們交給控制項去畫的 DC（nullptr＝沒有緩衝、直接畫在視窗上：分不出真假，全部照畫）
    bool inCell = false;  // 正在畫某一格
    int cal = 0;          // 這一輪重畫的格子排列：0 還沒量、1 量好了（下面幾個數字有效）、-1 量不出來
    int x0 = 0, y0 = 0;   // 第 0 格圖片區的左上角（已含捲動）
    int w = 0;            // 圖片區的寬
    int cx = 0, cy = 0;   // 相鄰兩格的間距
    int cols = 1;         // 一列幾格
} g_gridPaint;

// 縮圖是整齊的格子：向控制項問出第一格與最後一格的位置，就知道一列幾格，其餘各格的位置用算的。
// （每問一格，控制項就要取一次名稱、量一次標籤；畫面上幾十格都問的話，光問位置就比畫還久。）
void MeasureGrid() {
    GridPaint& gp = g_gridPaint;
    gp.cal = -1;
    const int n = (int)g.items.size();
    RECT a, b;
    if (n <= 0 || !ListView_GetItemRect(g.list, 0, &a, LVIR_ICON)) return;
    const DWORD sp = ListView_GetItemSpacing(g.list, FALSE);
    gp.cx = LOWORD(sp);
    gp.cy = HIWORD(sp);
    if (gp.cx <= 0 || gp.cy <= 0) return;
    gp.cols = n;  // 全部在同一列
    if (n > 1) {
        if (!ListView_GetItemRect(g.list, n - 1, &b, LVIR_ICON)) return;
        if ((b.top - a.top) % gp.cy || (b.left - a.left) % gp.cx) return;  // 不是預期的排列：這一輪每格照舊問控制項
        const int row = (b.top - a.top) / gp.cy, col = (b.left - a.left) / gp.cx;
        if (row < 0 || col < 0) return;
        if (row > 0) {
            if ((n - 1 - col) % row) return;
            gp.cols = (n - 1 - col) / row;
        } else if (col != n - 1) {
            return;
        }
        if (gp.cols <= col) return;
    }
    gp.x0 = a.left;
    gp.y0 = a.top;
    gp.w = a.right - a.left;
    gp.cal = 1;
}

// 縮圖檢視的一格：縮圖（還沒做好就先畫圖示）加一行檔名。
RECT GridCard(const RECT& icon) {
    const SIZE ts = ThumbSize();
    const int cx = (icon.left + icon.right) / 2, half = ts.cx / 2 + S(10);
    return {cx - half, icon.top + S(3), cx + half, icon.top + ts.cy + S(32)};
}

void DrawCell(HDC dc, int i) {
    if (i < 0 || i >= (int)g.items.size()) return;
    Item& it = g.items[i];
    // 圖片區的位置：每一輪重畫量一次排列（見 MeasureGrid），之後各格用算的。
    GridPaint& gp = g_gridPaint;
    if (!gp.cal) MeasureGrid();
    RECT ic;
    if (gp.cal == 1) {
        ic.left = gp.x0 + (i % gp.cols) * gp.cx;
        ic.top = gp.y0 + (i / gp.cols) * gp.cy;
        ic.right = ic.left + gp.w;
        ic.bottom = ic.top;  // 下緣用不到
    } else if (!ListView_GetItemRect(g.list, i, &ic, LVIR_ICON)) {
        return;
    }
    const SIZE ts = ThumbSize();
    const int cx = (ic.left + ic.right) / 2;
    const RECT img{cx - ts.cx / 2, ic.top + S(4), cx + ts.cx / 2, ic.top + S(4) + ts.cy};
    const RECT cell = GridCard(ic);
    const UINT st = ListView_GetItemState(g.list, i, LVIS_SELECTED | LVIS_FOCUSED);
    SelectObject(dc, GetStockObject(DC_BRUSH));
    SelectObject(dc, GetStockObject(DC_PEN));
    SetBkMode(dc, TRANSPARENT);
    const int corner = S(16);
    if (g.dropFolder == i) {
        Fill(dc, cell, RGB(61, 49, 37), corner);
        Outline(dc, cell, cAccent, corner);
    } else if (st & LVIS_SELECTED) Fill(dc, cell, cSel, corner);
    else if (st & LVIS_FOCUSED) Outline(dc, cell, cSelHi, corner);  // 有焦點但未選取

    HICON custom = it.custom ? FolderIcon(it.path, i) : nullptr;
    const Thumb* t = custom ? nullptr : ThumbFor(it);
    if (custom) {
        DrawIconEx(dc, cx - ts.cy / 2, img.top, custom, ts.cy, ts.cy, 0, nullptr, DI_NORMAL);
    } else if (t && t->bmp && t->w > 0 && t->h > 0) {
        const double k = std::min(1.0, std::min(double(ts.cx) / t->w, double(ts.cy) / t->h));
        const int w = std::max(1, int(t->w * k)), h = std::max(1, int(t->h * k));
        DrawThumb(dc, *t, cx - w / 2, img.top + (ts.cy - h) / 2, w, h);
    } else if (g.sysIml) {
        ImageList_Draw(g.sysIml, IconForDraw(it), dc, cx - g.iconW / 2, img.top + (ts.cy - g.iconH) / 2, ILD_TRANSPARENT);
    }

    SelectObject(dc, g.fSmall);
    const int avail = cell.right - cell.left - S(12);
    DrawMarked(dc, cell.left + S(6), img.bottom + S(3), avail, it.name, g.dropFolder == i ? cAccent : (it.hidden ? cDim : cText), !it.dir, true);
}

std::wstring StatusText() {
    if (!g.note.empty()) return g.note;
    std::wstring s;
    if (g.searching()) {
        s = Num(g.total) + L" 個符合  ·  " + Fmt(L"%.1f ms", g.ms);
        if (g.localSearch) s += g.localReady ? L"  ·  只搜尋這個資料夾（含子資料夾）" : L"  ·  正在列出子資料夾…";
        else if (!g.ix) s += L"  ·  索引建立中，目前只找得到這個資料夾裡的";
    } else {
        s = Num(g.items.size()) + L" 個項目";
    }
    const UINT sel = ListView_GetSelectedCount(g.list);
    if (sel) {
        uint64_t bytes = 0;
        bool files = false;
        for (int i = -1; sel <= 5000 && (i = ListView_GetNextItem(g.list, i, LVNI_SELECTED)) >= 0;)
            if (i < (int)g.items.size() && !g.items[i].dir && g.items[i].stat) {
                bytes += g.items[i].size;
                files = true;
            }
        s += L"  ·  已選 " + Num(sel) + L" 個";
        if (files) s += L"（" + SizeText(bytes) + L"）";
    }
    if (g.crawling) s += L"  ·  更新索引中 " + Num(g.crawlCount.load());
    if (g.updateReady) s += L"  ·  有新版本，收起視窗後自動更新";
    return s;
}

// 一張留著重複用的記憶體點陣圖（連同它的 DC）；尺寸變了才重新配置。
struct Canvas {
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    int w = 0, h = 0;
    HDC Get(HDC ref, int cw, int ch) {
        if (dc && cw == w && ch == h) return dc;
        if (cw <= 0 || ch <= 0) return nullptr;
        HBITMAP nb = CreateCompatibleBitmap(ref, cw, ch);
        if (!nb) return nullptr;
        if (!dc) {
            dc = CreateCompatibleDC(ref);
            if (!dc) {
                DeleteObject(nb);
                return nullptr;
            }
            old = SelectObject(dc, nb);
        } else {
            SelectObject(dc, nb);
            DeleteObject(bmp);
        }
        bmp = nb;
        w = cw;
        h = ch;
        return dc;
    }
    void Free() {
        if (!dc) return;
        SelectObject(dc, old);
        DeleteObject(bmp);
        DeleteDC(dc);
        dc = nullptr;
        bmp = nullptr;
        w = h = 0;
    }
};
Canvas g_back, g_sideCache;  // 主視窗的背景緩衝、側欄畫好的樣子
Canvas g_gridCanvas;         // 縮圖清單的背景緩衝
std::wstring g_sideHave;     // g_sideCache 是在什麼條件下畫的（含尺寸）；空的＝沒有可用的快取

// 視窗收起來之後不需要留著這些點陣圖（整個視窗大，幾 MB 到幾十 MB）。
void FreeCanvases() {
    g_back.Free();
    g_sideCache.Free();
    g_gridCanvas.Free();
    g_sideHave.clear();
}

void PaintMain(HWND h) {
    PAINTSTRUCT ps;
    HDC wdc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    // 背景緩衝留著重複用：每次重畫都重新配置一張整個視窗大的點陣圖，光這一步就要一兩毫秒。
    HDC dc = g_back.Get(wdc, rc.right, rc.bottom);
    if (!dc) {
        EndPaint(h, &ps);
        return;
    }
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, GetStockObject(DC_BRUSH));
    SelectObject(dc, GetStockObject(DC_PEN));
    const Lay L = GetLay();
    g.zones.clear();
    // 清單那一塊是子視窗自己畫的，底色只需要填它四周
    Fill(dc, {0, 0, rc.right, L.list.top}, cBg);
    Fill(dc, {0, L.list.bottom, rc.right, rc.bottom}, cBg);
    Fill(dc, {0, L.list.top, L.list.left, L.list.bottom}, cBg);
    Fill(dc, {L.list.right, L.list.top, rc.right, L.list.bottom}, cBg);

    // 側欄
    // 每一列「平常的樣子」（不是目前所在、滑鼠也沒停在上面）畫好後留著，之後整塊直接貼；
    // 目前所在的釘選與滑鼠停留的那一列再各自蓋上去重畫。換資料夾時整個側欄因此只需要重畫一兩列。
    size_t active = SIZE_MAX, best = 0;
    for (size_t i = 0; i < g.pins.size(); ++i) {  // 標示目前所在位置屬於哪個釘選資料夾（取最長的）
        const std::wstring& p = g.pins[i].path;
        const bool under = _wcsnicmp(g.dir.c_str(), p.c_str(), p.size()) == 0 &&
                           (g.dir.size() == p.size() || p.back() == L'\\' || g.dir[p.size()] == L'\\');
        if (under && p.size() > best) {
            best = p.size();
            active = i;
        }
    }
    {
        struct SideRow {
            RECT r;
            int number;  // 第幾個釘選（Alt+數字）；磁碟是 0
        };
        std::vector<SideRow> rows(g.pins.size());
        int y = L.filter.bottom + S(8), number = 0, drivesY = -1;
        const int pinsY = y;
        y += S(24);
        for (size_t i = 0; i < g.pins.size(); ++i) {
            const Pin& p = g.pins[i];
            if (p.drive && drivesY < 0) {
                y += S(10);
                drivesY = y;
                y += S(24);
            }
            rows[i] = {RECT{S(8), y, L.side - S(8), y + S(32)}, p.drive ? 0 : ++number};
            if (rows[i].r.bottom <= L.status.top) g.zones.push_back({rows[i].r, Z_NAV, (int)i + 1, p.path});  // n = 釘選序號 + 1（路徑列的 Z_NAV 是 0），右鍵選單用
            y += S(34);
        }
        auto header = [&](HDC dc, wchar_t icon, const wchar_t* label, int y) {  // 區段標題用圖示，與下面項目的圖示對齊
            const int ix = PathIconX({S(8), y, L.side - S(8), y + S(22)});
            Glyph(dc, icon, label, {ix, y, ix + PathIconSize(), y + S(22)}, cFaint, g.fIconSm);
        };
        // plain：平常的樣子（畫進快取用）；否則依目前所在、滑鼠位置上色。
        auto pinRow = [&](HDC dc, size_t i, bool plain) {
            const Pin& p = g.pins[i];
            const RECT r = rows[i].r;
            const bool act = !plain && i == active;
            if (act) Fill(dc, r, cSel, S(8));
            else if (!plain && Hot(r)) Fill(dc, r, cHoverSide, S(8));
            const int textX = DrawPathIcon(dc, p.path, r);
            const bool space = p.drive && p.total;
            std::wstring spaceText;  // 「剩 120 GB / 476 GB」：剩餘 / 總容量
            int spaceW = S(46);
            if (space) {
                spaceText = L"剩 " + FreeText(p.free) + L" / " + FreeText(p.total);
                SelectObject(dc, g.fSmall);
                spaceW = TextW(dc, spaceText) + S(16);
            }
            SelectObject(dc, g.fUi);
            Text(dc, p.label, {textX, r.top, r.right - spaceW, r.bottom}, act ? cText : RGB(200, 202, 208), DT_END_ELLIPSIS);
            if (rows[i].number >= 1 && rows[i].number <= 9) {
                SelectObject(dc, g.fSmall);
                Text(dc, L"Alt+" + std::to_wstring(rows[i].number), {r.right - S(46), r.top, r.right - S(8), r.bottom}, cFaint, DT_RIGHT);
            }
            if (space) {  // 磁碟機：右邊剩餘／總容量，列底一條用量條；用掉九成以上變紅
                const double used = 1.0 - (double)p.free / p.total;
                const bool full = used > 0.9;
                const COLORREF bar = full ? cFull : cAccent;
                SelectObject(dc, g.fSmall);
                Text(dc, spaceText, {r.right - spaceW, r.top, r.right - S(8), r.bottom - S(3)}, full ? cFull : cFaint, DT_RIGHT);
                const RECT b{textX, r.bottom - S(6), r.right - S(8), r.bottom - S(3)};
                Fill(dc, b, cLine, S(3));
                Fill(dc, {b.left, b.top, b.left + std::max(S(3), int((b.right - b.left) * used)), b.bottom}, bar, S(3));
            }
        };
        // 快取是在什麼條件下畫的：尺寸、字型、圖示，以及每一列的內容
        std::wstring sideKey;
        {
            wchar_t nb[200];
            swprintf_s(nb, L"%d,%d,%d,%d,%d,%u,%p,%p,%p,%u|", (int)L.side, (int)rc.bottom, (int)L.filter.bottom, (int)L.status.top,
                       (int)L.status.bottom, g.dpi, (void*)g.fUi, (void*)g.fSmall, (void*)g.fIconSm, g_pathImgGen);
            sideKey = nb;
            sideKey += g.hotkey;
            for (const Pin& p : g.pins) {
                swprintf_s(nb, L"|%d,%llu,%llu,", p.drive ? 1 : 0, (unsigned long long)p.free, (unsigned long long)p.total);
                sideKey += nb;
                sideKey += p.path;
                sideKey += L'|';
                sideKey += p.label;
            }
        }
        if (sideKey != g_sideHave) {
            HDC sdc = g_sideCache.Get(wdc, L.side, rc.bottom);
            HDC b = sdc ? sdc : dc;  // 快取配置不出來就直接畫在主緩衝上
            if (sdc) {
                SetBkMode(b, TRANSPARENT);
                SelectObject(b, GetStockObject(DC_BRUSH));
                SelectObject(b, GetStockObject(DC_PEN));
            }
            Fill(b, {0, 0, L.side, rc.bottom}, cSide);
            header(b, 0xE718, L"釘選", pinsY);
            if (drivesY >= 0) header(b, 0xEDA2, L"磁碟", drivesY);
            for (size_t i = 0; i < g.pins.size(); ++i) pinRow(b, i, true);
            if (sdc) g_sideHave = sideKey;
            else g_sideHave.clear();
        }
        if (!g_sideHave.empty()) BitBlt(dc, 0, 0, L.side, rc.bottom, g_sideCache.dc, 0, 0, SRCCOPY);
        for (size_t i = 0; i < g.pins.size(); ++i)
            if (i == active || Hot(rows[i].r) || (int)i == g.dropPin) {
                Fill(dc, rows[i].r, cSide);
                pinRow(dc, i, false);
                if ((int)i == g.dropPin) Outline(dc, rows[i].r, cAccent, S(8));
            }
    }

    const RECT gear{S(8), L.status.top, L.side - S(8), L.status.bottom};
    Fill(dc, {0, L.status.top, L.side, L.status.bottom}, cSide);
    if (Hot(gear)) Fill(dc, gear, cSel, S(8));
    Glyph(dc, 0xE713, L"⚙", {S(15), gear.top, S(39), gear.bottom}, cAccent, g.fIcon);
    SelectObject(dc, g.fUi);
    Text(dc, L"設定", {S(46), gear.top, S(90), gear.bottom}, cText);
    g.zones.push_back({gear, Z_SETTINGS, 0, L""});

    // 分頁列
    {
        SelectObject(dc, g.fUi);
        const int n = (int)g.tabs.size();
        const TabStrip st = GetStrip(L);
        int tx = L.tabs.left;
        for (int i = st.first; i < st.first + st.count; ++i) {
            const RECT r{tx, L.tabs.top, tx + st.tw - S(4), L.tabs.bottom};
            const bool act = i == g.tab, narrow = r.right - r.left < S(68);  // 窄分頁只放得下圖示或關閉鈕其中一個
            if (act) Fill(dc, r, cSel, S(8));
            else if (Hot(r)) Fill(dc, r, cHover, S(8));
            const int closeW = n > 1 && (!narrow || act) ? S(24) : 0;
            if (closeW) {  // 關閉鈕的區域要排在分頁本身之前，點擊時才會先比對到
                const int cy = (r.top + r.bottom) / 2, cx = (r.left + r.right) / 2;
                const RECT x = narrow ? RECT{cx - S(12), cy - S(10), cx + S(12), cy + S(10)}  // 窄的作用中分頁：關閉鈕取代圖示
                                      : RECT{r.right - closeW - S(4), cy - S(10), r.right - S(4), cy + S(10)};
                if (Hot(x)) Fill(dc, x, act ? cSelHi : cSel, S(6));
                Glyph(dc, 0xE711, L"\u00D7", x, Hot(x) ? cText : act ? cDim : cFaint, g.fIconSm);
                SelectObject(dc, g.fUi);
                g.zones.push_back({x, Z_TABCLOSE, i, L""});
            }
            const std::wstring& tdir = act ? g.dir : g.tabs[i].dir;
            bool fits = false;
            if (!(narrow && closeW)) {
                const std::wstring name = NameOf(tdir);
                const int textX = DrawPathIcon(dc, tdir, r);
                const RECT tr{textX, r.top, r.right - closeW - S(6), r.bottom};
                fits = TextW(dc, name) <= tr.right - tr.left;
                if (tr.right - tr.left >= S(16)) Text(dc, name, tr, act ? cText : cDim, DT_END_ELLIPSIS);
            }
            g.zones.push_back({r, Z_TAB, i, fits ? L"" : tdir});  // arg：名字顯示不全時，滑鼠停上去要提示的完整路徑
            tx += st.tw;
        }
        if (st.count < n) {  // 收起來的分頁：» 加上數量，點了列出全部分頁
            if (Hot(st.more)) Fill(dc, st.more, cHover, S(8));
            Text(dc, L"\u00BB " + std::to_wstring(n - st.count), st.more, Hot(st.more) ? cText : cDim, DT_CENTER);
            g.zones.push_back({st.more, Z_TABMORE, 0, L""});
        }
        if (Hot(st.plus)) Fill(dc, st.plus, cHover, S(8));
        Glyph(dc, 0xE710, L"+", st.plus, Hot(st.plus) ? cText : cDim, g.fIconSm);
        g.zones.push_back({st.plus, Z_TABNEW, 0, L""});
    }

    // 標題列按鈕
    {
        const bool zoomed = IsZoomed(h) != FALSE;
        const struct {
            int kind;
            wchar_t icon;
            const wchar_t* fallback;
        } caps[] = {{Z_MIN, 0xE921, L"\u2013"}, {Z_MAX, wchar_t(zoomed ? 0xE923 : 0xE922), L"\u25A1"}, {Z_CLOSE, 0xE8BB, L"\u00D7"}};
        const int bw = (L.caption.right - L.caption.left) / 3;
        for (int i = 0; i < 3; ++i) {
            const RECT r{L.caption.left + i * bw, L.caption.top, L.caption.left + (i + 1) * bw, L.caption.bottom};
            const bool hot = Hot(r), close = caps[i].kind == Z_CLOSE;
            if (hot) Fill(dc, r, close ? RGB(196, 43, 28) : RGB(45, 47, 52));
            Glyph(dc, caps[i].icon, caps[i].fallback, r, hot ? RGB(255, 255, 255) : cDim, g.fCaption);
            g.zones.push_back({r, caps[i].kind, 0, L""});
        }
    }

    // 測試版：頂端一條色帶，標題列右側（拖曳區）一個標籤
    if (g.demo) {
        Fill(dc, {0, 0, rc.right, S(3)}, cDemo);
        const RECT b{L.caption.left - S(46), S(12), L.caption.left - S(4), S(32)};
        Fill(dc, b, cDemo, S(6));
        SelectObject(dc, g.fSmall);
        Text(dc, L"測試版", b, RGB(255, 255, 255), DT_CENTER);
    }

    // 過濾框的底與放大鏡
    Fill(dc, L.filter, cEdit, S(8));
    Glyph(dc, 0xE721, L"", {L.filter.left + S(4), L.filter.top, L.filter.left + S(32), L.filter.bottom}, cFaint, g.fIconSm);
    g.zones.push_back({L.filter, Z_FIND, 0, L""});  // 點框內空白處也聚焦到搜尋；在標題列裡，不算拖曳區

    // 路徑列
    SelectObject(dc, g.fUi);
    int x = L.crumb.left;
    struct Btn {
        wchar_t icon;
        const wchar_t* glyph;
        int kind;
        bool on;
    } const btns[] = {{0xE72B, L"\u2190", Z_BACK, g.navPos > 0},
                      {0xE72A, L"\u2192", Z_FWD, g.navPos + 1 < (int)g.nav.size()},
                      {0xE74A, L"\u2191", Z_UP, !ParentOf(g.dir).empty()}};
    const int crumbY = (L.crumb.top + L.crumb.bottom) / 2;
    for (const Btn& b : btns) {
        const RECT r{x, crumbY - S(14), x + S(28), crumbY + S(14)};
        if (b.on && Hot(r)) Fill(dc, r, cHover, S(6));
        Glyph(dc, b.icon, b.glyph, r, b.on ? cText : cFaint, g.fIconSm);
        if (b.on) g.zones.push_back({r, b.kind, 0, L""});
        x += S(30);
    }
    SelectObject(dc, g.fUi);
    x = CrumbTextX(L);
    const int crumbX = x;
    if (g.pathEditing) {  // 輸入框本身是子視窗，這裡只畫它後面的底
        Fill(dc, {x - S(8), L.crumb.top + S(1), L.crumb.right, L.crumb.bottom - S(1)}, cEdit, S(8));
    } else if (g.searching()) {
        Text(dc, L"搜尋結果", {x, L.crumb.top, x + S(120), L.crumb.bottom}, cDim);
        Text(dc, L"Esc 回到 " + NameOf(g.dir), {x + S(120), L.crumb.top, L.crumb.right, L.crumb.bottom}, cFaint, DT_RIGHT | DT_END_ELLIPSIS);
    } else {
        std::vector<std::pair<std::wstring, std::wstring>> segs;  // 顯示文字、對應路徑
        std::wstring acc;
        {
            const auto& d = g.dir;
            for (size_t i = 0; i < d.size();) {
                size_t j = d.find(L'\\', i);
                if (j == std::wstring::npos) j = d.size();
                if (j > i) {
                    auto part = d.substr(i, j - i);
                    if (!acc.empty()) acc += L'\\';
                    acc += part;
                    segs.emplace_back(std::move(part), acc.size() == 2 ? acc + L"\\" : acc);
                }
                i = j + 1;
            }
        }
        const std::wstring sep = L"  \u203A  ";
        const int crumbR = L.crumb.right;
        const int avail = crumbR - x, sepW = TextW(dc, sep);
        size_t first = 0;
        auto width = [&](size_t from) {
            int w = from ? TextW(dc, L"\u2026") + sepW : 0;
            for (size_t i = from; i < segs.size(); ++i) w += TextW(dc, segs[i].first) + (i + 1 < segs.size() ? sepW : 0);
            return w;
        };
        while (first + 1 < segs.size() && width(first) > avail) ++first;
        if (first) {
            Text(dc, L"\u2026", {x, L.crumb.top, x + S(40), L.crumb.bottom}, cFaint);
            x += TextW(dc, L"\u2026");
            Text(dc, sep, {x, L.crumb.top, x + sepW, L.crumb.bottom}, cFaint);
            x += sepW;
        }
        for (size_t i = first; i < segs.size(); ++i) {
            const int w = TextW(dc, segs[i].first);
            const RECT r{x, L.crumb.top, std::min<int>(x + w, crumbR), L.crumb.bottom};
            const bool last = i + 1 == segs.size();
            Text(dc, segs[i].first, r, last || Hot(r) ? cText : cDim, DT_END_ELLIPSIS);
            if (!last) g.zones.push_back({r, Z_NAV, 0, segs[i].second});
            x += w;
            if (!last) {
                Text(dc, sep, {x, L.crumb.top, x + sepW, L.crumb.bottom}, cFaint);
                x += sepW;
            }
        }
    }

    // 路徑列其餘的空白處（含目前這一段）：點下去變成可以複製、修改的完整路徑。排在各段之後，各段優先
    if (!g.searching() && !g.pathEditing) g.zones.push_back({{crumbX, L.crumb.top, L.crumb.right, L.crumb.bottom}, Z_PATHEDIT, 0, L""});

    // 右下角：最右邊是清單／縮圖的切換開關（一整個是一顆按鈕，圓鈕在左是清單、在右是縮圖），左邊是終端機按鈕
    int statusR = L.status.right;
    {
        const int bh = S(24), by = (L.status.top + L.status.bottom - bh) / 2, kw = S(28);
        const RECT sw{L.status.right - S(12) - S(56), by, L.status.right - S(12), by + bh};
        const bool canSwitch = !g.searching();  // 搜尋結果固定用清單
        Fill(dc, sw, canSwitch && Hot(sw) ? cSel : cEdit, bh);
        const RECT knob = g.grid ? RECT{sw.right - S(3) - kw, sw.top + S(3), sw.right - S(3), sw.bottom - S(3)}
                                 : RECT{sw.left + S(3), sw.top + S(3), sw.left + S(3) + kw, sw.bottom - S(3)};
        Fill(dc, knob, canSwitch ? cSelHi : cSel, bh - S(6));
        Glyph(dc, g.grid ? 0xF0E2 : 0xE8FD, g.grid ? L"\u25A6" : L"\u2261", knob, canSwitch ? cText : cFaint, g.fIconSm);
        if (canSwitch) g.zones.push_back({sw, Z_VIEW, g.grid ? 0 : 1, L""});
        SelectObject(dc, g.fSmall);
        const std::wstring label = L"終端機";
        const int iconW = g.fIcon ? S(16) : 0, textOff = S(10) + iconW + (iconW ? S(6) : 0);
        const int tw = textOff + TextW(dc, label) + S(10);
        const RECT term{sw.left - S(8) - tw, by, sw.left - S(8), by + bh};
        const bool hot = Hot(term);
        Fill(dc, term, hot ? cSel : cEdit, S(8));
        if (iconW) Glyph(dc, 0xE756, L"", {term.left + S(10), by, term.left + S(10) + iconW, by + bh}, hot ? cText : cDim, g.fIconSm);
        SelectObject(dc, g.fSmall);
        Text(dc, label, {term.left + textOff, by, term.right, by + bh}, hot ? cText : cDim);
        g.zones.push_back({term, Z_TERM, 0, L""});
        statusR = term.left - S(12);
    }

    // 欄位標題
    SelectObject(dc, g.fSmall);
    RECT lc;
    GetClientRect(g.list, &lc);
    const Cols c = GetCols(lc.right);
    const int ox = L.list.left;
    const SortPref sp = PrefFor(g.dir);
    auto head = [&](const wchar_t* title, int col, int l, int r, UINT align) {
        std::wstring t = title;
        if (!g.searching() && col == sp.col) t += sp.desc ? L"  \u25BE" : L"  \u25B4";
        const RECT hr{ox + l, L.header.top, ox + r, L.header.bottom};
        const bool sortable = !g.searching() && col >= 0;
        Text(dc, t, hr, sortable && Hot(hr) ? cText : sortable && col == sp.col ? cDim : cFaint, align);
        if (sortable) g.zones.push_back({hr, Z_SORT, col, L""});
    };
    if (g.grid) {  // 縮圖檢視沒有欄位，標題只當排序按鈕用
        head(L"名稱", 0, S(14), S(100), DT_LEFT);
        head(L"修改日期", 1, S(100), S(210), DT_LEFT);
        head(L"大小", 2, S(210), S(290), DT_LEFT);
    } else {
        head(L"名稱", 0, c.nameL, c.nameR, DT_LEFT);
        if (g.searching()) head(L"位置", -1, c.locL, c.locR, DT_LEFT);
        head(L"修改日期", 1, c.dateL, c.dateR, DT_LEFT);
        head(L"大小", 2, c.sizeL, c.sizeR, DT_RIGHT);
    }
    Fill(dc, {L.header.left, L.header.bottom - 1, rc.right, L.header.bottom}, cLine);

    // 狀態列
    Fill(dc, {L.status.left, L.status.top, rc.right, L.status.top + 1}, cLine);
    SelectObject(dc, g.fSmall);
    Text(dc, StatusText(), {L.status.left + S(14), L.status.top, statusR, L.status.bottom},
         g.note.empty() ? cDim : cAccent, DT_END_ELLIPSIS);

    BitBlt(wdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
    EndPaint(h, &ps);
}

int FontHeight(HFONT f) {
    HDC dc = GetDC(nullptr);
    HGDIOBJ old = SelectObject(dc, f);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(nullptr, dc);
    return tm.tmHeight;
}

void DoLayout() {
    if (!g.list) return;
    const Lay L = GetLay();
    // 單行 EDIT 把文字畫在頂端，所以高度取字型的實際行高，再整個置中在框裡
    const int eh = FontHeight(g.fEdit), ex = L.filter.left + S(32);
    MoveWindow(g.edit, ex, L.filter.top + (L.filter.bottom - L.filter.top - eh) / 2, L.filter.right - S(10) - ex, eh, TRUE);
    const int ph = FontHeight(g.fUi), px = CrumbTextX(L);
    MoveWindow(g.pathEdit, px, (L.crumb.top + L.crumb.bottom - ph) / 2, L.crumb.right - S(8) - px, ph, TRUE);
    for (HWND lv : {g.listRows, g.listGrid})
        MoveWindow(lv, L.list.left, L.list.top, L.list.right - L.list.left, L.list.bottom - L.list.top, TRUE);
    FitGrid();
    ListView_SetColumnWidth(g.listRows, 0, LVSCW_AUTOSIZE_USEHEADER);
    InvalidateRect(g.wnd, nullptr, FALSE);
}

bool HasFont(const wchar_t* face) {
    LOGFONTW lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    wcscpy_s(lf.lfFaceName, face);
    bool found = false;
    HDC dc = GetDC(nullptr);
    EnumFontFamiliesExW(dc, &lf, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM p) { return *(bool*)p = true, 0; },
                        (LPARAM)&found, 0);
    ReleaseDC(nullptr, dc);
    return found;
}

void MakeFonts() {
    for (HFONT* f : {&g.fUi, &g.fSmall, &g.fEdit, &g.fIcon, &g.fIconSm, &g.fCaption})
        if (*f) DeleteObject(*f), *f = nullptr;
    auto mk = [&](int px, int weight, const wchar_t* face) {
        return CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
    };
    g.fUi = mk(MulDiv(105, g.dpi, 720), FW_NORMAL, L"Microsoft JhengHei UI");
    g.fSmall = mk(MulDiv(90, g.dpi, 720), FW_NORMAL, L"Microsoft JhengHei UI");
    g.fEdit = mk(MulDiv(110, g.dpi, 720), FW_NORMAL, L"Microsoft JhengHei UI");
    static const wchar_t* iconFace = HasFont(L"Segoe Fluent Icons") ? L"Segoe Fluent Icons"
                                     : HasFont(L"Segoe MDL2 Assets") ? L"Segoe MDL2 Assets"
                                                                     : nullptr;
    if (iconFace) {
        g.fIcon = mk(S(16), FW_NORMAL, iconFace);
        g.fIconSm = mk(S(13), FW_NORMAL, iconFace);
        g.fCaption = mk(S(10), FW_NORMAL, iconFace);
    }
}

// ---------------------------------------------------------------- 確認對話框
// 系統的 MessageBox 是淺色、出現在螢幕中間；這個是深色、出現在檔案清單中間，只有一行文字與「是／否」。

struct Confirm {
    std::wstring text;
    int focus = 0;    // 0 是、1 否：Enter 按下的那一個
    int hot = -1;     // 滑鼠所在的按鈕
    int result = -1;  // -1 還沒決定、1 是、0 否
    RECT btn[2]{};
};
Confirm* g_confirm = nullptr;

LRESULT CALLBACK ConfirmProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    Confirm* c = g_confirm;
    if (!c) return DefWindowProcW(h, m, w, l);
    switch (m) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC wdc = BeginPaint(h, &ps);
            RECT rc;
            GetClientRect(h, &rc);
            HDC dc = CreateCompatibleDC(wdc);
            HBITMAP bmp = CreateCompatibleBitmap(wdc, rc.right, rc.bottom);
            HGDIOBJ oldBmp = SelectObject(dc, bmp);
            SetBkMode(dc, TRANSPARENT);
            SelectObject(dc, GetStockObject(DC_BRUSH));
            SelectObject(dc, GetStockObject(DC_PEN));
            Fill(dc, rc, RGB(37, 39, 43));
            SelectObject(dc, g.fUi);
            Text(dc, c->text, {S(24), S(18), rc.right - S(24), S(54)}, cText, DT_END_ELLIPSIS);
            const wchar_t* labels[2] = {L"是", L"否"};
            for (int i = 0; i < 2; ++i) {
                const bool on = c->focus == i;
                Fill(dc, c->btn[i], on ? cAccent : c->hot == i ? cSelHi : cSel, S(8));
                Text(dc, labels[i], c->btn[i], on ? cBg : cText, DT_CENTER);
            }
            BitBlt(wdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
            SelectObject(dc, oldBmp);
            DeleteObject(bmp);
            DeleteDC(dc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
            TrackMouseEvent(&t);
            const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            const int hot = PtInRect(&c->btn[0], pt) ? 0 : PtInRect(&c->btn[1], pt) ? 1 : -1;
            if (hot != c->hot) c->hot = hot, InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (c->hot >= 0) c->hot = -1, InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_LBUTTONUP: {
            const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            if (PtInRect(&c->btn[0], pt)) c->result = 1;
            else if (PtInRect(&c->btn[1], pt)) c->result = 0;
            return 0;
        }
        case WM_KEYDOWN:
            switch (w) {
                case VK_RETURN: case VK_SPACE: c->result = c->focus == 0; break;
                case VK_ESCAPE: case 'N': c->result = 0; break;
                case 'Y': c->result = 1; break;
                case VK_LEFT: case VK_RIGHT: case VK_TAB:
                    c->focus ^= 1;
                    InvalidateRect(h, nullptr, FALSE);
                    break;
            }
            return 0;
        case WM_CLOSE:
            c->result = 0;
            return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// 問一個是非題，回傳是否按了「是」。Enter 預設按的是「是」。
bool ConfirmBox(const std::wstring& text) {
    static const wchar_t* const kConfirmClass = L"Folder.Confirm";
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = ConfirmProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kConfirmClass;
        RegisterClassExW(&wc);
        registered = true;
    }
    Confirm c;
    c.text = text;

    HDC sdc = GetDC(g.wnd);
    HGDIOBJ oldFont = SelectObject(sdc, g.fUi);
    const int tw = TextW(sdc, text);
    SelectObject(sdc, oldFont);
    ReleaseDC(g.wnd, sdc);
    const int w = std::clamp(tw + S(48), S(300), S(520)), h = S(116);
    const int bw = S(84), bh = S(32), m = S(16);
    c.btn[1] = {w - m - bw, h - m - bh, w - m, h - m};
    c.btn[0] = {c.btn[1].left - S(8) - bw, c.btn[1].top, c.btn[1].left - S(8), c.btn[1].bottom};

    RECT lr;  // 置中在檔案清單上，並確保整個在螢幕內
    GetWindowRect(g.list, &lr);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(g.wnd, MONITOR_DEFAULTTONEAREST), &mi);
    const int x = std::clamp<int>((lr.left + lr.right - w) / 2, mi.rcWork.left, mi.rcWork.right - w);
    const int y = std::clamp<int>((lr.top + lr.bottom - h) / 2, mi.rcWork.top, mi.rcWork.bottom - h);

    g_confirm = &c;
    HWND dlg = CreateWindowExW(WS_EX_TOOLWINDOW, kConfirmClass, L"", WS_POPUP, x, y, w, h, g.wnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!dlg) {
        g_confirm = nullptr;
        return false;
    }
    const BOOL dark = TRUE;
    const DWORD corner = 2 /*DWMWCP_ROUND*/;
    const COLORREF border = RGB(62, 65, 72);
    DwmSetWindowAttribute(dlg, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    DwmSetWindowAttribute(dlg, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof(corner));
    DwmSetWindowAttribute(dlg, 34 /*DWMWA_BORDER_COLOR*/, &border, sizeof(border));

    EnableWindow(g.wnd, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetForegroundWindow(dlg);
    SetFocus(dlg);
    MSG msg;
    bool quit = false;
    while (c.result < 0) {
        if (GetMessageW(&msg, nullptr, 0, 0) <= 0) {
            quit = true;
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EnableWindow(g.wnd, TRUE);  // 先恢復主視窗再關對話框，焦點才會回到主視窗
    DestroyWindow(dlg);
    g_confirm = nullptr;
    if (quit) PostQuitMessage((int)msg.wParam);
    return c.result == 1;
}

// ---------------------------------------------------------------- 輸入

// 視窗位置、大小與是否最大化：每次調整完、隱藏或結束時存，下次開啟還原。
void SaveWindow() {
    if (!g.windowLoaded || g.demo) return;
    WINDOWPLACEMENT wp{sizeof(wp)};
    if (!GetWindowPlacement(g.wnd, &wp)) return;
    const RECT& r = wp.rcNormalPosition;
    const bool maxed = IsZoomed(g.wnd) || (IsIconic(g.wnd) && (wp.flags & WPF_RESTORETOMAXIMIZED));
    char b[96];
    sprintf_s(b, "%ld %ld %ld %ld %d\n", r.left, r.top, r.right, r.bottom, maxed ? 1 : 0);
    WriteAll(g.dataDir + L"\\fm-window.txt", b);
}

void LoadWindow() {
    g.windowLoaded = true;
    const std::string s = ReadAll(g.dataDir + L"\\fm-window.txt");
    RECT r{};
    int maxed = 0;
    if (sscanf_s(s.c_str(), "%ld %ld %ld %ld %d", &r.left, &r.top, &r.right, &r.bottom, &maxed) < 4) return;
    if (r.right - r.left < S(300) || r.bottom - r.top < S(200)) return;
    if (!MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) return;  // 上次所在的螢幕已經不在了：用預設位置
    WINDOWPLACEMENT wp{sizeof(wp)};
    GetWindowPlacement(g.wnd, &wp);
    wp.rcNormalPosition = r;
    wp.showCmd = SW_HIDE;
    SetWindowPlacement(g.wnd, &wp);  // 視窗還沒顯示，觸發的 WM_SIZE 不會存
    g.startMaximized = maxed != 0;
}

void ShowMain() {
    RefreshDiskSpace();  // 每次叫出視窗時更新；檔案操作完的變化下次打開就看得到
    if (IsIconic(g.wnd)) ShowWindow(g.wnd, SW_RESTORE);
    else if (!IsWindowVisible(g.wnd)) ShowWindow(g.wnd, g.startMaximized ? SW_SHOWMAXIMIZED : SW_SHOW);
    g.startMaximized = false;
    SetForegroundWindow(g.wnd);
    SetFocus(g.edit);
    SendMessageW(g.edit, EM_SETSEL, 0, -1);
}

void HideMain() {
    SaveWindow();
    ShowWindow(g.wnd, SW_HIDE);
    FreeCanvases();
    if (g.histDirty) SaveHistory();
    SaveState();
}

void CopyPathText();

// F5：重讀資料夾、更新索引，並丟掉所有縮圖與圖示快取。
// 換了資料夾圖示（改 desktop.ini）不會動到資料夾的修改時間，縮圖快取認不出來，手動重新整理時也一併重做。
void RefreshAll() {
    DropThumbRequests();
    ClearThumbs();
    ClearPathImages();
    g.iconCache.clear();
    g.iconCache[L"<dir>"] = g.iconDir;
    g.iconCache[L""] = g.iconFile;
    for (Item& it : g.items) it.icon = -1;
    for (Item& it : g.dirItems) it.icon = -1;
    RefreshDiskSpace();
    Reload();
    StartCrawl(false);
    InvalidateRect(g.wnd, nullptr, FALSE);
    InvalidateRect(g.list, nullptr, FALSE);
}

// 回傳 true 表示已處理。fromEdit：按鍵來自過濾框（平常焦點都在這裡）。
bool OnKey(WPARAM vk, bool fromEdit) {
    const bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0, alt = GetKeyState(VK_MENU) < 0;
    const bool hasText = GetWindowTextLengthW(g.edit) > 0;
    if (alt) {
        if (vk == VK_UP) return GoUp(), true;
        if (vk == VK_LEFT) return GoHistory(-1), true;
        if (vk == VK_RIGHT) return GoHistory(1), true;
        if (vk == 'T') return OpenTerminal(), true;
        if (vk >= '1' && vk <= '9') {
            int n = (int)(vk - '1');
            for (const Pin& p : g.pins)
                if (!p.drive && n-- == 0) return Navigate(p.path), true;
            return true;
        }
        return false;
    }
    switch (vk) {
        case VK_UP: case VK_DOWN: case VK_PRIOR: case VK_NEXT:
            if (!fromEdit) return false;
            SendMessageW(g.list, WM_KEYDOWN, vk, 0);
            return true;
        case VK_HOME: case VK_END:
            if (!fromEdit || hasText) return false;
            SendMessageW(g.list, WM_KEYDOWN, vk, 0);
            return true;
        case VK_RETURN: {
            const int i = Focused();
            if (ctrl && g.searching()) Reveal(i);
            else if (ctrl && i >= 0 && i < (int)g.items.size() && g.items[i].dir) OpenTab(g.items[i].path);  // 資料夾開到新分頁
            else Activate(i);
            return true;
        }
        case VK_TAB:
            if (ctrl && g.tabs.size() > 1) {
                const int n = (int)g.tabs.size();
                SwitchTab((g.tab + (shift ? n - 1 : 1)) % n);
            }
            return true;
        case 'W': return ctrl ? (CloseTab(g.tab), true) : false;
        case 'G': return ctrl && !g.searching() ? (SetViewPref(g.grid ? 0 : 1), true) : false;
        case VK_ESCAPE:
            if (hasText) {
                SetWindowTextW(g.edit, L"");
                UpdateView();
            }
            return true;
        case VK_BACK:
            if (fromEdit && hasText) return false;
            GoUp();
            return true;
        case VK_DELETE:
            if (fromEdit && hasText) return false;
            StartDelete(SelectedPaths(), shift);
            return true;
        case VK_F2: return BeginRename(), true;
        case VK_F5: return RefreshAll(), true;
        case 'N': return ctrl && shift ? (NewFolder(), true) : false;
        case 'T': return ctrl ? (NewTab(g.dir), true) : false;
        case 'Z':  // 過濾框有字時交給它做文字復原
            if (!ctrl || (fromEdit && hasText)) return false;
            UndoDelete();
            return true;
        case 'E':  // 使用者要的就是檔案總管：接下來幾秒新開的視窗不要接管
            if (!ctrl) return false;
            g.explorerAllowUntil = GetTickCount64() + 5000;
            ShellExecuteW(g.wnd, L"open", g.dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return true;
        case 'L': case 'F':
            if (!ctrl) return false;
            SetSearchScope(vk == 'F');
            if (g.searching()) UpdateView();
            InvalidateRect(g.wnd, nullptr, FALSE);
            SetFocus(g.edit);
            SendMessageW(g.edit, EM_SETSEL, 0, -1);
            return true;
        case 'C': case 'X': {
            if (!ctrl) return false;
            if (vk == 'C' && shift) return CopyPathText(), true;
            DWORD a = 0, b = 0;
            SendMessageW(g.edit, EM_GETSEL, (WPARAM)&a, (LPARAM)&b);
            if (fromEdit && a != b) return false;  // 過濾框裡選了文字：照一般文字處理
            CopySelection(vk == 'X');
            return true;
        }
        case 'V':
            if (!ctrl || !ClipboardHasFiles()) return false;  // 剪貼簿是文字就貼進過濾框
            Paste();
            return true;
        case 'A':
            if (!ctrl || (fromEdit && hasText)) return false;
            ListView_SetItemState(g.list, -1, LVIS_SELECTED, LVIS_SELECTED);
            return true;
    }
    return false;
}

bool OnXButton(WPARAM w) {
    GoHistory(GET_XBUTTON_WPARAM(w) == XBUTTON1 ? -1 : 1);
    return true;
}

void CopyText(const std::wstring& s) {
    if (!OpenClipboard(g.wnd)) return;
    EmptyClipboard();
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t))) {
        memcpy(GlobalLock(mem), s.c_str(), (s.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(mem);
        if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
    }
    CloseClipboard();
}

// Ctrl+Shift+C：複製選取項目的完整路徑（一行一個）；沒有選取就複製目前資料夾的路徑。
void CopyPathText() {
    auto paths = SelectedPaths();
    if (paths.empty()) paths.push_back(g.dir);
    std::wstring s;
    for (const auto& p : paths) s += (s.empty() ? L"" : L"\r\n") + p;
    CopyText(s);
    g.note = paths.size() == 1 ? L"已複製路徑 " + paths[0] : L"已複製 " + Num(paths.size()) + L" 個路徑";
    InvalidateRect(g.wnd, nullptr, FALSE);
}

void BeginPathEdit() {
    if (g.searching() || g.pathEditing) return;
    g.pathEditing = true;
    SetWindowTextW(g.pathEdit, g.dir.c_str());
    ShowWindow(g.pathEdit, SW_SHOW);
    SetFocus(g.pathEdit);
    SendMessageW(g.pathEdit, EM_SETSEL, 0, -1);
    InvalidateRect(g.wnd, nullptr, FALSE);
}

// go：按了 Enter，前往輸入的路徑；是檔案就開它所在的資料夾並停在它上面。
void EndPathEdit(bool go) {
    if (!g.pathEditing) return;
    g.pathEditing = false;  // 先清掉：下面藏起輸入框會再觸發一次 WM_KILLFOCUS
    wchar_t buf[2048] = L"";
    GetWindowTextW(g.pathEdit, buf, _countof(buf));
    const bool hadFocus = GetFocus() == g.pathEdit;
    ShowWindow(g.pathEdit, SW_HIDE);
    if (hadFocus) SetFocus(g.edit);
    InvalidateRect(g.wnd, nullptr, FALSE);
    if (!go) return;
    StrTrimW(buf, L" \"");
    std::wstring p = buf;
    wchar_t expanded[2048];
    if (ExpandEnvironmentStringsW(p.c_str(), expanded, _countof(expanded))) p = expanded;  // 支援 %USERPROFILE% 之類
    NormalizeOpenPath(p);
    if (p.empty() || _wcsicmp(p.c_str(), g.dir.c_str()) == 0) return;
    if (PathIsDirectoryW(p.c_str())) {
        Navigate(p);
    } else if (PathFileExistsW(p.c_str())) {
        Navigate(ParentOf(p), true, NameOf(p));
    } else {
        g.note = L"找不到 " + p;
        InvalidateRect(g.wnd, nullptr, FALSE);
    }
}

LRESULT CALLBACK PathEditProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    switch (m) {
        case WM_KEYDOWN:
            if (w == VK_RETURN) return EndPathEdit(true), 0;
            if (w == VK_ESCAPE) return EndPathEdit(false), 0;
            if (w == 'A' && GetKeyState(VK_CONTROL) < 0) return SendMessageW(h, EM_SETSEL, 0, -1), 0;
            break;
        case WM_CHAR:
            if (w == L'\r' || w == L'\n' || w == 27 || w == 1) return 0;  // 不要嗶聲
            break;
        case WM_KILLFOCUS:
            EndPathEdit(false);
            break;
    }
    return DefSubclassProc(h, m, w, l);
}

LRESULT CALLBACK EditProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    switch (m) {
        case WM_KEYDOWN: case WM_SYSKEYDOWN:
            if (OnKey(w, true)) return 0;
            break;
        case WM_CHAR:
            // 控制字元會讓編輯框嗶一聲或插入怪字；只放行退格與文字的全選／複製／貼上／剪下／復原。
            if (w == 0x7F || (w < 0x20 && w != 8 && w != 1 && w != 3 && w != 0x16 && w != 0x18 && w != 0x1A)) return 0;
            break;
        case WM_SYSCHAR:
            if ((w >= L'1' && w <= L'9') || w == L't' || w == L'T') return 0;
            break;
        case WM_MOUSEWHEEL:
            return SendMessageW(g.wnd, m, w, l);  // 統一由主視窗轉給清單（那裡有防止遞迴的保護）
        case WM_XBUTTONUP:
            return OnXButton(w);
    }
    return DefSubclassProc(h, m, w, l);
}

LRESULT CALLBACK ListProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    switch (m) {
        case WM_PAINT: case WM_PRINTCLIENT:
            if (h == g.listGrid && !g_gridPaint.painting) {  // 見 GridPaint
                GridPaint& gp = g_gridPaint;
                LRESULT r = 0;
                gp.cal = 0;
                if (m == WM_PAINT && !w) {
                    // 自己準備緩衝，請控制項畫進去，再一次貼上畫面：這樣才確知哪個 DC 是真的要畫的，
                    // 緩衝也能留著重複用（控制項內建的雙重緩衝每次重畫都重新配置）。
                    PAINTSTRUCT ps;
                    HDC wdc = BeginPaint(h, &ps);
                    RECT rc;
                    GetClientRect(h, &rc);
                    HDC dc = g_gridCanvas.Get(wdc, rc.right, rc.bottom);
                    HDC to = dc ? dc : wdc;  // 緩衝配置不出來就直接畫（這時分不出真假，全部照畫）
                    const int saved = SaveDC(to);
                    IntersectClipRect(to, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right, ps.rcPaint.bottom);
                    SelectObject(to, GetStockObject(DC_BRUSH));
                    SelectObject(to, GetStockObject(DC_PEN));
                    Fill(to, ps.rcPaint, cBg);
                    gp.realDc = dc;
                    gp.painting = true;
                    DefSubclassProc(h, WM_PRINTCLIENT, (WPARAM)to, PRF_CLIENT);
                    gp.painting = false;
                    RestoreDC(to, saved);
                    if (dc)
                        BitBlt(wdc, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top, dc,
                               ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
                    EndPaint(h, &ps);
                } else {  // 別人指定了要畫到哪個 DC（例如系統要視窗的畫面）
                    gp.realDc = (HDC)w;
                    gp.painting = true;
                    r = DefSubclassProc(h, m, w, l);
                    gp.painting = false;
                }
                return r;
            }
            break;
        case WM_KEYDOWN: case WM_SYSKEYDOWN:
            if (OnKey(w, false)) return 0;
            break;
        case WM_CHAR:
            if (w >= 0x20 && w != 0x7F) {  // 在清單上打字：轉給過濾框
                SetFocus(g.edit);
                SendMessageW(g.edit, WM_CHAR, w, l);
                return 0;
            }
            break;
        case WM_SYSCHAR:
            if ((w >= L'1' && w <= L'9') || w == L't' || w == L'T') return 0;
            break;
        case WM_XBUTTONUP:
            return OnXButton(w);
        case WM_MBUTTONUP: {  // 中鍵點資料夾：在背景開新分頁
            LVHITTESTINFO ht{};
            ht.pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            const int i = ListView_HitTest(h, &ht);
            if (i >= 0 && i < (int)g.items.size() && g.items[i].dir) OpenTabBackground(g.items[i].path);
            return 0;
        }
        case WM_CTLCOLOREDIT:  // 重新命名的輸入框
            SetTextColor((HDC)w, cText);
            SetBkColor((HDC)w, cEdit);
            return (LRESULT)g.brEdit;
    }
    return DefSubclassProc(h, m, w, l);
}

void Tray(DWORD action) {
    NOTIFYICONDATAW nd{sizeof(nd)};
    nd.hWnd = g.wnd;
    nd.uID = 1;
    nd.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nd.uCallbackMessage = WM_APP_TRAY;
    nd.hIcon = g.appIconSm ? g.appIconSm : LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nd.szTip, (L"Folder  " + g.hotkey).c_str());
    Shell_NotifyIconW(action, &nd);
}

// ---------------------------------------------------------------- 單一實例、自動更新

// 排程的 demo 用私有的資料目錄、視窗類別和單一實例鎖，不接管檔案總管。
std::wstring demoSuffix;
const wchar_t* MutexName() {
    static const std::wstring isolated = L"Local\\Folder.Fm.Demo" + demoSuffix;
    return g.demo ? isolated.c_str() : L"Local\\Folder.Fm.Instance";
}

void RegisterKeys() {
    if (g.demo) return;
    struct {
        UINT mod, vk;
        const wchar_t* name;
    } const keys[] = {{MOD_ALT, VK_OEM_3, L"Alt+`"}, {MOD_CONTROL | MOD_ALT, 'J', L"Ctrl+Alt+J"}, {MOD_WIN | MOD_ALT, 'J', L"Win+Alt+J"}};
    for (const auto& k : keys) {
        if (RegisterHotKey(g.wnd, 1, k.mod | MOD_NOREPEAT, k.vk)) {
            g.hotkey = k.name;
            break;
        }
    }
}

bool ExeTime(FILETIME& t) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(g.exePath.c_str(), GetFileExInfoStandard, &a)) return false;
    t = a.ftLastWriteTime;
    return true;
}

// 換成新版：存好所有狀態，交出單一實例鎖、快速鍵、系統匣圖示，啟動新版，自己結束。
void Restart() {
    SaveWindow();
    if (g.histDirty) SaveHistory();
    SaveState();
    SaveResume();
    Tray(NIM_DELETE);
    UnregisterHotKey(g.wnd, 1);
    if (g.mutex) CloseHandle(g.mutex), g.mutex = nullptr;
    std::wstring cmd = L"\"" + g.exePath + L"\" --resume " + (g.demo ? L"--demo" : L"--background");
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(g.exePath.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        Logf(L"update\trestart failed\t" + std::to_wstring(GetLastError()));
        g.mutex = CreateMutexW(nullptr, TRUE, MutexName());
        RegisterKeys();
        if (!g.demo) Tray(NIM_ADD);
        g.updateReady = false;
        ExeTime(g.exeTime);  // 這個版本不再重試
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Logf(L"update\trestarting");
    g.restarting = true;
    DestroyWindow(g.wnd);
}

// build.bat 先把執行中的舊檔改名，再把新版放到同一個路徑（見 build.bat 的 :place）。
// 這裡發現新版後，等視窗收起來、沒有在跑的事情時才重啟，使用者不會被打斷。
void CheckUpdate() {
    if (!g.updateReady) {
        FILETIME t;
        if (!ExeTime(t) || CompareFileTime(&t, &g.exeTime) == 0) return;
        HANDLE f = CreateFileW(g.exePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;  // 還有人在寫入
        CloseHandle(f);
        g.updateReady = true;
        Logf(L"update\tnew version found");
        InvalidateRect(g.wnd, nullptr, FALSE);
    }
    const bool idle = g.demo || !IsWindowVisible(g.wnd);  // demo 是測試用、一直開著，發現就換
    if (idle && !activeDeletes && IsWindowEnabled(g.wnd) && !g.crawling && !g.renaming) Restart();
}

// ---------------------------------------------------------------- 取代檔案總管

constexpr wchar_t kVerb[] = L"Folder.Fm";
constexpr wchar_t kWinE[] = L"Software\\Classes\\CLSID\\{52205fd8-5dfb-447d-801a-d0b52f2e83e1}";

// 僅修改目前使用者的資料夾、磁碟機和 Win+E 設定。
struct ShellValue {
    std::wstring key, want;
    const wchar_t* name = nullptr;
    bool optional = false;
    std::wstring old;
    bool exists = false;

    bool Read() {
        wchar_t data[2048]{};
        DWORD bytes = sizeof(data);
        auto err = RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_SZ, nullptr, data, &bytes);
        exists = err == ERROR_SUCCESS;
        if (exists) old = data;
        else old.clear();
        return exists || err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
    }
    bool Matches() const { return exists && !_wcsicmp(old.c_str(), want.c_str()); }
    bool Write(bool set, const std::wstring& value) const {
        if (set) return RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_SZ, value.c_str(),
                                        DWORD((value.size()+1)*sizeof(wchar_t))) == ERROR_SUCCESS;
        return RegDeleteKeyValueW(HKEY_CURRENT_USER, key.c_str(), name) == ERROR_SUCCESS;
    }
};

std::vector<ShellValue> ShellValues() {
    const auto cmd = L"\"" + g.exePath + L"\"";
    std::vector<ShellValue> values;
    for (const auto* cls : {L"Directory", L"Drive"}) {
        const auto shell = std::wstring(L"Software\\Classes\\") + cls + L"\\shell";
        const auto verb = shell + L"\\" + kVerb;
        values.push_back({verb + L"\\command", cmd + L" --shell \"%1\""});
        values.push_back({verb, L"用 Folder 開啟"});
        values.push_back({shell, kVerb});
        for (const auto* action : {L"open", L"explore"})
            values.push_back({shell + L"\\" + action + L"\\command", cmd + L" \"%1\"", nullptr, true});
    }
    const auto key = std::wstring(kWinE) + L"\\shell\\opennewwindow\\command";
    values.push_back({key, cmd});
    values.push_back({key, L"", L"DelegateExecute"});
    return values;
}

bool ShellEnabled() {
    for (auto& v : ShellValues())
        if (!v.optional && (!v.Read() || !v.Matches())) return false;
    return true;
}

bool RegisterShell(bool on) {
    if (g.demo) return false;
    auto values = ShellValues();
    std::vector<ShellValue*> edits;
    for (auto& v : values) {
        if (!v.Read()) return false;
        if (on && v.optional && !v.exists) {
            HKEY key;
            auto parent = v.key.substr(0, v.key.rfind(L'\\'));
            if (RegOpenKeyExW(HKEY_CURRENT_USER, parent.c_str(), 0, KEY_READ, &key) == ERROR_SUCCESS) {
                RegCloseKey(key);
                continue;
            }
        }
        if (v.exists && !v.Matches()) {
            if (v.optional) continue;
            if (!on || !v.old.empty() || !v.key.ends_with(L"\\shell")) return false;
        }
        if (on != v.Matches()) edits.push_back(&v);
    }
    size_t done = 0;
    for (; done < edits.size(); ++done)
        if (!edits[done]->Write(on, edits[done]->want)) break;
    bool ok = done == edits.size() && ShellEnabled() == on;
    for (auto* v : edits) {
        auto check = *v;
        if (!check.Read() || (on ? !check.Matches() : check.exists)) ok = false;
    }
    if (!ok) {
        while (done) {
            auto* v = edits[--done];
            v->Write(v->exists, v->old);
        }
    }
    if (!on || !ok) {
        for (auto* v : edits) {
            if (!v->key.ends_with(L"\\command")) continue;
            SHDeleteEmptyKeyW(HKEY_CURRENT_USER, v->key.c_str());
            SHDeleteEmptyKeyW(HKEY_CURRENT_USER, v->key.substr(0, v->key.rfind(L'\\')).c_str());
        }
        SHDeleteEmptyKeyW(HKEY_CURRENT_USER, (std::wstring(kWinE) + L"\\shell").c_str());
        SHDeleteEmptyKeyW(HKEY_CURRENT_USER, kWinE);
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return ok;
}

// 「在資料夾中顯示」（瀏覽器下載、VS Code 的 Reveal…）走的是 SHOpenFolderAndSelectItems，不看上面的預設開啟方式，
// 一定會開檔案總管。所以改成監看：檔案總管新開一個一般資料夾的視窗，就讀出位置與選取的檔案，關掉它，在 fm 開。
// 不接管：fm 啟動前就在的視窗、已經有好幾個分頁的視窗（使用者自己在用的）、虛擬資料夾、壓縮檔、Ctrl+E 剛開的。

// 檔案總管每開一個視窗或分頁就通知一次；真正的判斷在 ScanExplorer。
// 是誰叫 Windows 開這個資料夾的（父行程的執行檔名稱）。
std::wstring ParentExe() {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return L"";
    std::unordered_map<DWORD, std::pair<DWORD, std::wstring>> procs;
    PROCESSENTRY32W e{sizeof(e)};
    for (BOOL ok = Process32FirstW(s, &e); ok; ok = Process32NextW(s, &e)) procs[e.th32ProcessID] = {e.th32ParentProcessID, e.szExeFile};
    CloseHandle(s);
    auto me = procs.find(GetCurrentProcessId());
    if (me == procs.end()) return L"";
    auto p = procs.find(me->second.first);
    return p == procs.end() ? L"" : p->second.second;
}

// 「在資料夾中顯示」（SHOpenFolderAndSelectItems）看到資料夾的預設開啟方式不是檔案總管，就只把資料夾交過來，
// 不說要選哪個檔案。最常見的是瀏覽器下載完按的，那個檔案通常就是資料夾裡最新的：兩分鐘內出現或修改過的就停在它上面。
std::wstring RecentItem(const std::wstring& dir) {
    std::wstring pat = Trim(dir);
    if (pat.back() != L'\\') pat += L'\\';
    pat += L'*';
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return L"";
    auto u64 = [](const FILETIME& f) { return (ULONGLONG(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    ULONGLONG best = 0;
    std::wstring name;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        const ULONGLONG t = std::max(u64(fd.ftLastWriteTime), u64(fd.ftCreationTime));  // 複製來的檔案保留舊的修改時間，建立時間才是新的
        if (t > best) best = t, name = fd.cFileName;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return best && u64(now) - best < 120ull * 10000000 ? name : L"";
}

struct ShellWinSink : IDispatch {
    ULONG refs = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** p) override {
        if (r == IID_IUnknown || r == IID_IDispatch || r == DIID_DShellWindowsEvents) {
            *p = this;
            AddRef();
            return S_OK;
        }
        *p = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs;
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* n) override { return *n = 0, S_OK; }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID id, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) override {
        if (id == DISPID_WINDOWREGISTERED) PostMessageW(g.wnd, WM_APP_SHELLWIN, 0, 0);
        return S_OK;
    }
};

struct ExplorerWin {
    HWND top;
    ComPtr<IDispatch> disp;
};

// 目前所有檔案總管分頁；同一個視窗的分頁 top 相同。
std::vector<ExplorerWin> ExplorerWindows(bool& ok) {
    std::vector<ExplorerWin> out;
    long n = 0;
    ok = g.shellWins && SUCCEEDED(g.shellWins->get_Count(&n));
    for (long i = 0; ok && i < n; ++i) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_I4;
        v.lVal = i;
        ComPtr<IDispatch> disp;
        ComPtr<IWebBrowser2> wb;
        if (g.shellWins->Item(v, &disp) != S_OK || !disp || FAILED(disp.As(&wb))) continue;
        SHANDLE_PTR hp = 0;
        wb->get_HWND(&hp);
        if (hp) out.push_back({(HWND)hp, disp});
    }
    return out;
}

// 檔案總管分頁目前的位置。-1：還沒載入好；0：不是一般資料夾（本機、資源回收筒、壓縮檔…）；1：path 是資料夾。
int ExplorerPath(IDispatch* disp, std::wstring& path, ComPtr<IFolderView>& fv) {
    ComPtr<IServiceProvider> sp;
    ComPtr<IShellBrowser> sb;
    ComPtr<IShellView> sv;
    ComPtr<IPersistFolder2> pf;
    if (FAILED(disp->QueryInterface(IID_PPV_ARGS(&sp))) || FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&sb))) ||
        FAILED(sb->QueryActiveShellView(&sv)) || FAILED(sv.As(&fv)) || FAILED(fv->GetFolder(IID_PPV_ARGS(&pf))))
        return -1;
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (FAILED(pf->GetCurFolder(&pidl)) || !pidl) return -1;
    wchar_t buf[MAX_PATH * 2];
    const bool fs = SHGetPathFromIDListEx(pidl, buf, _countof(buf), GPFIDL_DEFAULT);
    CoTaskMemFree(pidl);
    if (!fs || !PathIsDirectoryW(buf)) return 0;
    path = buf;
    return 1;
}

std::vector<std::wstring> ExplorerSelection(IFolderView* fv) {
    std::vector<std::wstring> names;
    ComPtr<IShellItemArray> arr;
    DWORD n = 0;
    if (FAILED(fv->Items(SVGIO_SELECTION, IID_PPV_ARGS(&arr))) || FAILED(arr->GetCount(&n))) return names;
    for (DWORD i = 0; i < n && i < 1000; ++i) {
        ComPtr<IShellItem> it;
        PWSTR p = nullptr;
        if (SUCCEEDED(arr->GetItemAt(i, &it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
            names.push_back(NameOf(p));
            CoTaskMemFree(p);
        }
    }
    return names;
}

// 從背景程式把視窗叫到最前面：Windows 只讓前景程式這麼做，所以暫時把輸入佇列接到前景視窗上。
void ForceForeground() {
    HWND fg = GetForegroundWindow();
    if (fg == g.wnd) return;
    const DWORD ft = fg ? GetWindowThreadProcessId(fg, nullptr) : 0, me = GetCurrentThreadId();
    if (ft && ft != me) AttachThreadInput(me, ft, TRUE);
    BringWindowToTop(g.wnd);
    SetForegroundWindow(g.wnd);
    SetFocus(g.edit);
    if (ft && ft != me) AttachThreadInput(me, ft, FALSE);
}

void OpenCaught(const std::wstring& dir, const std::vector<std::wstring>& names) {
    const std::wstring d = Trim(dir);
    OpenTab(d, names.empty() ? L"" : names[0]);
    if (!names.empty()) {
        std::unordered_set<std::wstring> want;
        for (const auto& n : names) want.insert(Lower(n));
        ListView_SetItemState(g.list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
        int first = -1;
        for (int i = 0; i < (int)g.items.size(); ++i) {
            if (!want.count(Lower(g.items[i].name))) continue;
            if (first < 0) first = i;
            ListView_SetItemState(g.list, i, LVIS_SELECTED | (i == first ? LVIS_FOCUSED : 0), LVIS_SELECTED | LVIS_FOCUSED);
        }
        if (first >= 0) ListView_EnsureVisible(g.list, first, FALSE);
    }
    ShowMain();
    ForceForeground();
    Logf(L"intercept\t" + d + L"\t" + std::to_wstring(names.size()) + L" selected");
}

bool CanCatchExplorer() {
    return g.intercept && PathFileExistsW(g.exePath.c_str()) && GetTickCount64() >= g.explorerAllowUntil && (g.demo || !FindWindowW(kClassDemo, nullptr));
}

// 建立時先透明化，預先建立的視窗則在 SHOW 補做。保留焦點與選取動作。
void CALLBACK ExplorerEvent(HWINEVENTHOOK, DWORD event, HWND top, LONG object, LONG child, DWORD, DWORD) {
    if (!top || object != OBJID_WINDOW || child) return;
    if (event == EVENT_OBJECT_DESTROY) {
        g.transparentUntil.erase(top);
        g.knownExplorer.erase(top);
        return;
    }
    if (GetAncestor(top, GA_ROOT) != top) return;
    wchar_t cls[64]{};
    if (!GetClassNameW(top, cls, _countof(cls)) || wcscmp(cls, L"CabinetWClass") ||
        g.knownExplorer.count(top) || g.transparentUntil.count(top) || !CanCatchExplorer()) return;
    const LONG_PTR style = GetWindowLongPtrW(top, GWL_EXSTYLE);
    if (style & WS_EX_LAYERED) return;
    SetLastError(0);
    if (!SetWindowLongPtrW(top, GWL_EXSTYLE, style | WS_EX_LAYERED) && GetLastError()) return;
    if (!SetLayeredWindowAttributes(top, 0, 0, LWA_ALPHA)) {
        SetWindowLongPtrW(top, GWL_EXSTYLE, style);
        return;
    }
    g.transparentUntil[top] = GetTickCount64() + 5000;
    SetTimer(g.wnd, T_SHELL, 100, nullptr);
}

void RestoreExplorer(HWND top) {
    if (!g.transparentUntil.erase(top) || !IsWindow(top)) return;
    SetLayeredWindowAttributes(top, 0, 255, LWA_ALPHA);
    SetWindowLongPtrW(top, GWL_EXSTYLE, GetWindowLongPtrW(top, GWL_EXSTYLE) & ~WS_EX_LAYERED);
}

void DropExplorerWatch() {
    if (g.explorerEvents) UnhookWinEvent(g.explorerEvents);
    g.explorerEvents = nullptr;
    while (!g.transparentUntil.empty()) RestoreExplorer(g.transparentUntil.begin()->first);
    if (g.shellCP && g.shellCookie) g.shellCP->Unadvise(g.shellCookie);
    g.shellCP.Reset();
    g.shellWins.Reset();
    g.shellCookie = 0;
    g.catching.clear();
    KillTimer(g.wnd, T_SHELL);
}

// 開始監看。現有的視窗都是使用者自己開的，記下來不動。Explorer 重新啟動後連線會斷，由 T_UPDATE 再呼叫一次。
void WatchExplorer() {
    if (!demoSuffix.empty() || g.shellWins) return;
    ComPtr<IShellWindows> sw;
    ComPtr<IConnectionPointContainer> cpc;
    ComPtr<IConnectionPoint> cp;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&sw))) || FAILED(sw.As(&cpc)) ||
        FAILED(cpc->FindConnectionPoint(DIID_DShellWindowsEvents, &cp)))
        return;
    auto* sink = new ShellWinSink;
    DWORD cookie = 0;
    const HRESULT hr = cp->Advise(sink, &cookie);
    sink->Release();
    if (FAILED(hr)) return;
    g.shellWins = sw;
    g.shellCP = cp;
    g.shellCookie = cookie;
    g.knownExplorer.clear();
    bool ok;
    for (const auto& w : ExplorerWindows(ok)) g.knownExplorer.insert(w.top);
    g.explorerEvents = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_SHOW, nullptr, ExplorerEvent,
                                       0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
}

HWND settings = nullptr;
bool settingsError = false;

void SyncShell() {
    bool enabled = !g.demo && ShellEnabled();
    if (enabled == g.intercept) return;
    g.intercept = enabled;
    if (enabled) WatchExplorer();
    else DropExplorerWatch();
}

LRESULT CALLBACK SettingsProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    RECT row{S(14), S(46), S(416), S(102)}, close{S(383), S(6), S(421), S(41)};
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            SetBkMode(dc, TRANSPARENT);
            SelectObject(dc, GetStockObject(DC_BRUSH));
            SelectObject(dc, GetStockObject(DC_PEN));
            RECT rc;
            GetClientRect(h, &rc);
            Fill(dc, rc, cEdit);
            Outline(dc, rc, cSelHi, S(10));
            SelectObject(dc, g.fUi);
            Text(dc, L"設定", {S(20), 0, S(350), S(46)}, cText);
            Glyph(dc, 0xE711, L"×", close, cText, g.fIconSm);
            Fill(dc, row, cSide, S(12));
            SelectObject(dc, g.fUi);
            Text(dc, L"設為預設檔案管理器", {S(28), S(46), S(300), S(102)}, cText);
            const bool on = g.intercept;
            SelectObject(dc, g.fSmall);
            Text(dc, on ? L"開啟" : L"關閉", {S(310), S(46), S(351), S(102)}, cText, DT_CENTER);
            Fill(dc, {S(359), S(62), S(402), S(86)}, on ? cAccent : cFaint, S(24));
            int x = on ? 381 : 363;
            Fill(dc, {S(x), S(66), S(x+16), S(82)}, on ? cSide : cText, S(16));
            if (settingsError || g.demo)
                Text(dc, g.demo ? L"試用模式不會變更 Windows 設定。" : L"切換失敗，請檢查 Windows 的預設程式設定。",
                     {S(20), S(102), S(415), S(142)}, settingsError ? cAccent : cText);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_KILLFOCUS:
            ShowWindow(h, SW_HIDE);
            return 0;
        case WM_KEYDOWN:
        case WM_LBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            bool key = msg == WM_KEYDOWN;
            if (key ? w == VK_ESCAPE : PtInRect(&close, pt)) SetFocus(g.edit);
            else if (!g.demo && (key ? (w == VK_SPACE || w == VK_RETURN) && !(l & (1LL<<30)) : PtInRect(&row, pt))) {
                settingsError = !RegisterShell(!g.intercept);
                int height = S(settingsError ? 142 : 116);
                SetWindowPos(h, HWND_TOP, GetLay().side + S(8), GetLay().status.bottom - height - S(10),
                             S(430), height, SWP_NOACTIVATE);
                SyncShell();
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        }
    }
    return DefWindowProcW(h, msg, w, l);
}

void ToggleSettings() {
    if (settings && IsWindowVisible(settings)) {
        SetFocus(g.edit);
        return;
    }
    if (!settings) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = SettingsProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"FolderFmSettings";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        settings = CreateWindowExW(0, wc.lpszClassName, L"設定", WS_CHILD | WS_CLIPSIBLINGS,
                                   0, 0, 0, 0, g.wnd, nullptr, wc.hInstance, nullptr);
        if (!settings) return;
    }
    settingsError = false;
    SyncShell();
    auto layout = GetLay();
    int height = S(g.demo ? 142 : 116);
    SetWindowPos(settings, HWND_TOP, layout.side + S(8), layout.status.bottom - height - S(10),
                 S(430), height, SWP_SHOWWINDOW);
    SetFocus(settings);
    InvalidateRect(settings, nullptr, FALSE);
}

void ScanExplorer() {
    bool ok;
    const auto wins = ExplorerWindows(ok);
    if (!ok) return DropExplorerWatch();
    const ULONGLONG now = GetTickCount64();
    std::unordered_map<HWND, int> tabCount;
    for (const auto& w : wins) ++tabCount[w.top];
    const bool enabled = CanCatchExplorer();
    const auto leaveInExplorer = [](HWND top) {
        g.knownExplorer.insert(top);
        g.catching.erase(top);
        RestoreExplorer(top);
    };
    for (const auto& [top, disp] : wins) {
        if (g.knownExplorer.count(top)) continue;
        if (!enabled || tabCount[top] > 1) {
            leaveInExplorer(top);
            continue;
        }
        auto& pending = g.catching.try_emplace(top, App::Catch{now, 0}).first->second;
        std::wstring path;
        ComPtr<IFolderView> fv;
        const int st = ExplorerPath(disp.Get(), path, fv);
        if (st < 0 && now - pending.seen < 4000) continue;  // 還在載入
        if (st <= 0) {
            leaveInExplorer(top);
            continue;
        }
        if (!pending.pathAt) pending.pathAt = now;
        // 「在資料夾中顯示」會在資料夾載入後才選取檔案；等到有選取，或等一下確定沒有
        std::vector<std::wstring> names = ExplorerSelection(fv.Get());
        if (names.empty() && now - pending.pathAt < 700) continue;
        g.knownExplorer.insert(top);
        g.catching.erase(top);
        OpenCaught(path, names);
        if (!PostMessageW(top, WM_CLOSE, 0, 0)) RestoreExplorer(top);
    }
    std::erase_if(g.knownExplorer, [](HWND top) { return !IsWindow(top); });
    // 未註冊、載入逾時或關閉失敗都不能留下透明視窗。
    std::erase_if(g.catching, [now](const auto& entry) { return !IsWindow(entry.first) || now - entry.second.seen >= 5000; });
    for (auto it = g.transparentUntil.begin(); it != g.transparentUntil.end();) {
        const auto [top, deadline] = *it++;
        if (!enabled || !IsWindow(top) || now >= deadline) RestoreExplorer(top);
    }
    if (g.transparentUntil.empty() && g.catching.empty() && now > g.scanUntil) KillTimer(g.wnd, T_SHELL);
}

// 由目的資料夾的 Shell 處理跨磁碟、修飾鍵、同名衝突與取消。
class FolderDrop final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IDropTarget> {
    HWND window;
    bool sidebar;
    ComPtr<IDataObject> data;
    ComPtr<IDropTarget> target;
    std::wstring path;

    std::vector<std::wstring> sources;

    bool InsideSource(const std::wstring& dest) const {
        for (const auto& src : sources) {
            size_t n = src.size();
            if (dest.size() >= n && (dest.size() == n || dest[n] == L'\\' || src.back() == L'\\') &&
                CompareStringOrdinal(src.data(), (int)n, dest.data(), (int)n, TRUE) == CSTR_EQUAL)
                return true;
        }
        return false;
    }

    void Highlight(int i) {
        if (sidebar) {
            if (g.dropPin != i) {
                g.dropPin = i;
                InvalidateRect(window, nullptr, FALSE);
            }
            return;
        }
        if (i == g.dropFolder) return;
        int old = g.dropFolder;
        g.dropFolder = i;
        // 系統重畫的範圍可能只含圖示和文字，拖入、離開都要更新完整圓角框。
        for (int item : {old, i}) {
            if (item < 0) continue;
            RECT icon{};
            if (window == g.listGrid && ListView_GetItemRect(window, item, &icon, LVIR_ICON)) {
                RECT card = GridCard(icon);
                InvalidateRect(window, &card, FALSE);
            } else {
                ListView_RedrawItems(window, item, item);
            }
        }
    }

    int FolderAt(POINTL pt) const {
        LVHITTESTINFO hit{};
        hit.pt = {pt.x, pt.y};
        ScreenToClient(window, &hit.pt);
        if (sidebar) {
            int zi = ZoneAt(hit.pt);
            if (zi < 0) return -1;
            const Zone& z = g.zones[zi];
            int i = z.n - 1;
            return z.kind == Z_NAV && i >= 0 && i < (int)g.pins.size() &&
                   !g.pins[i].drive && g.pins[i].path == z.arg ? i : -1;
        }
        int i = ListView_HitTest(window, &hit);
        if (window != g.list || i < 0 || i >= (int)g.items.size() ||
            !g.items[i].dir || g.items[i].missing) return -1;
        RECT r{};
        if ((GetWindowLongPtrW(window, GWL_STYLE) & LVS_TYPEMASK) == LVS_REPORT) {
            if (!ListView_GetItemRect(window, i, &r, LVIR_BOUNDS)) return -1;
            HDC dc = GetDC(window);
            r.right = RowDropRight(dc, r, g.items[i]);
            ReleaseDC(window, dc);
            r.left += S(4);
        } else {
            if (!ListView_GetItemRect(window, i, &r, LVIR_ICON)) return -1;
            int center = (r.left + r.right) / 2;
            SIZE ts = ThumbSize();
            r.left = center - ts.cx / 2;
            r.right = center + ts.cx / 2;
            r.top += S(4);
            r.bottom = r.top + ts.cy + S(28);
            if (hit.pt.y >= r.top + ts.cy) {
                HDC dc = GetDC(window);
                auto old = SelectObject(dc, g.fSmall);
                int half = std::min((int)ts.cx / 2 + S(4), TextW(dc, g.items[i].name) / 2) + S(4);
                if (old) SelectObject(dc, old);
                ReleaseDC(window, dc);
                r.left = center - half;
                r.right = center + half;
            }
        }
        return PtInRect(&r, hit.pt) ? i : -1;
    }

    const std::wstring& FolderPath(int i) const {
        return sidebar ? g.pins[i].path : g.items[i].path;
    }

public:
    explicit FolderDrop(HWND h, bool pins = false) : window(h), sidebar(pins) {}

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* obj, DWORD keys, POINTL pt, DWORD* effect) override {
        data = obj;
        sources.clear();
        FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM medium{};
        if (obj && SUCCEEDED(obj->GetData(&fmt, &medium))) {
            HDROP files = (HDROP)medium.hGlobal;
            UINT count = DragQueryFileW(files, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < count; ++i) {
                UINT n = DragQueryFileW(files, i, nullptr, 0);
                std::wstring src(n, 0);
                if (n && DragQueryFileW(files, i, src.data(), n + 1))
                    sources.push_back(Trim(std::move(src)));
            }
            ReleaseStgMedium(&medium);
        }
        return DragOver(keys, pt, effect);
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD keys, POINTL pt, DWORD* effect) override {
        int i = FolderAt(pt);
        HRESULT hr = E_FAIL;
        if (i < 0 || path != FolderPath(i)) {
            if (target) target->DragLeave();
            target.Reset();
            path.clear();
            if (i >= 0 && data && !InsideSource(FolderPath(i))) {
                path = FolderPath(i);
                ComPtr<IShellItem> dest;
                if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&dest))) &&
                    SUCCEEDED(dest->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(&target)))) {
                    hr = target->DragEnter(data.Get(), keys, pt, effect);
                    if (FAILED(hr)) target.Reset();
                }
            }
        } else if (target) {
            hr = target->DragOver(keys, pt, effect);
        }
        if (FAILED(hr)) *effect = DROPEFFECT_NONE;
        Highlight((*effect & (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK)) ? i : -1);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        Highlight(-1);
        if (target) target->DragLeave();
        target.Reset();
        data.Reset();
        sources.clear();
        path.clear();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* obj, DWORD keys, POINTL pt, DWORD* effect) override {
        int i = FolderAt(pt);
        if (!target || i < 0 || i != (sidebar ? g.dropPin : g.dropFolder) || path != FolderPath(i)) {
            *effect = DROPEFFECT_NONE;
            return DragLeave();
        }
        auto dest = std::move(target);
        DragLeave();
        HRESULT hr = dest->Drop(obj, keys, pt, effect);
        if (SUCCEEDED(hr) && *effect && g.wnd) SetTimer(g.wnd, T_RELOAD, 200, nullptr);
        return hr;
    }
};

// 清單檢視：一列一個項目，整列自己畫（WM_DRAWITEM）。
// 縮圖檢視：格狀排列，每格自己畫（NM_CUSTOMDRAW）。兩者共用同一份 g.items。
HWND MakeList(HWND parent, HINSTANCE inst, bool grid) {
    const DWORD style = WS_CHILD | LVS_OWNERDATA | LVS_EDITLABELS | LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS |
                        (grid ? LVS_ICON | LVS_AUTOARRANGE : WS_VISIBLE | LVS_REPORT | LVS_OWNERDRAWFIXED | LVS_NOCOLUMNHEADER);
    HWND lv = CreateWindowExW(0, WC_LISTVIEWW, L"", style | WS_CLIPSIBLINGS, 0, 0, 10, 10, parent, nullptr, inst, nullptr);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_DOUBLEBUFFER | (grid ? 0 : LVS_EX_FULLROWSELECT));
    SetWindowTheme(lv, L"DarkMode_Explorer", nullptr);
    ListView_SetBkColor(lv, cBg);
    ListView_SetTextBkColor(lv, cBg);
    ListView_SetTextColor(lv, cDim);
    SendMessageW(lv, WM_SETFONT, (WPARAM)g.fUi, FALSE);
    if (grid) {
        const SIZE ts = ThumbSize();
        // 這個影像清單是空的，只用來告訴控制項每一格圖片區的大小；實際內容由 DrawCell 畫。
        g.thumbIml = ImageList_Create(ts.cx, ts.cy, ILC_COLOR32, 0, 0);
        ListView_SetImageList(lv, g.thumbIml, LVSIL_NORMAL);
        ListView_SetIconSpacing(lv, ts.cx + S(28), ts.cy + S(46));
    } else {
        LVCOLUMNW col{};
        col.mask = LVCF_WIDTH;
        col.cx = 400;
        ListView_InsertColumn(lv, 0, &col);
    }
    SetWindowSubclass(lv, ListProc, 1, 0);
    auto drop = Microsoft::WRL::Make<FolderDrop>(lv);
    if (!drop || FAILED(RegisterDragDrop(lv, drop.Get()))) g.note = L"無法啟用資料夾拖放";
    return lv;
}

LRESULT OnListNotify(NMHDR* nh) {
    switch (nh->code) {
        case LVN_GETDISPINFOW: {
            auto* di = (NMLVDISPINFOW*)nh;
            if (!(di->item.mask & LVIF_TEXT) || di->item.iItem < 0 || di->item.iItem >= (int)g.items.size()) return 0;
            if (nh->hwndFrom == g.listGrid && g_gridPaint.painting && di->item.cchTextMax > 1) {
                // 縮圖重畫途中，控制項每一格都要拿名稱去量標籤的大小，可是字是我們自己畫的，它量出來的用不到；
                // 中文名稱量一次要經過字型替換，幾十格加起來比畫還久。重畫期間給它一個固定的短字就好
                // （一樣是一行高，哪些格子該畫的判斷不變）。其他時候（點選、改名、提示）照常給真正的名稱。
                di->item.pszText[0] = L'x';
                di->item.pszText[1] = 0;
                return 0;
            }
            wcsncpy_s(di->item.pszText, di->item.cchTextMax, g.items[di->item.iItem].name.c_str(), _TRUNCATE);
            return 0;
        }
        case LVN_ITEMACTIVATE:
            Activate(((NMITEMACTIVATE*)nh)->iItem);
            return 0;
        case NM_CLICK: case NM_DBLCLK:
            if (!g.renaming) SetFocus(g.edit);
            return 0;
        case NM_RCLICK: {
            POINT pt;
            GetCursorPos(&pt);
            ShowMenu(pt, ((NMITEMACTIVATE*)nh)->iItem < 0);
            if (!g.renaming) SetFocus(g.edit);
            return 0;
        }
        case LVN_BEGINDRAG: {
            if (auto obj = DataObjectFor(SelectedPaths())) {
                DWORD effect = 0;
                SHDoDragDrop(g.wnd, obj.Get(), nullptr, DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK, &effect);
                SetTimer(g.wnd, T_RELOAD, 200, nullptr);
            }
            SetFocus(g.edit);
            return 0;
        }
        case LVN_BEGINLABELEDITW: {
            const int i = ((NMLVDISPINFOW*)nh)->item.iItem;
            if (i < 0 || i >= (int)g.items.size() || g.items[i].missing) return TRUE;
            g.renaming = true;
            if (!g.items[i].dir) {  // 檔案只選主檔名，不選副檔名
                const size_t dot = g.items[i].name.rfind(L'.');
                if (dot != std::wstring::npos && dot > 0) PostMessageW(ListView_GetEditControl(g.list), EM_SETSEL, 0, (LPARAM)dot);
            }
            return FALSE;
        }
        case LVN_ENDLABELEDITW: {
            auto* di = (NMLVDISPINFOW*)nh;
            g.renaming = false;
            PostMessageW(g.wnd, WM_APP_FOCUS, 0, 0);
            const int i = di->item.iItem;
            if (!di->item.pszText || !*di->item.pszText || i < 0 || i >= (int)g.items.size()) return FALSE;
            const std::wstring newName = di->item.pszText;
            if (newName == g.items[i].name) return FALSE;
            if (!OpRename(g.items[i].path, newName)) return FALSE;
            if (g.searching()) {  // 索引要等下次更新，先直接改畫面上這一筆
                g.items[i].name = newName;
                g.items[i].path = ParentOf(g.items[i].path) + L"\\" + newName;
                g.items[i].icon = -1;
                InvalidateRect(g.list, nullptr, FALSE);
            } else {
                // 此刻輸入框還沒關閉，不能直接重讀；等它關掉後再重讀並選回改名後的項目。
                g.selectAfterReload = newName;
                SetTimer(g.wnd, T_RELOAD, 10, nullptr);
            }
            return FALSE;
        }
        case LVN_ITEMCHANGED: case LVN_ODSTATECHANGED: {
            const Lay L = GetLay();
            InvalidateRect(g.wnd, &L.status, FALSE);
            // 縮圖格的選取底色比控制項認定的項目範圍大，只重畫項目範圍會在旁邊留下舊的底色殘影
            if (g.grid) InvalidateRect(g.list, nullptr, FALSE);
            return 0;
        }
        case LVN_GETEMPTYMARKUP: {
            auto* em = (NMLVEMPTYMARKUP*)nh;
            em->dwFlags = EMF_CENTERED;
            wcscpy_s(em->szMarkup, g.searching() ? L"沒有符合的檔案或資料夾" : L"這個資料夾是空的");
            return TRUE;
        }
        case NM_CUSTOMDRAW: {  // 只有縮圖檢視走這裡；清單檢視由 WM_DRAWITEM 畫
            auto* cd = (NMLVCUSTOMDRAW*)nh;
            GridPaint& gp = g_gridPaint;
            // 不是真的在重畫（控制項只是在量大小）：不在重畫期間、正畫到一半，或是畫到「直接連著視窗的 DC」上。
            // 真的重畫一定是畫進記憶體裡的緩衝（我們給的那個，或控制項自己再疊一層的），量測用的則是向視窗借的 DC。
            if (!g.grid || !gp.painting || gp.inCell || (gp.realDc && cd->nmcd.hdc != gp.realDc && WindowFromDC(cd->nmcd.hdc)))
                return CDRF_DODEFAULT;
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                gp.inCell = true;
                DrawCell(cd->nmcd.hdc, (int)cd->nmcd.dwItemSpec);
                gp.inCell = false;
                return CDRF_SKIPDEFAULT;
            }
            return CDRF_DODEFAULT;
        }
        case LVN_ODFINDITEMW:
            return -1;
    }
    return 0;
}

int FrameThickness() {
    return GetSystemMetricsForDpi(SM_CYFRAME, g.dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, g.dpi);
}

void CaptionCommand(WPARAM hit) {
    const WPARAM cmd = hit == HTMINBUTTON ? SC_MINIMIZE : hit == HTCLOSE ? SC_CLOSE : IsZoomed(g.wnd) ? SC_RESTORE : SC_MAXIMIZE;
    SendMessageW(g.wnd, WM_SYSCOMMAND, cmd, 0);
}

// 滑鼠離開工作區或標題列：離開事件與進入另一區的移動事件先後不一定，所以以游標實際位置為準。
// 滑鼠移到 pt（{-1,-1} 表示不在視窗上）。所在的按鈕變了才重畫，而且只重畫前後兩個按鈕。
// 滑鼠停在名字顯示不全的分頁上：在分頁下方顯示完整路徑；zi < 0 或其他區域就收起來。
void TabTip(int zi) {
    TOOLINFOW ti{sizeof(ti)};
    ti.hwnd = g.wnd;
    ti.uId = 1;
    if (zi < 0 || g.zones[zi].kind != Z_TAB || g.zones[zi].arg.empty() || g.dragging) {
        SendMessageW(g.tip, TTM_TRACKACTIVATE, FALSE, (LPARAM)&ti);
        return;
    }
    ti.lpszText = g.zones[zi].arg.data();
    SendMessageW(g.tip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);
    POINT p{g.zones[zi].rc.left, g.zones[zi].rc.bottom + S(4)};
    ClientToScreen(g.wnd, &p);
    SendMessageW(g.tip, TTM_TRACKPOSITION, 0, MAKELPARAM(p.x, p.y));
    SendMessageW(g.tip, TTM_TRACKACTIVATE, TRUE, (LPARAM)&ti);
}

// 「»」按鈕：只列出沒顯示在分頁列上的分頁（數量與 » 旁的數字一致），選了就切過去
void TabMenu(const RECT& at) {
    const TabStrip st = GetStrip(GetLay());
    HMENU menu = CreatePopupMenu();
    for (int i = 0; i < (int)g.tabs.size(); ++i) {
        if (i >= st.first && i < st.first + st.count) continue;
        const std::wstring& d = g.tabs[i].dir;
        std::wstring label = NameOf(d);
        for (size_t k = label.find(L'&'); k != std::wstring::npos; k = label.find(L'&', k + 2)) label.insert(k, 1, L'&');
        AppendMenuW(menu, MF_STRING, i + 1, label.c_str());
    }
    POINT p{at.left, at.bottom};
    ClientToScreen(g.wnd, &p);
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, g.wnd, nullptr);
    DestroyMenu(menu);
    if (cmd > 0) SwitchTab((int)cmd - 1);
}

void SetMouse(POINT pt) {
    const int before = ZoneAt(g.mouse), after = ZoneAt(pt);
    g.mouse = pt;
    if (before == after) return;
    TabTip(after);
    if (before >= 0) InvalidateRect(g.wnd, &g.zones[before].rc, FALSE);
    if (after >= 0) InvalidateRect(g.wnd, &g.zones[after].rc, FALSE);
}

// 標題列按鈕的 zone 回傳系統按鈕代碼（Windows 11 滑到最大化鈕上才會出現貼齊版面），其他 zone 是一般工作區。
LRESULT CaptionHit(int kind) {
    return kind == Z_MIN ? HTMINBUTTON : kind == Z_MAX ? HTMAXBUTTON : kind == Z_CLOSE ? HTCLOSE : HTCLIENT;
}
bool IsCaptionHit(WPARAM hit) { return hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE; }

void MouseLeft() {
    POINT cur;
    GetCursorPos(&cur);
    POINT pt = cur;
    ScreenToClient(g.wnd, &pt);
    RECT rc;
    GetClientRect(g.wnd, &rc);
    SetMouse(PtInRect(&rc, pt) && WindowFromPoint(cur) == g.wnd ? pt : POINT{-1, -1});
}

LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    static const UINT kTaskbarCreated = RegisterWindowMessageW(L"TaskbarButtonCreated");
    if (m == kTaskbarCreated && g.demo) {  // 測試版：工作列圖示疊一個警告小圖示
        ComPtr<ITaskbarList3> tb;
        SHSTOCKICONINFO si{sizeof(si)};
        if (SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&tb))) && SUCCEEDED(tb->HrInit()) &&
            SUCCEEDED(SHGetStockIconInfo(SIID_WARNING, SHGSI_ICON | SHGSI_SMALLICON, &si))) {
            tb->SetOverlayIcon(h, si.hIcon, L"測試版");
            DestroyIcon(si.hIcon);
        }
        return 0;
    }
    switch (m) {
        case WM_CREATE: {
            g.wnd = h;
            g.dpi = GetDpiForWindow(h);
            MakeFonts();
            g.brEdit = CreateSolidBrush(cEdit);
            const HINSTANCE inst = ((CREATESTRUCTW*)l)->hInstance;
            g.edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 10, 10, h, nullptr, inst, nullptr);
            SendMessageW(g.edit, WM_SETFONT, (WPARAM)g.fEdit, FALSE);
            SendMessageW(g.edit, EM_SETCUEBANNER, TRUE, (LPARAM)L"搜尋");
            SetWindowSubclass(g.edit, EditProc, 1, 0);
            g.pathEdit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, h, nullptr, inst, nullptr);
            SendMessageW(g.pathEdit, WM_SETFONT, (WPARAM)g.fUi, FALSE);
            SetWindowSubclass(g.pathEdit, PathEditProc, 1, 0);
            g.tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0, h,
                                    nullptr, inst, nullptr);
            TOOLINFOW ti{sizeof(ti)};
            ti.uFlags = TTF_TRACK | TTF_ABSOLUTE;
            ti.hwnd = h;
            ti.uId = 1;
            ti.lpszText = (LPWSTR)L"";
            SendMessageW(g.tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
            g.listRows = MakeList(h, inst, false);
            g.listGrid = MakeList(h, inst, true);
            g.list = g.listRows;
            auto pinsDrop = Microsoft::WRL::Make<FolderDrop>(h, true);
            if (!pinsDrop || FAILED(RegisterDragDrop(h, pinsDrop.Get()))) g.note = L"無法啟用釘選資料夾拖放";
            SHFILEINFOW sfi{};
            g.sysIml = (HIMAGELIST)SHGetFileInfoW(L"folder", FILE_ATTRIBUTE_DIRECTORY, &sfi, sizeof(sfi),
                                                  SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
            if (g.sysIml) ImageList_GetIconSize(g.sysIml, &g.iconW, &g.iconH);
            g.iconDir = g.iconCache[L"<dir>"] = sfi.iIcon;
            SHGetFileInfoW(L"x", FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
            g.iconFile = g.iconCache[L""] = sfi.iIcon;
            const BOOL dark = TRUE;
            DwmSetWindowAttribute(h, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
            if (g.demo) DwmSetWindowAttribute(h, 34 /*DWMWA_BORDER_COLOR*/, &cDemo, sizeof(cDemo));
            return 0;
        }
        case WM_MEASUREITEM: {
            auto* mi = (MEASUREITEMSTRUCT*)l;
            if (mi->CtlType == ODT_LISTVIEW) {
                mi->itemHeight = S(30);
                return TRUE;
            }
            break;
        }
        case WM_DRAWITEM:
            if (((DRAWITEMSTRUCT*)l)->CtlType == ODT_LISTVIEW) {
                DrawRow((DRAWITEMSTRUCT*)l);
                return TRUE;
            }
            break;
        case WM_NOTIFY:
            if (((NMHDR*)l)->hwndFrom == g.list) return OnListNotify((NMHDR*)l);
            break;
        case WM_COMMAND:
            if ((HWND)l == g.edit && HIWORD(w) == EN_CHANGE) {
                if (!g.quiet) UpdateView();
            } else if (LOWORD(w) == IDM_SHOW) ShowMain();
            else if (LOWORD(w) == IDM_REINDEX) StartCrawl(false);
            else if (LOWORD(w) == IDM_EXIT) {
                if (!activeDeletes) DestroyWindow(h);
                else {
                    exitAfterDeletes = true;
                    HideMain();
                }
            } else if (LOWORD(w) == IDM_SETTINGS) {
                ShowMain();
                ToggleSettings();
            }
            return 0;
        case WM_HOTKEY:
            if (!IsWindowEnabled(h)) return 0;  // 有對話框開著（確認刪除、系統的檔案操作）時不要切換
            if (IsWindowVisible(h) && GetForegroundWindow() == h) HideMain();
            else ShowMain();
            return 0;
        case WM_APP_DELETED: {
            std::unique_ptr<DeleteResult> result(reinterpret_cast<DeleteResult*>(l));
            FinishDelete(*result);
            return 0;
        }
        case WM_APP_TRAY:
            if (LOWORD(l) == WM_LBUTTONUP) {
                ShowMain();
            } else if (LOWORD(l) == WM_RBUTTONUP) {
                POINT pt;
                GetCursorPos(&pt);
                HMENU menu = CreatePopupMenu();
                AppendMenuW(menu, MF_STRING, IDM_SHOW, L"開啟 Folder");
                AppendMenuW(menu, MF_STRING, IDM_REINDEX, L"重新建立索引");
                AppendMenuW(menu, MF_STRING, IDM_SETTINGS, L"設定");
                AppendMenuW(menu, MF_STRING, IDM_EXIT, L"結束");
                SetForegroundWindow(h);
                TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
                DestroyMenu(menu);
            }
            return 0;
        case WM_APP_FOCUS:
            if (!g.renaming && GetForegroundWindow() == h) SetFocus(g.edit);
            return 0;
        case WM_APP_ICONS:
            ResolveIcons();
            return 0;
        case WM_APP_THUMB: {
            auto* done = (ThumbDone*)l;
            if (done->iconEpoch) OnPathImage(done);
            else OnThumbDone(done);
            return 0;
        }
        case WM_APP_SHELLWIN:  // 新視窗剛註冊時多半還沒載入資料夾，接下來幾秒每 100 毫秒看一次
            g.scanUntil = GetTickCount64() + 4000;
            SetTimer(h, T_SHELL, 100, nullptr);
            ScanExplorer();
            return 0;
        case WM_APP_DISK: {
            auto* r = (std::vector<DiskSpace>*)l;
            for (const DiskSpace& d : *r)
                for (Pin& p : g.pins)
                    if (p.drive && p.path == d.path) p.total = d.total, p.free = d.free;
            delete r;
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_APP_LOCAL: {
            auto* r = (LocalScan*)l;
            if (r->gen == g.localGen && g.localSearch) {
                g.local = std::move(r->v);
                g.localReady = true;
                if (g.searching() && !g.renaming) UpdateView();
                else InvalidateRect(h, nullptr, FALSE);
            }
            delete r;
            return 0;
        }
        case WM_APP_INDEX: {
            auto* p = (std::shared_ptr<Index>*)l;
            g.ix = std::move(*p);
            delete p;
            g.frecDirty = true;
            g.boostDir.clear();
            g.favDirty = true;
            g.crawling = false;
            KillTimer(h, T_PROGRESS);
            if (g.searching() && !g.renaming) UpdateView();
            else InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_COPYDATA: {
            auto* cd = (COPYDATASTRUCT*)l;
            std::wstring s((const wchar_t*)cd->lpData, cd->cbData / sizeof(wchar_t));
            while (!s.empty() && !s.back()) s.pop_back();
            if (cd->dwData == CD_OPEN) {  // 「資料夾\n要停在上面的項目」，項目可省略
                const size_t nl = s.find(L'\n');
                const std::wstring dir = s.substr(0, nl), focus = nl == std::wstring::npos ? L"" : s.substr(nl + 1);
                if (!dir.empty()) OpenTab(dir, focus);
                else if (!focus.empty()) Reload(), SetItems(focus, false);  // 剛下載的檔案可能還沒被變動通知讀進來
                ShowMain();
            } else if (cd->dwData == CD_TEST_NAV) {
                Navigate(s);
            } else if (cd->dwData == CD_TEST_FILTER && s.rfind(L"^m ", 0) == 0) {  // 測試中鍵開背景分頁
                OpenTabBackground(s.substr(3));
            } else if (cd->dwData == CD_TEST_FILTER) {
                if (s.rfind(L"^f ", 0) == 0 || s.rfind(L"^l ", 0) == 0) {  // 測試 Ctrl+F／Ctrl+L 的搜尋範圍
                    SetSearchScope(s[1] == L'f');
                    s.erase(0, 3);
                }
                g.quiet = true;  // 不要讓 EN_CHANGE 先搜一次，效能測試才不會每個字搜兩次
                SetWindowTextW(g.edit, s.c_str());
                g.quiet = false;
                UpdateView();
                UpdateWindow(h);
                UpdateWindow(g.list);
            }
            return TRUE;
        }
        case WM_TIMER:
            if (w == T_PROGRESS) {
                const Lay L = GetLay();
                if (IsWindowVisible(h)) InvalidateRect(h, &L.status, FALSE);
            } else if (w == T_WARM) {
                KillTimer(h, T_WARM);
                WarmMenus();
            } else if (w == T_RECRAWL || w == T_INITIAL_CRAWL) {
                StartCrawl(true);
            } else if (w == T_RELOAD) {
                KillTimer(h, T_RELOAD);
                Reload();
            } else if (w == T_SAVE) {
                if (g.histDirty) SaveHistory();
            } else if (w == T_ICONS) {
                if (IsWindowVisible(h) && !IsIconic(h)) CheckFolderIcons();
            } else if (w == T_UPDATE) {
                if (g.intercept && !PathFileExistsW(g.exePath.c_str())) SyncShell();
                if (g.intercept && !g.shellWins) WatchExplorer();
                CheckUpdate();
            } else if (w == T_SHELL) {
                ScanExplorer();
            }
            return 0;
        case WM_LBUTTONDOWN: {
            const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            TabTip(-1);
            if (settings && IsWindowVisible(settings)) return SetFocus(g.edit), 0;
            if (const int zi = ZoneAt(pt); zi >= 0) {
                const Zone z = g.zones[zi];  // 複製一份：下面的動作會重畫、重建 g.zones
                if (z.kind == Z_SETTINGS) return ToggleSettings(), 0;
                if (z.kind == Z_PATHEDIT) return BeginPathEdit(), 0;
                if (z.kind == Z_NAV) {
                    if (GetKeyState(VK_CONTROL) < 0) OpenTab(z.arg);  // Ctrl+點：開到新分頁
                    else Navigate(z.arg);
                } else if (z.kind == Z_UP) GoUp();
                else if (z.kind == Z_BACK) GoHistory(-1);
                else if (z.kind == Z_FWD) GoHistory(1);
                else if (z.kind == Z_TAB) {  // 按下就切換；按住拖曳可以改變順序（見 WM_MOUSEMOVE）
                    SwitchTab(z.n);
                    g.dragTab = z.n;
                    g.dragX = pt.x;
                    g.dragging = false;
                    SetCapture(h);
                }
                else if (z.kind == Z_TABCLOSE) CloseTab(z.n);
                else if (z.kind == Z_TABNEW) NewTab(g.dir);
                else if (z.kind == Z_TABMORE) TabMenu(z.rc);
                else if (z.kind == Z_VIEW) SetViewPref(z.n);
                else if (z.kind == Z_TERM) OpenTerminal();
                else if (z.kind == Z_SORT) {
                    SortPref sp = PrefFor(g.dir);
                    if (sp.col == z.n) {
                        sp.desc = !sp.desc;
                    } else {  // 日期與大小預設由新到舊、由大到小
                        sp.col = z.n;
                        sp.desc = z.n != 0;
                    }
                    g.sortPrefs[Lower(g.dir)] = sp;
                    SaveSortPrefs();
                    Reload();
                }
            }
            SetFocus(g.edit);
            return 0;
        }
        case WM_LBUTTONUP:
            if (g.dragTab >= 0) ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            g.dragTab = -1;
            g.dragging = false;
            return 0;
        case WM_MOUSEMOVE: {
            if (!g.tracking) {
                TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
                g.tracking = TrackMouseEvent(&t) != FALSE;
            }
            const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            if (g.dragTab >= 0 && GetCapture() == h) {
                if (!g.dragging && std::abs(pt.x - g.dragX) > S(6)) g.dragging = true;
                if (g.dragging) {
                    const Lay L = GetLay();
                    const TabStrip st = GetStrip(L);
                    const int to = std::clamp(st.first + (int)(pt.x - L.tabs.left) / st.tw, st.first, st.first + st.count - 1);
                    if (to != g.dragTab) {
                        MoveTab(g.dragTab, to);
                        g.dragTab = to;
                        InvalidateRect(h, nullptr, FALSE);
                    }
                }
            }
            SetMouse(pt);
            return 0;
        }
        case WM_MOUSELEAVE:
            g.tracking = false;
            MouseLeft();
            return 0;
        case WM_NCCALCSIZE:
            if (w) {  // 拿掉系統標題列：保留左右下的邊框（可拉大小），頂端改由程式自己畫
                auto* p = (NCCALCSIZE_PARAMS*)l;
                const int top = p->rgrc[0].top;
                DefWindowProcW(h, m, w, l);
                p->rgrc[0].top = top + (IsZoomed(h) ? FrameThickness() : 0);  // 最大化時視窗會超出螢幕一個邊框寬
                return 0;
            }
            break;
        case WM_NCHITTEST: {
            const LRESULT hit = DefWindowProcW(h, m, w, l);
            if (hit != HTCLIENT) return hit;
            POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ScreenToClient(h, &pt);
            const int fr = FrameThickness();
            if (!IsZoomed(h) && pt.y < fr) {
                RECT rc;
                GetClientRect(h, &rc);
                return pt.x < 2 * fr ? HTTOPLEFT : pt.x >= rc.right - 2 * fr ? HTTOPRIGHT : HTTOP;
            }
            if (pt.y >= TitleH()) return HTCLIENT;
            const int zi = ZoneAt(pt);
            return zi < 0 ? HTCAPTION : CaptionHit(g.zones[zi].kind);
        }
        case WM_NCMOUSEMOVE: {
            if (!g.ncTracking) {
                TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE | TME_NONCLIENT, h, 0};
                g.ncTracking = TrackMouseEvent(&t) != FALSE;
            }
            POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ScreenToClient(h, &pt);
            SetMouse(pt);
            if (IsCaptionHit(w)) return 0;  // 交給系統會畫出舊式按鈕
            break;
        }
        case WM_NCMOUSELEAVE:
            g.ncTracking = false;
            MouseLeft();
            return 0;
        case WM_NCLBUTTONDOWN:
            if (IsCaptionHit(w)) {
                g.ncPressed = w;
                return 0;
            }
            break;
        case WM_NCLBUTTONUP: {
            const bool same = w == g.ncPressed;
            g.ncPressed = 0;
            if (!IsCaptionHit(w)) break;
            if (same) CaptionCommand(w);
            return 0;
        }
        case WM_XBUTTONUP:
            return OnXButton(w);
        case WM_RBUTTONUP: {  // 側欄釘選項目：上移、下移、取消釘選
            const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            const int zi = ZoneAt(pt);
            if (zi < 0 || g.zones[zi].kind != Z_NAV || g.zones[zi].n <= 0) break;
            const int i = g.zones[zi].n - 1;
            if (i >= (int)g.pins.size() || g.pins[i].drive) break;
            const bool first = i == 0, last = i + 1 >= (int)g.pins.size() || g.pins[i + 1].drive;
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING | (first ? MF_GRAYED : 0), 2, L"上移");
            AppendMenuW(menu, MF_STRING | (last ? MF_GRAYED : 0), 3, L"下移");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, 4, L"取消釘選");
            POINT sp = pt;
            ClientToScreen(h, &sp);
            const std::wstring path = g.pins[i].path;
            const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, sp.x, sp.y, h, nullptr);
            DestroyMenu(menu);
            if (cmd == 2) MovePin(i, -1);
            else if (cmd == 3) MovePin(i, 1);
            else if (cmd == 4) TogglePin(path);
            return 0;
        }
        case WM_MBUTTONUP: {  // 中鍵：側欄項目在背景開新分頁，分頁則關閉
            const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            for (const Zone z : g.zones) {
                if (!PtInRect(&z.rc, pt) || (z.kind != Z_NAV && z.kind != Z_TAB)) continue;
                if (z.kind == Z_NAV) OpenTabBackground(z.arg);
                else CloseTab(z.n);
                break;
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            // 清單不需要捲動時，會把滾輪訊息交還給父視窗（也就是這裡）；再轉回去就是無限遞迴、堆疊溢位。
            static bool forwarding = false;
            if (forwarding) return 0;
            forwarding = true;
            SendMessageW(g.list, m, w, l);
            forwarding = false;
            return 0;
        }
        case WM_INITMENUPOPUP: case WM_MENUCHAR:
            if (g.cm3) {
                LRESULT r = 0;
                if (SUCCEEDED(g.cm3->HandleMenuMsg2(m, w, l, &r))) return r;
            } else if (g.cm2 && SUCCEEDED(g.cm2->HandleMenuMsg(m, w, l))) {
                return 0;
            }
            break;
        case WM_CTLCOLOREDIT:
            SetTextColor((HDC)w, cText);
            SetBkColor((HDC)w, cEdit);
            return (LRESULT)g.brEdit;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            PaintMain(h);
            return 0;
        case WM_SIZE:
            if (settings && GetFocus() == settings) SetFocus(g.edit);
            DoLayout();  // 也會重畫，最大化／還原鈕的圖示跟著換
            // 拖曳邊框時 WM_SIZE 會連續來，等放開（WM_EXITSIZEMOVE）再存；最大化、還原則立刻存
            if ((w == SIZE_MAXIMIZED || w == SIZE_RESTORED) && !g.sizing && IsWindowVisible(h)) SaveWindow();
            return 0;
        case WM_ENTERSIZEMOVE:
            g.sizing = true;
            return 0;
        case WM_EXITSIZEMOVE:
            g.sizing = false;
            SaveWindow();
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mm = (MINMAXINFO*)l;
            mm->ptMinTrackSize = {S(760), S(440)};
            return 0;
        }
        case WM_DPICHANGED: {
            g.dpi = HIWORD(w);
            MakeFonts();
            ClearPathImages();  // 圖示尺寸跟著 DPI 變
            SendMessageW(g.edit, WM_SETFONT, (WPARAM)g.fEdit, TRUE);
            SendMessageW(g.pathEdit, WM_SETFONT, (WPARAM)g.fUi, TRUE);
            SendMessageW(g.listRows, WM_SETFONT, (WPARAM)g.fUi, TRUE);
            SendMessageW(g.listGrid, WM_SETFONT, (WPARAM)g.fUi, TRUE);
            const RECT* r = (const RECT*)l;
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_ACTIVATE:
            if (LOWORD(w) != WA_INACTIVE && !g.renaming) SetFocus(g.edit);
            return 0;
        case WM_CLOSE:
            if (g.demo) SendMessageW(h, WM_COMMAND, IDM_EXIT, 0);
            else HideMain();  // 關閉只是藏起來，下次叫出來才會是瞬間
            return 0;
        case WM_DESTROY:
            DropExplorerWatch();
            RevokeDragDrop(h);
            RevokeDragDrop(g.listRows);
            RevokeDragDrop(g.listGrid);
            if (!g.restarting) {  // 重啟時已經存過了，新版可能正在讀，不要再寫一次
                SaveWindow();
                if (g.histDirty) SaveHistory();
                SaveState();
                Tray(NIM_DELETE);
            }
            PostQuitMessage(0);
            return 0;
    }
    // 右鍵選單裡自繪的項目（例如「開啟檔案」「傳送到」的子選單）
    if ((m == WM_DRAWITEM || m == WM_MEASUREITEM) && (g.cm3 || g.cm2)) {
        LRESULT r = 0;
        if (g.cm3 && SUCCEEDED(g.cm3->HandleMenuMsg2(m, w, l, &r))) return r ? r : TRUE;
        if (g.cm2 && SUCCEEDED(g.cm2->HandleMenuMsg(m, w, l))) return TRUE;
    }
    return DefWindowProcW(h, m, w, l);
}

// 列舉和執行走相同的登記流程。只有執行時才呼叫案例本體。
struct SelfSuite {
    bool listing = false, all = true;
    std::string out, detail;

    template<class Body>
    void Run(const char* file, const char* name, Body body) {
        if (listing) {
            out += std::string(file) + "\t" + name + "\n";
            return;
        }
        detail.clear();
        const bool ok = body();
        out += std::string(ok ? "PASS  " : "FAIL  ") + name + detail + "\n";
        all &= ok;
    }
};

#define FJ_CASE(name, ...) suite.Run(FJ_SOURCE, name, [&]() -> bool __VA_ARGS__)
#define FJ_SOURCE "app/tests/0_tests/files.inc"
#include "../tests/0_tests/files.inc"
#undef FJ_SOURCE
#define FJ_SOURCE "app/tests/1_tests/shell.inc"
#include "../tests/1_tests/shell.inc"
#undef FJ_SOURCE
#define FJ_SOURCE "app/tests/1_tests/index.inc"
#include "../tests/1_tests/index.inc"
#undef FJ_SOURCE
#undef FJ_CASE

int SelfTest(const std::wstring& dir, const std::wstring& listFile) {
    SelfSuite suite;
    suite.listing = !listFile.empty();
    // 保留原有的獨立自測命令。排程由 main.py 依通過時間設定工作程序的環境。
    wchar_t group[8]{};
    if (!suite.listing && GetEnvironmentVariableW(L"FOLDER_FM_SELFTEST_GROUP", group, _countof(group)) >= _countof(group)) return 1;
    if (!*group || !wcscmp(group, L"0")) FileCases(suite, dir);
    if (!*group || !wcscmp(group, L"1")) {
        ShellCases(suite, dir);
        IndexCases(suite, dir);
        BackgroundDeleteCase(suite, dir);
    }
    if (suite.out.empty()) return 1;
    if (!suite.listing) suite.out += suite.all ? "ALL PASS\n" : "SOME FAILED\n";
    WriteAll(suite.listing ? listFile : dir + L"\\selftest.txt", suite.out);
    return suite.all ? 0 : 1;
}

bool ForwardRequest(HWND w, ULONG_PTR kind, const std::wstring& data) {
    COPYDATASTRUCT cd{kind, (DWORD)((data.size() + 1) * sizeof(wchar_t)), (PVOID)data.c_str()};
    if (kind == CD_OPEN) {
        DWORD pid = 0;
        if (!GetWindowThreadProcessId(w, &pid)) return false;
        AllowSetForegroundWindow(pid);
    }
    SetLastError(ERROR_SUCCESS);
    return SendMessageW(w, WM_COPYDATA, 0, (LPARAM)&cd) != 0;
}

// Hub 可能以系統管理員身分啟動 Folder。用同一帳號的一般權限執行，
// 否則 Windows 會擋住桌面程式送給單一實例的 WM_COPYDATA。
// 已是一般權限時繼續啟動；有分割權杖時不可退回高權限常駐。
enum class LaunchResult { Continue, Relaunched, Failed };
LaunchResult RelaunchAsStandardUser() {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return LaunchResult::Failed;
    TOKEN_ELEVATION_TYPE type{};
    TOKEN_LINKED_TOKEN linked{};
    DWORD bytes;
    const bool full = GetTokenInformation(token, TokenElevationType, &type, sizeof(type), &bytes)
                      && type == TokenElevationTypeFull;
    const bool ready = full && GetTokenInformation(token, TokenLinkedToken, &linked, sizeof(linked), &bytes);
    CloseHandle(token);
    if (!full) return LaunchResult::Continue;
    if (!ready) return LaunchResult::Failed;

    wchar_t exe[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, exe, _countof(exe));
    std::wstring command = GetCommandLineW();
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    const bool launched = length && length < _countof(exe) &&
        CreateProcessWithTokenW(linked.LinkedToken, 0, exe, command.data(), 0, nullptr, nullptr, &si, &pi);
    CloseHandle(linked.LinkedToken);
    if (!launched) return LaunchResult::Failed;
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return LaunchResult::Relaunched;
}

}  // namespace

int APIENTRY wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    bool background = false, install = false, uninstall = false, resume = false, regShell = false, unregShell = false, viaShell = false;
    std::wstring startDir, testNav, testFilter, selfTest, listFile;
    bool hasTestFilter = false;
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring a = argv[i];
            if (a == L"--background") background = true;
            else if (a == L"--demo") g.demo = true;
            else if (a == L"--install") install = true;
            else if (a == L"--uninstall") uninstall = true;
            else if (a == L"--resume") resume = true;
            else if (a == L"--shell") viaShell = true;  // 經由資料夾的預設開啟方式（RegisterShell）
            else if (a == L"--register-shell") regShell = true;
            else if (a == L"--unregister-shell") unregShell = true;
            else if (a == L"--list-selftests" && i + 1 < argc) listFile = argv[++i];
            else if (a == L"--selftest" && i + 1 < argc) selfTest = argv[++i];
            else if (a == L"--test-nav" && i + 1 < argc) testNav = argv[++i];
            else if (a == L"--test-filter" && i + 1 < argc) testFilter = argv[++i], hasTestFilter = true;
            else if (a.rfind(L"--", 0) != 0) startDir = a;
        }
        LocalFree(argv);
    }
    if (!listFile.empty()) return SelfTest({}, listFile);
    if (!g.demo && selfTest.empty() && !regShell && !unregShell && !uninstall) {
        const auto result = RelaunchAsStandardUser();
        if (result == LaunchResult::Relaunched) return 0;
        if (result == LaunchResult::Failed) {
            MessageBoxW(nullptr, L"無法用一般權限啟動 Folder，請從一般桌面開啟。", L"Folder", MB_ICONWARNING);
            return 1;
        }
    }
    if (uninstall) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunValue);
        return 0;
    }
    if (install) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const std::wstring v = L"\"" + std::wstring(exe) + L"\" --background";
        RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
        background = true;
    }

    PWSTR lp = nullptr;
    SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &lp);
    g.dataDir = std::wstring(lp ? lp : L".") + (g.demo ? L"\\FolderDemo" : L"\\Folder");
    if (g.demo) {
        wchar_t data[MAX_PATH]{};
        DWORD size = GetEnvironmentVariableW(L"FOLDER_FM_DEMO_DIR", data, _countof(data));
        if (size >= _countof(data)) return 1;
        if (size) {
            g.dataDir = data;
            demoSuffix = L"." + NameOf(g.dataDir);
        }
    }
    const std::wstring className = g.demo ? kClassDemo + demoSuffix : std::wstring(kClassMain);
    CoTaskMemFree(lp);
    CreateDirectoryW(g.dataDir.c_str(), nullptr);

    SetCurrentProcessExplicitAppUserModelID(g.demo ? kAppIdDemo : kAppId);
    SetErrorMode(SEM_FAILCRITICALERRORS);  // 讀卡機沒插卡之類的情況不要跳系統對話框
    OleInitialize(nullptr);
    if (!selfTest.empty()) return SelfTest(Trim(selfTest), {});
    if (regShell || unregShell) {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        g.exePath = path;
        return RegisterShell(regShell) ? 0 : 1;
    }

    // 設成資料夾的預設開啟程式之後，各種程式丟來的參數都會到這裡：
    // 資料夾自己開；檔案開它所在的資料夾並停在它上面；其他（::{CLSID}、shell:、/e, 等）交還檔案總管。
    std::wstring focusName;
    if (!startDir.empty()) {
        if (startDir.rfind(L"/select,", 0) == 0) startDir = startDir.substr(8);
        std::erase(startDir, L'"');  // "C:\" 這種參數經過 CommandLineToArgvW 會變成 C:"
        NormalizeOpenPath(startDir);
        if (!PathIsDirectoryW(startDir.c_str())) {
            auto parent = PathFileExistsW(startDir.c_str()) ? ParentOf(startDir) : std::wstring{};
            if (parent.empty()) {
                ShellExecuteW(nullptr, L"open", L"explorer.exe", startDir.c_str(), nullptr, SW_SHOWNORMAL);
                return 0;
            }
            focusName = NameOf(startDir);
            startDir = std::move(parent);
        }
        // 從檔案總管雙擊進來的就是要開資料夾；其他程式丟來的多半是「在資料夾中顯示」
        if (viaShell && focusName.empty() && _wcsicmp(ParentExe().c_str(), L"explorer.exe") != 0) focusName = RecentItem(startDir);
    }

    g.mutex = CreateMutexW(nullptr, TRUE, MutexName());
    const DWORD err = GetLastError();
    if (!g.mutex && err != ERROR_ACCESS_DENIED) return 1;
    if (!g.mutex || err == ERROR_ALREADY_EXISTS) {
        HWND w = FindWindowW(className.c_str(), nullptr);
        // 同時點擊多個連結時，第一個程序可能還在建立主視窗。
        for (int i = 0; !w && i < 100; ++i) {
            Sleep(30);
            w = FindWindowW(className.c_str(), nullptr);
        }
        if (!w) return 1;
        if (!testNav.empty()) return ForwardRequest(w, CD_TEST_NAV, testNav) ? 0 : 1;
        if (hasTestFilter) return ForwardRequest(w, CD_TEST_FILTER, testFilter) ? 0 : 1;
        if (!focusName.empty()) startDir.append(L"\n").append(focusName);
        if (ForwardRequest(w, CD_OPEN, startDir)) return 0;
        if (GetLastError() == ERROR_ACCESS_DENIED && !g.demo && !background)
            MessageBoxW(nullptr, L"目前的 Folder 以管理員權限執行。請從系統匣結束舊版一次，再由一般桌面開啟。", L"Folder", MB_ICONINFORMATION);
        return 1;
    }

    if (!demoSuffix.empty() && (!testNav.empty() || hasTestFilter)) return 1;  // 量測中的伺服視窗已消失

    // 建立視窗的同時載入索引。背景工作只讀取自己的路徑副本。
    LoadPins();
    std::vector<std::wstring> roots;
    for (const auto& pin : g.pins)
        if (!pin.drive && IsFixedDrive(pin.path)) roots.push_back(Lower(pin.path));
    auto startupIndex = std::async(std::launch::async, [dir = g.dataDir, roots = std::move(roots)] {
        LARGE_INTEGER start;
        QueryPerformanceCounter(&start);
        auto ix = LoadIndex(dir + L"\\fm-index.bin", roots);
        return std::make_pair(std::move(ix), MsSince(start));
    });

    // 讓捲軸與右鍵選單也用深色（uxtheme 未公開的 SetPreferredAppMode / FlushMenuThemes）。
    if (HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        if (auto f = (int(WINAPI*)(int))GetProcAddress(ux, MAKEINTRESOURCEA(135))) f(2);
        if (auto f = (void(WINAPI*)())GetProcAddress(ux, MAKEINTRESOURCEA(136))) f();
    }
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES};
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    // 程式圖示（app/assets/fm.ico，經 fm.rc 編進執行檔）：工作列、Alt+Tab 用大的，系統匣用小的
    LoadIconMetric(inst, MAKEINTRESOURCEW(1), LIM_LARGE, &g.appIcon);
    LoadIconMetric(inst, MAKEINTRESOURCEW(1), LIM_SMALL, &g.appIconSm);
    wc.hIcon = g.appIcon ? g.appIcon : LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = g.appIconSm;
    wc.lpszClassName = className.c_str();
    RegisterClassExW(&wc);

    POINT cur;
    GetCursorPos(&cur);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY), &mi);
    const UINT dpi = GetDpiForSystem();
    const int ww = std::min<int>(MulDiv(1180, dpi, 96), mi.rcWork.right - mi.rcWork.left - 40);
    const int wh = std::min<int>(MulDiv(760, dpi, 96), mi.rcWork.bottom - mi.rcWork.top - 40);
    CreateWindowExW(0, wc.lpszClassName, L"Folder", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                    mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - ww) / 2,
                    mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - wh) / 2, ww, wh, nullptr, nullptr, inst, nullptr);
    if (!g.wnd) return 1;
    // 從視窗釘選到工作列時，Windows 用這裡的指令建立捷徑：指向 bin\fm.exe，而不是當下（可能已被改名的）執行檔
    if (ComPtr<IPropertyStore> ps; SUCCEEDED(SHGetPropertyStoreForWindow(g.wnd, IID_PPV_ARGS(&ps)))) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const std::wstring cmd = L"\"" + std::wstring(exe) + L"\"" + (g.demo ? L" --demo" : L""), icon = std::wstring(exe) + L",0";
        const std::pair<const PROPERTYKEY*, std::wstring> props[] = {{&PKEY_AppUserModel_ID, g.demo ? kAppIdDemo : kAppId},
                                                                      {&PKEY_AppUserModel_RelaunchCommand, cmd},
                                                                      {&PKEY_AppUserModel_RelaunchDisplayNameResource, g.demo ? L"Folder 測試版" : L"Folder"},
                                                                      {&PKEY_AppUserModel_RelaunchIconResource, icon}};
        for (const auto& [key, val] : props) {
            PROPVARIANT pv;
            if (SUCCEEDED(InitPropVariantFromString(val.c_str(), &pv))) ps->SetValue(*key, pv), PropVariantClear(&pv);
        }
        ps->Commit();
    }
    SetWindowPos(g.wnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);  // 套用 WM_NCCALCSIZE
    LoadWindow();

    RefreshDiskSpace();
    LoadHistory();
    LoadSortPrefs();
    if (!g.demo) {
        RegisterKeys();
        Logf(L"start\thotkey " + (g.hotkey.empty() ? std::wstring(L"(none)") : g.hotkey) + L"\tpins " + std::to_wstring(g.pins.size()));
        Tray(NIM_ADD);
    }

    auto [loaded, loadMs] = startupIndex.get();
    g.ix = std::move(loaded);
    if (g.ix) Logf(L"index loaded\t" + std::to_wstring(g.ix->size()) + L" entries\t" + Fmt(L"%.0f ms", loadMs));
    // 有快取時先讓視窗接收搜尋，再啟動磁碟掃描與右鍵選單預載。
    if (!g.ix) StartCrawl(false);
    else if (!resume && !SetTimer(g.wnd, T_INITIAL_CRAWL, 300, nullptr)) StartCrawl(true);
    SetTimer(g.wnd, T_WARM, 500, nullptr);
    {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        g.exePath = exe;
        ExeTime(g.exeTime);
        SetTimer(g.wnd, T_ICONS, 200, nullptr);
        SetTimer(g.wnd, T_UPDATE, 2000, nullptr);
    }
    SyncShell();
    SetTimer(g.wnd, T_RECRAWL, 20 * 60 * 1000, nullptr);
    SetTimer(g.wnd, T_SAVE, 15000, nullptr);

    // 還原上次的分頁，連結指向已開啟的資料夾時沿用該分頁。
    int active = 0;
    {
        std::vector<std::wstring> lines;
        const std::wstring all = W16(ReadAll(g.dataDir + L"\\fm-state.txt"));
        for (size_t i = 0; i < all.size();) {
            size_t e = all.find(L'\n', i);
            if (e == std::wstring::npos) e = all.size();
            std::wstring line = all.substr(i, e - i);
            if (!line.empty() && line.back() == L'\r') line.pop_back();
            if (!line.empty()) lines.push_back(line);
            i = e + 1;
        }
        size_t from = 0;
        if (!lines.empty() && lines[0].find_first_not_of(L"0123456789") == std::wstring::npos) {
            active = _wtoi(lines[0].c_str());
            from = 1;
        }
        for (size_t i = from; i < lines.size() && g.tabs.size() < 20; ++i) {
            std::vector<std::wstring> f;
            for (size_t a = 0; a <= lines[i].size();) {
                size_t b = lines[i].find(L'\t', a);
                if (b == std::wstring::npos) b = lines[i].size();
                f.push_back(lines[i].substr(a, b - a));
                a = b + 1;
            }
            Tab t;
            t.dir = Trim(f[0]);
            if (f.size() >= 3) {
                t.focus = f[2];
                t.nav.assign(f.begin() + 3, f.end());
                t.navPos = std::clamp(_wtoi(f[1].c_str()), -1, (int)t.nav.size() - 1);
            }
            g.tabs.push_back(t);
        }
    }
    if (!startDir.empty() && PathIsDirectoryW(startDir.c_str())) {
        const auto path = Trim(startDir);
        active = 0;
        while (active < (int)g.tabs.size() && _wcsicmp(g.tabs[active].dir.c_str(), path.c_str())) ++active;
        if (active == (int)g.tabs.size()) g.tabs.emplace_back().dir = path;
        if (!focusName.empty()) g.tabs[active].focus = focusName;
    }
    if (g.tabs.empty()) {
        Tab t;
        t.dir = g.pins.empty() ? L"C:\\" : g.pins[0].path;
        g.tabs.push_back(t);
    }
    DoLayout();
    LoadTab(std::clamp(active, 0, (int)g.tabs.size() - 1));
    if (resume) LoadResume();

    if (g.demo) {  // 截圖檢查用：不搶焦點、壓在所有視窗底下
        ShowWindow(g.wnd, SW_SHOWNOACTIVATE);
        SetWindowPos(g.wnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else if (!background) {
        ShowMain();
    }

    for (;;) {
        HANDLE hw = g.watch;
        const DWORD n = hw != INVALID_HANDLE_VALUE ? 1 : 0;
        const DWORD r = MsgWaitForMultipleObjects(n, &hw, FALSE, INFINITE, QS_ALLINPUT);
        if (n && r == WAIT_OBJECT_0) {  // 目前資料夾有變動：稍等一下再重讀，避免連續變動時重讀很多次
            FindNextChangeNotification(hw);
            SetTimer(g.wnd, T_RELOAD, 150, nullptr);
            continue;
        }
        MSG msg;
        bool quit = false;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                quit = true;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (quit) break;
    }
    if (g.watch != INVALID_HANDLE_VALUE) FindCloseChangeNotification(g.watch);
    OleUninitialize();
    return 0;
}
