// index.h — 檔案與資料夾名稱的索引：掃描磁碟、快取到檔案、搜尋。
//
// 所有固定磁碟的資料夾都會收錄；檔案只收錄 fileRoots（釘選資料夾）底下的。
//
// 搜尋為什麼快：
//   1. 同樣的名字（src、index.js…）在磁碟上出現很多次，索引只存一份。搜尋掃的是這份「不重複名稱字典」
//      （小寫 UTF-8，約 10 MB，放得進 CPU 快取），用 SIMD 一次比 32 個位元組，再分給多個執行緒。
//   2. 節點照深度優先的順序排：一個資料夾底下的所有東西是連續的一段 [i, end[i])，
//      「某個祖先符合關鍵字」「在目前資料夾底下」都只要比兩個數字，不用沿著父節點往上爬。
//   3. 每個關鍵字的結果會記住：多打一個字、退格、或前面的關鍵字沒變時不用重掃。
#pragma once
#define NOMINMAX
#include <windows.h>

#include <immintrin.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

namespace fjx {

constexpr uint32_t NONE = 0xFFFFFFFFu;
enum : uint8_t { F_DIR = 1 };

// ---------------------------------------------------------------- 執行緒池
// 搜尋一次只有零點幾毫秒，每次都開新執行緒的話，光開執行緒就比搜尋本身久，所以執行緒開好就一直留著。
class Pool {
public:
    static Pool& Get() {
        static Pool* p = new Pool;  // 故意不釋放：程式結束時工作執行緒還在等，不能把鎖拆掉
        return *p;
    }
    // 把 fn(0)…fn(count-1) 分給所有執行緒（含呼叫者自己），全部做完才返回。fn 裡不可以再呼叫 Run。
    //
    // 睡著的執行緒要零點幾毫秒才叫得醒（CPU 核心從省電狀態回來的時間），比一次小搜尋還久，
    // 所以呼叫者不等人、自己先做；其他執行緒醒來之後有剩的才接手，並且多醒著一小段時間，
    // 同一次搜尋接下來的幾個步驟就都有人手。
    template <class F>
    void Run(uint32_t count, F&& fn) {
        std::unique_lock<std::mutex> only(run_, std::try_to_lock);
        if (count <= 1 || workers_ == 0 || !only) {  // 池子正被別的執行緒用（例如背景重建索引）：自己做完，不等
            for (uint32_t i = 0; i < count; ++i) fn(i);
            return;
        }
        using Fn = std::remove_reference_t<F>;
        const Call call = [](void* ctx, uint32_t i) { (*static_cast<Fn*>(ctx))(i); };
        {
            std::lock_guard<std::mutex> lk(m_);
            call_ = call;
            ctx_ = (void*)&fn;
            count_ = count;
            next_.store(0, std::memory_order_relaxed);
            gen_.fetch_add(1, std::memory_order_release);
        }
        cv_.notify_all();
        Work(call, (void*)&fn, count);
        std::unique_lock<std::mutex> lk(m_);
        done_.wait(lk, [&] { return busy_ == 0; });
        call_ = nullptr;  // 之後才醒來的執行緒看到這個就知道沒事可做
    }

private:
    using Call = void (*)(void*, uint32_t);
    Pool() {
        const unsigned hw = std::thread::hardware_concurrency();
        workers_ = (int)std::clamp<unsigned>(hw, 1, 12) - 1;
        QueryPerformanceFrequency(&freq_);
        for (int i = 0; i < workers_; ++i) std::thread([this] { Loop(); }).detach();
    }
    void Work(Call call, void* ctx, uint32_t count) {
        for (;;) {
            const uint32_t i = next_.fetch_add(1, std::memory_order_relaxed);
            if (i >= count) return;
            call(ctx, i);
        }
    }
    // 醒著等下一件工作，最多 0.3 毫秒；等到了回傳 true。
    bool Spin(uint64_t seen) {
        LARGE_INTEGER t0, t;
        QueryPerformanceCounter(&t0);
        const LONGLONG limit = freq_.QuadPart * 3 / 10000;
        for (;;) {
            for (int k = 0; k < 64; ++k) {
                if (gen_.load(std::memory_order_acquire) != seen) return true;
                _mm_pause();
            }
            QueryPerformanceCounter(&t);
            if (t.QuadPart - t0.QuadPart > limit) return false;
        }
    }
    void Loop() {
        uint64_t seen = 0;
        std::unique_lock<std::mutex> lk(m_);
        for (;;) {
            cv_.wait(lk, [&] { return gen_.load(std::memory_order_relaxed) != seen; });
            for (;;) {
                seen = gen_.load(std::memory_order_relaxed);
                if (call_) {
                    const Call call = call_;
                    void* const ctx = ctx_;
                    const uint32_t count = count_;
                    ++busy_;
                    lk.unlock();
                    Work(call, ctx, count);
                    lk.lock();
                    if (--busy_ == 0) done_.notify_all();
                    if (gen_.load(std::memory_order_relaxed) != seen) continue;
                }
                lk.unlock();
                const bool more = Spin(seen);
                lk.lock();
                if (!more && gen_.load(std::memory_order_relaxed) == seen) break;
            }
        }
    }
    std::mutex run_, m_;
    std::condition_variable cv_, done_;
    Call call_ = nullptr;
    void* ctx_ = nullptr;
    uint32_t count_ = 0;
    std::atomic<uint32_t> next_{0};
    std::atomic<uint64_t> gen_{0};
    LARGE_INTEGER freq_{};
    int busy_ = 0, workers_ = 0;
};

// ---------------------------------------------------------------- 索引

// 一個關鍵字符合的所有節點，照編號排好，並依編號切成固定的幾段（方便多執行緒各做一段）。
struct Matches {
    std::vector<std::vector<uint32_t>> parts;  // 第 c 段：編號 << 2 | 旗標（1：名稱以關鍵字開頭；2：名稱就等於關鍵字）
    size_t total = 0;
    std::vector<uint32_t> maxEnd;  // 第 c 段裡各節點 end 的最大值；有兩個以上關鍵字時才需要，那時才算（hasEnds）
    bool hasEnds = false;
    // 符合的名稱不多的話留一份，名稱本身也抄出來緊緊排在一起：之後關鍵字變長，只要掃這一小塊。
    bool hasNames = false;
    std::vector<uint32_t> names;  // 名稱編號 << 2 | 旗標，由小到大
    std::string sub;              // 這些名稱的小寫 UTF-8，各接一個 \0
    std::vector<uint32_t> soff;   // 第 k 個名稱是 sub[soff[k] .. soff[k+1]-1)
};

// 檔案樹，照深度優先的順序編號：父節點一定在子節點前面，i 底下的所有節點就是 (i, end[i])。
struct Index {
    std::vector<uint32_t> parent, end, nameId;
    std::vector<uint8_t> flags;
    // 排序用的基本分數：越深、名稱越長分數越低，再加上使用頻率（SetFrec）。搜尋時每筆結果只要讀這一個數字。
    std::vector<float> rank;
    std::vector<std::pair<uint32_t, float>> frecSaved;  // 加過使用頻率的節點，以及它原本的 rank

    // 不重複的名稱。names：原本的大小寫（顯示用）；low：小寫 UTF-8、每個名稱後面接一個 \0（搜尋用）
    std::wstring names;
    std::vector<uint32_t> noff;  // 名稱 u 是 names[noff[u] .. noff[u+1])
    std::string low;
    std::vector<uint32_t> loff;          // 名稱 u 是 low[loff[u] .. loff[u+1]-1)
    std::vector<uint32_t> pstart, post;  // 叫名稱 u 的節點是 post[pstart[u] .. pstart[u+1])，由小到大

    std::vector<uint32_t> dchunk;  // 掃字典時每個執行緒做的一段：名稱 [dchunk[c], dchunk[c+1])
    uint32_t echunk = 64;          // 節點每段的大小（64 的倍數）
    uint32_t bfreq[256] = {};      // 各個位元組在 low 裡出現幾次：掃描時挑關鍵字裡最罕見的位元組來比
    // 只打一個字母時用：最常見的 64 種位元組，每個名稱各含哪幾種（cmask），以及名稱的第一個位元組（first）
    uint8_t bmap[256];
    std::vector<uint64_t> cmask;
    std::vector<uint8_t> first;

    // 搜尋用的暫存與快取，只在介面執行緒使用
    mutable std::vector<uint64_t> bitsHit, bitsPre, bitsExact;
    mutable std::vector<uint8_t> uflag;
    mutable std::vector<std::pair<std::string, std::shared_ptr<Matches>>> cache;

    uint32_t size() const { return (uint32_t)parent.size(); }
    uint32_t unique() const { return noff.empty() ? 0 : (uint32_t)noff.size() - 1; }
    uint32_t echunks() const { return (size() + echunk - 1) / echunk; }
    bool isDir(uint32_t i) const { return (flags[i] & F_DIR) != 0; }
    std::wstring_view name(uint32_t i) const {
        const uint32_t u = nameId[i];
        return std::wstring_view(names.data() + noff[u], noff[u + 1] - noff[u]);
    }
    std::string_view lname(uint32_t i) const {  // 小寫、UTF-8
        const uint32_t u = nameId[i];
        return std::string_view(low.data() + loff[u], loff[u + 1] - 1 - loff[u]);
    }
    std::wstring path(uint32_t i) const {
        uint32_t chain[256];
        int n = 0;
        for (uint32_t c = i; c != NONE && n < 256; c = parent[c]) chain[n++] = c;
        std::wstring p;
        for (int k = n - 1; k >= 0; --k) {
            p.append(name(chain[k]));
            if (k) p.push_back(L'\\');
        }
        if (n == 1) p.push_back(L'\\');
        return p;
    }
    // 設定使用頻率加分：v 裡的節點各加上指定的分數，上次設定的全部取消。同一個節點出現兩次以後面的為準。
    void SetFrec(const std::vector<std::pair<uint32_t, float>>& v) {
        for (size_t k = frecSaved.size(); k-- > 0;) rank[frecSaved[k].first] = frecSaved[k].second;
        frecSaved.clear();
        for (const auto& [id, f] : v) {
            if (id >= size()) continue;
            auto was = std::find_if(frecSaved.begin(), frecSaved.end(), [&](const auto& s) { return s.first == id; });
            if (was == frecSaved.end()) {
                frecSaved.push_back({id, rank[id]});
                was = frecSaved.end() - 1;
            }
            rank[id] = f + was->second;
        }
    }
};

inline std::wstring Lower(std::wstring s) {
    CharLowerBuffW(s.data(), (DWORD)s.size());
    return s;
}

constexpr size_t kLowPad = 1024 + 64;  // low 後面補的空白：SIMD 一次讀一整塊，最後一個名稱後面也要讀得到
constexpr size_t kMaxNeedle = 1024;    // 名稱最長 255 個字（UTF-8 最多 765 位元組），比這長的關鍵字不可能符合

// UTF-16 轉 UTF-8，寫進 out（要夠放 3 * n 個位元組），回傳寫完的位置。落單的代理字元轉成 U+FFFD。
inline char* Utf8(const wchar_t* s, size_t n, char* out) {
    for (size_t i = 0; i < n; ++i) {
        uint32_t c = s[i];
        if (c < 0x80) {
            *out++ = (char)c;
            continue;
        }
        if (c < 0x800) {
            *out++ = (char)(0xC0 | (c >> 6));
            *out++ = (char)(0x80 | (c & 0x3F));
            continue;
        }
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00);
            *out++ = (char)(0xF0 | (c >> 18));
            *out++ = (char)(0x80 | ((c >> 12) & 0x3F));
            *out++ = (char)(0x80 | ((c >> 6) & 0x3F));
            *out++ = (char)(0x80 | (c & 0x3F));
            continue;
        }
        if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        *out++ = (char)(0xE0 | (c >> 12));
        *out++ = (char)(0x80 | ((c >> 6) & 0x3F));
        *out++ = (char)(0x80 | (c & 0x3F));
    }
    return out;
}
inline std::string Utf8(std::wstring_view s) {
    std::string out(s.size() * 3, '\0');
    out.resize(Utf8(s.data(), s.size(), out.data()) - out.data());
    return out;
}

// 由 parent / flags / nameId / names / noff 算出其餘的欄位。資料不合理（檔案壞了）時回傳 false。
constexpr float kNameLengthPenalty = 0.3f;

// 暖啟動先比對已收錄檔案的資料夾。只在完整列舉、檔案數相同時替換名稱，
// 不改動樹的順序或其他同名節點。數量改變、逾時或讀取失敗交給原本的背景掃描。
inline void RefreshFileNames(Index& ix, const std::vector<std::wstring>& roots) {
    if (roots.empty()) return;
    struct Group { uint32_t dir, count; };
    std::vector<Group> groups;
    for (uint32_t i = 0; i < ix.size();) {
        if (!ix.isDir(i)) { ++i; continue; }
        const uint32_t dir = i++;
        while (i < ix.size() && !ix.isDir(i) && ix.parent[i] == dir) ++i;
        if (i > dir + 1) groups.push_back({dir, i - dir - 1});
    }
    // Crawl 先列檔案再列子目錄。優先處理檔案最多的資料夾，限制啟動時的額外工作。
    std::sort(groups.begin(), groups.end(), [](auto a, auto b) { return a.count > b.count; });
    const ULONGLONG until = GetTickCount64() + 48;
    for (auto [dir, count] : groups) {
        if (GetTickCount64() >= until) break;
        const auto path = ix.path(dir);
        const auto lower = Lower(path);
        if (std::none_of(roots.begin(), roots.end(), [&](const auto& root) {
            return lower == root || (lower.starts_with(root) && lower[root.size()] == L'\\');
        })) continue;
        // 快取內的節點只能是單一檔名，不允許拼出其他路徑。
        bool valid = true;
        for (uint32_t i = dir; ix.parent[i] != NONE; i = ix.parent[i]) {
            const auto part = ix.name(i);
            if (part.empty() || part == L"." || part == L".." || part.find_first_of(L"\\/:") != part.npos ||
                part.find(L'\0') != part.npos) { valid = false; break; }
        }
        if (!valid) continue;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW((L"\\\\?\\" + path + L"\\*").c_str(), FindExInfoBasic,
                                    &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) continue;
        std::unordered_set<std::wstring> current;
        constexpr DWORD skip = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
        do {
            if (GetTickCount64() >= until) { FindClose(h); return; }
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && (fd.dwFileAttributes & skip) != skip)
                current.emplace(fd.cFileName);
        } while (FindNextFileW(h, &fd));
        const bool complete = GetLastError() == ERROR_NO_MORE_FILES;
        FindClose(h);
        if (!complete || current.size() != count) continue;
        std::vector<uint32_t> missing;
        std::wstring cached;
        for (uint32_t i = dir + 1; i <= dir + count; ++i) {
            cached.assign(ix.name(i));
            if (!current.erase(cached)) missing.push_back(i);
        }
        for (const auto& name : current) {
            const uint32_t i = missing.back();
            missing.pop_back();
            ix.rank[i] += (float(ix.name(i).size()) - float(name.size())) * kNameLengthPenalty;
            ix.nameId[i] = ix.unique();
            ix.names.append(name);
            ix.noff.push_back((uint32_t)ix.names.size());
        }
    }
}

inline bool Finish(Index& ix, const std::vector<std::wstring>& roots = {}) {
    const uint32_t n = ix.size();
    if (n == 0 || ix.unique() == 0 || ix.noff.front() != 0 || ix.noff.back() != ix.names.size() || ix.names.size() > 300'000'000) return false;

    // 子樹的範圍、深度與基本分數。順便確認真的是深度優先的順序：每個節點的子樹大小要剛好等於 end - 自己。
    ix.end.resize(n);
    ix.rank.resize(n);
    ix.frecSaved.clear();
    {
        std::vector<uint8_t> depth(n, 0);
        std::vector<uint32_t> count(n, 1);
        for (uint32_t i = 0; i < n; ++i) {
            ix.end[i] = i + 1;
            const uint32_t p = ix.parent[i], u = ix.nameId[i];
            if ((p != NONE && p >= i) || u >= ix.unique()) return false;
            if (p != NONE) depth[i] = (uint8_t)std::min(255, depth[p] + 1);
            ix.rank[i] = 0.0f - depth[i] * 2.0f - (ix.noff[u + 1] - ix.noff[u]) * kNameLengthPenalty;
        }
        for (uint32_t i = n; i-- > 0;) {
            if (ix.end[i] - i != count[i]) return false;
            const uint32_t p = ix.parent[i];
            if (p == NONE) continue;
            ix.end[p] = std::max(ix.end[p], ix.end[i]);
            count[p] += count[i];
        }
    }

    RefreshFileNames(ix, roots);
    const uint32_t U = ix.unique();
    // 小寫 UTF-8 的字典。轉換各段互不相干，分給多個執行緒。
    std::vector<uint32_t> blocks{0};
    for (uint32_t u = 0; u < U;) {
        uint32_t v = u + 1;
        while (v < U && ix.noff[v + 1] - ix.noff[u] <= (1u << 15)) ++v;
        blocks.push_back(u = v);
    }
    const uint32_t nb = (uint32_t)blocks.size() - 1;
    std::vector<std::string> parts(nb);
    ix.loff.assign(U + 1, 0);
    std::mutex histLock;
    memset(ix.bfreq, 0, sizeof(ix.bfreq));
    Pool::Get().Run(nb, [&](uint32_t b) {
        const uint32_t u0 = blocks[b], u1 = blocks[b + 1];
        std::wstring tmp(ix.names, ix.noff[u0], ix.noff[u1] - ix.noff[u0]);
        CharLowerBuffW(tmp.data(), (DWORD)tmp.size());
        std::string& out = parts[b];
        out.resize(tmp.size() * 3 + (u1 - u0));
        char* w = out.data();
        for (uint32_t u = u0; u < u1; ++u) {
            char* const from = w;
            w = Utf8(tmp.data() + (ix.noff[u] - ix.noff[u0]), ix.noff[u + 1] - ix.noff[u], w);
            *w++ = '\0';
            ix.loff[u + 1] = (uint32_t)(w - from);  // 先放長度，等一下累加成位置
        }
        out.resize(w - out.data());
        uint32_t hist[256] = {};
        for (const char ch : out) ++hist[(uint8_t)ch];
        std::lock_guard<std::mutex> lk(histLock);
        for (int k = 0; k < 256; ++k) ix.bfreq[k] += hist[k];
    });
    uint64_t total = 0;
    for (uint32_t u = 0; u < U; ++u) {
        total += ix.loff[u + 1];
        if (total > 0xF0000000ull) return false;
        ix.loff[u + 1] = (uint32_t)total;
    }
    // 最常見的 64 種位元組各給一個位元
    {
        int order[255];
        for (int k = 0; k < 255; ++k) order[k] = k + 1;
        std::sort(order, order + 255, [&](int x, int y) { return ix.bfreq[x] != ix.bfreq[y] ? ix.bfreq[x] > ix.bfreq[y] : x < y; });
        memset(ix.bmap, 0xFF, sizeof(ix.bmap));
        for (int k = 0; k < 64; ++k) ix.bmap[order[k]] = (uint8_t)k;
    }
    ix.low.assign((size_t)total + kLowPad, '\0');
    ix.cmask.assign(U, 0);
    ix.first.assign(U, 0);
    Pool::Get().Run(nb, [&](uint32_t b) {
        const std::string& part = parts[b];
        memcpy(ix.low.data() + ix.loff[blocks[b]], part.data(), part.size());
        size_t at = 0;
        for (uint32_t u = blocks[b]; u < blocks[b + 1]; ++u) {
            uint64_t mask = 0;
            ix.first[u] = (uint8_t)part[at];
            for (; part[at]; ++at) {
                const uint8_t bit = ix.bmap[(uint8_t)part[at]];
                if (bit != 0xFF) mask |= 1ull << bit;
            }
            ++at;
            ix.cmask[u] = mask;
        }
    });

    // 每個名稱有哪些節點
    ix.pstart.assign(U + 1, 0);
    for (uint32_t i = 0; i < n; ++i) ++ix.pstart[ix.nameId[i] + 1];
    for (uint32_t u = 0; u < U; ++u) ix.pstart[u + 1] += ix.pstart[u];
    ix.post.resize(n);
    {
        std::vector<uint32_t> at(ix.pstart.begin(), ix.pstart.end() - 1);
        for (uint32_t i = 0; i < n; ++i) ix.post[at[ix.nameId[i]]++] = i;
    }

    // 字典切成位元組數差不多的幾段；段數比執行緒多，快的核心可以多做幾段
    const uint32_t want = U < 4096 ? 1 : 48;
    ix.dchunk.assign(1, 0);
    for (uint32_t c = 1; c < want; ++c) {
        const uint32_t pos = (uint32_t)(total * c / want);
        const uint32_t u = (uint32_t)(std::lower_bound(ix.loff.begin(), ix.loff.begin() + U, pos) - ix.loff.begin());
        if (u > ix.dchunk.back() && u < U) ix.dchunk.push_back(u);
    }
    ix.dchunk.push_back(U);
    ix.echunk = std::max<uint32_t>(64, ((n + 63) / 64 + 63) / 64 * 64);  // 最多 64 段
    ix.bitsHit.assign((size_t)n / 64 + 1, 0);
    ix.bitsPre.assign((size_t)n / 64 + 1, 0);
    ix.bitsExact.assign((size_t)n / 64 + 1, 0);
    ix.uflag.assign(U, 0);
    ix.cache.clear();
    return true;
}

// 還沒整理的節點：順序隨意，名稱可以重複。Build 會排成深度優先的順序並把名稱去重複。
struct RawNodes {
    std::vector<uint32_t> parent, off;
    std::vector<uint16_t> len;
    std::vector<uint8_t> flags;
    std::wstring buf;  // 節點 i 的名稱是 buf[off[i] .. off[i]+len[i])
};

inline std::shared_ptr<Index> Build(const RawNodes& r) {
    const uint32_t n = (uint32_t)r.parent.size();
    if (n == 0) return nullptr;
    // 每個節點的子節點（沒有父節點的根放在第 n 格）
    std::vector<uint32_t> first(n + 2, 0), kids(n);
    auto slot = [&](uint32_t i) { return r.parent[i] < n ? r.parent[i] : n; };
    for (uint32_t i = 0; i < n; ++i) ++first[slot(i) + 1];
    for (uint32_t i = 0; i <= n; ++i) first[i + 1] += first[i];
    {
        std::vector<uint32_t> at(first.begin(), first.end() - 1);
        for (uint32_t i = 0; i < n; ++i) kids[at[slot(i)]++] = i;
    }
    // 深度優先走一遍。走不到的節點（父節點不存在或繞成圈）就丟掉。
    std::vector<uint32_t> order, newId(n, NONE), stack;
    order.reserve(n);
    for (uint32_t k = first[n + 1]; k-- > first[n];) stack.push_back(kids[k]);
    while (!stack.empty()) {
        const uint32_t i = stack.back();
        stack.pop_back();
        newId[i] = (uint32_t)order.size();
        order.push_back(i);
        for (uint32_t k = first[i + 1]; k-- > first[i];) stack.push_back(kids[k]);
    }
    const uint32_t m = (uint32_t)order.size();
    if (m == 0) return nullptr;

    auto ix = std::make_shared<Index>();
    ix->parent.resize(m);
    ix->flags.resize(m);
    ix->nameId.resize(m);
    ix->noff.push_back(0);
    // 名稱去重複：雜湊表裡放名稱編號
    size_t cap = 64;
    while (cap < (size_t)m * 2) cap <<= 1;
    std::vector<uint32_t> table(cap, NONE);
    for (uint32_t k = 0; k < m; ++k) {
        const uint32_t i = order[k];
        ix->parent[k] = r.parent[i] < n ? newId[r.parent[i]] : NONE;
        ix->flags[k] = r.flags[i];
        const wchar_t* s = r.buf.data() + r.off[i];
        const uint32_t len = r.len[i];
        uint64_t h = 1469598103934665603ull;
        for (uint32_t c = 0; c < len; ++c) h = (h ^ s[c]) * 1099511628211ull;
        size_t at = (size_t)(h ^ (h >> 29)) & (cap - 1);
        for (;; at = (at + 1) & (cap - 1)) {
            const uint32_t u = table[at];
            if (u == NONE) {
                table[at] = ix->nameId[k] = (uint32_t)ix->noff.size() - 1;
                ix->names.append(s, len);
                ix->noff.push_back((uint32_t)ix->names.size());
                break;
            }
            if (ix->noff[u + 1] - ix->noff[u] == len && memcmp(ix->names.data() + ix->noff[u], s, len * sizeof(wchar_t)) == 0) {
                ix->nameId[k] = u;
                break;
            }
        }
    }
    return Finish(*ix) ? ix : nullptr;
}

struct CrawlOptions {
    int threads = 8;
    bool lowPriority = false;
    std::unordered_set<std::wstring> fileRoots;  // 小寫、無結尾反斜線；這些資料夾底下連檔案一起收錄
};

inline std::shared_ptr<Index> Crawl(std::atomic<uint32_t>& counter, const CrawlOptions& opt) {
    struct Task {
        uint32_t id;
        int depth;
        bool files;
        std::wstring path;
    };
    struct Rec {
        uint32_t id, parent, off;
        uint16_t len;
        uint8_t flags;
    };
    struct Arena {
        std::wstring buf;
        std::vector<Rec> recs;
    };
    struct Sub {
        std::wstring name;
        DWORD attr;
    };

    counter = 0;
    std::mutex m;
    std::condition_variable cv;
    std::vector<Task> stack;
    int active = 0;
    std::vector<Arena> arenas(opt.threads + 1);

    DWORD drives = GetLogicalDrives();
    for (int d = 0; d < 26; ++d) {
        if (!(drives & (1u << d))) continue;
        wchar_t root[] = {wchar_t(L'A' + d), L':', L'\\', 0};
        if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
        Arena& a = arenas[opt.threads];
        uint32_t id = counter.fetch_add(1);
        a.recs.push_back({id, NONE, (uint32_t)a.buf.size(), 2, F_DIR});
        a.buf.append(root, 2);
        std::wstring p(root, 2);
        stack.push_back({id, 0, opt.fileRoots.count(Lower(p)) != 0, p});
    }

    auto skipByName = [](const wchar_t* name, int depth) {
        static const wchar_t* const kNames[] = {L"node_modules", L".git", L".svn", L".hg", L".vs", L"__pycache__",
                                                L".venv", L"site-packages", L"WinSxS", L"$RECYCLE.BIN"};
        for (auto s : kNames)
            if (_wcsicmp(name, s) == 0) return true;
        return depth == 0 && _wcsicmp(name, L"Windows") == 0;
    };

    auto work = [&](int ti) {
        if (opt.lowPriority) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        Arena& a = arenas[ti];
        std::vector<Task> found;
        std::vector<Sub> subs;
        WIN32_FIND_DATAW fd;
        for (;;) {
            Task t;
            {
                std::unique_lock<std::mutex> lk(m);
                cv.wait(lk, [&] { return !stack.empty() || active == 0; });
                if (stack.empty()) {
                    cv.notify_all();
                    return;
                }
                t = std::move(stack.back());
                stack.pop_back();
                ++active;
            }
            subs.clear();
            std::wstring pattern = L"\\\\?\\" + t.path + L"\\*";
            HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                        FIND_FIRST_EX_LARGE_FETCH);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    const DWORD at = fd.dwFileAttributes;
                    const wchar_t* nm = fd.cFileName;
                    if ((at & FILE_ATTRIBUTE_HIDDEN) && (at & FILE_ATTRIBUTE_SYSTEM)) continue;
                    if (!(at & FILE_ATTRIBUTE_DIRECTORY)) {
                        if (t.files) {
                            const size_t len = wcslen(nm);
                            a.recs.push_back({counter.fetch_add(1), t.id, (uint32_t)a.buf.size(), (uint16_t)len, 0});
                            a.buf.append(nm, len);
                        }
                        continue;
                    }
                    if (nm[0] == L'.' && (!nm[1] || (nm[1] == L'.' && !nm[2]))) continue;
                    // 連結與掛載點只是別名，跟進去會重複甚至無限迴圈。
                    if ((at & FILE_ATTRIBUTE_REPARSE_POINT) &&
                        (fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK || fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT))
                        continue;
                    subs.push_back({nm, at});
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
            // Unity 專案的 Library 等是自動產生的快取，檔案數量龐大且不會有人去找。
            bool unity = false;
            if (t.files) {
                bool assets = false, settings = false;
                for (const Sub& s : subs) {
                    assets |= _wcsicmp(s.name.c_str(), L"Assets") == 0;
                    settings |= _wcsicmp(s.name.c_str(), L"ProjectSettings") == 0;
                }
                unity = assets && settings;
            }
            for (const Sub& s : subs) {
                const wchar_t* nm = s.name.c_str();
                const uint32_t id = counter.fetch_add(1);
                a.recs.push_back({id, t.id, (uint32_t)a.buf.size(), (uint16_t)s.name.size(), F_DIR});
                a.buf.append(s.name);
                // 尚未下載的雲端資料夾：列舉會觸發網路存取，不跟進去。
                bool skip = (s.attr & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN |
                                       FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)) != 0 ||
                            skipByName(nm, t.depth);
                if (unity && (!_wcsicmp(nm, L"Library") || !_wcsicmp(nm, L"Temp") || !_wcsicmp(nm, L"Logs") ||
                              !_wcsicmp(nm, L"obj")))
                    skip = true;
                if (skip) continue;
                std::wstring child = t.path + L"\\" + s.name;
                const bool files = t.files || opt.fileRoots.count(Lower(child)) != 0;
                found.push_back({id, t.depth + 1, files, std::move(child)});
            }
            {
                std::lock_guard<std::mutex> lk(m);
                for (auto& f : found) stack.push_back(std::move(f));
                --active;
            }
            found.clear();
            cv.notify_all();
        }
    };
    std::vector<std::thread> pool;
    for (int i = 0; i < opt.threads; ++i) pool.emplace_back(work, i);
    for (auto& t : pool) t.join();

    RawNodes raw;
    const uint32_t n = counter.load();
    size_t chars = 0;
    for (auto& a : arenas) chars += a.buf.size();
    raw.parent.assign(n, NONE);
    raw.off.assign(n, 0);
    raw.len.assign(n, 0);
    raw.flags.assign(n, 0);
    raw.buf.reserve(chars);
    for (auto& a : arenas) {
        const uint32_t base = (uint32_t)raw.buf.size();
        raw.buf += a.buf;
        for (const Rec& r : a.recs) {
            raw.parent[r.id] = r.parent;
            raw.off[r.id] = base + r.off;
            raw.len[r.id] = r.len;
            raw.flags[r.id] = r.flags;
        }
        a = Arena{};
    }
    return Build(raw);
}

// 索引檔。FJI3：節點已照深度優先排好、名稱已去重複，讀進來幾乎不用再整理。
// FJI2 是舊版的格式（名稱沒去重複、順序隨意），讀到的話當場轉換，下次存檔就是新格式。
constexpr uint32_t kIndexMagic = 0x33494A46, kIndexMagicOld = 0x32494A46;  // "FJI3"、"FJI2"

inline bool SaveIndex(const Index& ix, const std::wstring& file) {
    std::wstring tmp = file + L".tmp";
    FILE* f = nullptr;
    if (_wfopen_s(&f, tmp.c_str(), L"wb") || !f) return false;
    const uint32_t n = ix.size(), U = ix.unique();
    std::vector<uint16_t> nlen(U);
    for (uint32_t u = 0; u < U; ++u) nlen[u] = (uint16_t)(ix.noff[u + 1] - ix.noff[u]);
    uint32_t hdr[4] = {kIndexMagic, n, U, (uint32_t)ix.names.size()};
    bool ok = fwrite(hdr, sizeof(uint32_t), 4, f) == 4 && fwrite(ix.parent.data(), 4, n, f) == n &&
              fwrite(ix.nameId.data(), 4, n, f) == n && fwrite(ix.flags.data(), 1, n, f) == n &&
              fwrite(nlen.data(), 2, U, f) == U &&
              fwrite(ix.names.data(), sizeof(wchar_t), ix.names.size(), f) == ix.names.size();
    ok = fclose(f) == 0 && ok;
    return ok && MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING);
}

inline std::shared_ptr<Index> LoadIndex(const std::wstring& file, const std::vector<std::wstring>& roots = {}) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"rb") || !f) return nullptr;
    setvbuf(f, nullptr, _IONBF, 0);  // 都是整塊讀，不需要再經過一層緩衝
    std::shared_ptr<Index> ix;
    uint32_t magic = 0;
    if (fread(&magic, 4, 1, f) == 1 && magic == kIndexMagic) {
        uint32_t hdr[3] = {};
        if (fread(hdr, 4, 3, f) == 3 && hdr[0] > 0 && hdr[0] < 50'000'000 && hdr[1] > 0 && hdr[1] <= hdr[0] && hdr[2] < 300'000'000) {
            const uint32_t n = hdr[0], U = hdr[1], chars = hdr[2];
            ix = std::make_shared<Index>();
            ix->parent.resize(n);
            ix->nameId.resize(n);
            ix->flags.resize(n);
            ix->names.resize(chars);
            std::vector<uint16_t> nlen(U);
            bool ok = fread(ix->parent.data(), 4, n, f) == n && fread(ix->nameId.data(), 4, n, f) == n &&
                      fread(ix->flags.data(), 1, n, f) == n && fread(nlen.data(), 2, U, f) == U &&
                      fread(ix->names.data(), sizeof(wchar_t), chars, f) == chars;
            if (ok) {
                ix->noff.resize(U + 1);
                uint64_t at = 0;
                for (uint32_t u = 0; u < U; ++u) {
                    ix->noff[u] = (uint32_t)at;
                    at += nlen[u];
                }
                ok = at == chars;
                ix->noff[U] = chars;
            }
            if (!ok || !Finish(*ix, roots)) ix = nullptr;
        }
    } else if (magic == kIndexMagicOld) {
        uint32_t hdr[2] = {};
        if (fread(hdr, 4, 2, f) == 2 && hdr[0] > 0 && hdr[0] < 50'000'000 && hdr[1] < 300'000'000) {
            const uint32_t n = hdr[0];
            RawNodes r;
            r.parent.resize(n);
            r.off.resize(n);
            r.len.resize(n);
            r.flags.resize(n);
            r.buf.resize(hdr[1]);
            bool ok = fread(r.parent.data(), 4, n, f) == n && fread(r.off.data(), 4, n, f) == n &&
                      fread(r.len.data(), 2, n, f) == n && fread(r.flags.data(), 1, n, f) == n &&
                      fread(r.buf.data(), sizeof(wchar_t), hdr[1], f) == hdr[1];
            for (uint32_t i = 0; ok && i < n; ++i)
                ok = (r.parent[i] == NONE || r.parent[i] < i) && (uint64_t)r.off[i] + r.len[i] <= hdr[1];
            if (ok) ix = Build(r);
        }
    }
    fclose(f);
    return ix;
}

inline std::vector<std::wstring> SplitLower(std::wstring s, const wchar_t* seps) {
    CharLowerBuffW(s.data(), (DWORD)s.size());
    std::vector<std::wstring> out;
    for (size_t i = 0; i < s.size();) {
        size_t j = s.find_first_of(seps, i);
        if (j == std::wstring::npos) j = s.size();
        if (j > i) out.push_back(s.substr(i, j - i));
        i = j + 1;
    }
    return out;
}

// 把路徑對應到索引編號；找不到的回傳 NONE。一層一層往下找：某個節點的子節點就是它後面那一段裡，
// 一個接一個跳過整棵子樹（c = end[c]）碰到的節點。
inline uint32_t Resolve(const Index& ix, const std::wstring& path) {
    uint32_t cur = NONE;
    const auto comps = SplitLower(path, L"\\/");
    if (comps.empty()) return NONE;
    for (const auto& comp : comps) {
        const std::string want = Utf8(comp);
        const uint32_t lo = cur == NONE ? 0 : cur + 1, hi = cur == NONE ? ix.size() : ix.end[cur];
        uint32_t found = NONE;
        for (uint32_t c = lo; c < hi; c = ix.end[c])
            if (ix.lname(c) == want) {
                found = c;
                break;
            }
        if (found == NONE) return NONE;
        cur = found;
    }
    return cur;
}

// ---------------------------------------------------------------- 搜尋

// 一次比 16 或 32 個位元組，回傳哪幾個位置等於指定的位元組。
struct Vec128 {
    enum : size_t { W = 16 };
    using T = __m128i;
    static T Set(char c) { return _mm_set1_epi8(c); }
    static uint32_t Eq(const char* p, T v) {
        return (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)p), v));
    }
};
struct Vec256 {
    enum : size_t { W = 32 };
    using T = __m256i;
    static T Set(char c) { return _mm256_set1_epi8(c); }
    static uint32_t Eq(const char* p, T v) {
        return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i*)p), v));
    }
};

// 在一串名稱裡找包含 needle 的：第 k 個名稱是 base[loff[k] .. loff[k+1]-1)，後面接一個 \0；只看第 [lo, hi) 個。
// 每找到一個就呼叫 found(k, 旗標)，旗標 1：名稱以 needle 開頭；2：名稱就等於 needle。
//
// 做法：先用 SIMD 找「needle 裡最罕見的幾個位元組（anchor，最多三個）都對得上」的位置，對得上的才整個比一次。
// 挑罕見的位元組是因為這樣幾乎不會誤判，迴圈絕大多數時候只是一路往前掃。
// 名稱之間隔著 \0，而 needle 裡沒有 \0，所以比對成功的一定落在同一個名稱裡。
template <class V, class F>
inline void ScanNamesV(const char* base, const uint32_t* loff, uint32_t lo, uint32_t hi, std::string_view needle,
                      const uint32_t* anchor, int na, F&& found) {
    const size_t m = needle.size(), endPos = loff[hi];
    size_t p = loff[lo], skip = 0;  // skip 之前的位置屬於已經確定符合的名稱，不用再看
    uint32_t cur = lo;
    const size_t a0 = anchor[0], a1 = anchor[na > 1 ? 1 : 0], a2 = anchor[na > 2 ? 2 : 0];
    const typename V::T v0 = V::Set(needle[a0]), v1 = V::Set(needle[a1]), v2 = V::Set(needle[a2]);
    const bool verify = m > (size_t)na;  // anchor 已經涵蓋整個 needle 的話不用再比
    auto maskAt = [&](size_t at) {
        uint32_t x = V::Eq(base + at + a0, v0);
        if (na > 1) x &= V::Eq(base + at + a1, v1);
        if (na > 2) x &= V::Eq(base + at + a2, v2);
        return x;
    };
    auto block = [&](size_t at, uint32_t mask) {
        do {
            unsigned long bit;
            _BitScanForward(&bit, mask);
            mask &= mask - 1;
            const size_t pos = at + bit;
            if (pos < skip || (verify && memcmp(base + pos, needle.data(), m) != 0)) continue;
            if (loff[cur + 1] <= pos) {  // 這個位置屬於哪個名稱：從上次的位置往後，步伐加倍地找，再二分
                uint32_t step = 1;
                while (cur + step < hi && loff[cur + step] <= pos) {
                    cur += step;
                    step <<= 1;
                }
                uint32_t a = cur, b = std::min(cur + step, hi);
                while (b - a > 1) {
                    const uint32_t mid = a + (b - a) / 2;
                    if (loff[mid] <= pos) a = mid;
                    else b = mid;
                }
                cur = a;
            }
            const bool prefix = pos == loff[cur], exact = prefix && loff[cur + 1] - 1 - loff[cur] == m;
            found(cur, (prefix ? 1u : 0u) | (exact ? 2u : 0u));
            skip = loff[cur + 1];
        } while (mask);
    };
    for (; p + 2 * V::W <= endPos; p += 2 * V::W) {
        const uint32_t x = maskAt(p), y = maskAt(p + V::W);
        if (!(x | y)) continue;
        if (x) block(p, x);
        if (y) block(p + V::W, y);
    }
    for (; p < endPos; p += V::W) {
        uint32_t x = maskAt(p);
        if (endPos - p < V::W) x &= (1u << (endPos - p)) - 1;
        if (x) block(p, x);
    }
}
template <class F>
inline void ScanNames(const char* base, const uint32_t* loff, uint32_t lo, uint32_t hi, std::string_view needle,
                      const uint32_t* anchor, int na, F&& found) {
    static const bool avx2 = IsProcessorFeaturePresent(40 /*PF_AVX2_INSTRUCTIONS_AVAILABLE*/) != FALSE;
    if (avx2) ScanNamesV<Vec256, F&>(base, loff, lo, hi, needle, anchor, na, found);
    else ScanNamesV<Vec128, F&>(base, loff, lo, hi, needle, anchor, na, found);
}

// 哪些名稱包含 needle（小寫 UTF-8）。結果是名稱編號 << 2 | 旗標，由小到大；uflag 也標好了（Expand 用完會清掉）。
inline std::vector<uint32_t> MatchNames(const Index& ix, const std::string& needle) {
    std::vector<uint32_t> out;
    const size_t m = needle.size();
    if (m == 0 || m > kMaxNeedle) return out;
    auto mark = [&ix](std::vector<uint32_t>& to, uint32_t u, uint32_t fl) {
        ix.uflag[u] = uint8_t(1 | fl << 1);
        to.push_back(u << 2 | fl);
    };
    // anchor：needle 裡在字典中最少出現的幾個位元組的位置
    uint32_t order[kMaxNeedle], anchor[3] = {};
    for (uint32_t i = 0; i < m; ++i) order[i] = i;
    const int na = (int)std::min<size_t>(3, m);
    std::partial_sort(order, order + na, order + m, [&](uint32_t x, uint32_t y) {
        const uint32_t fx = ix.bfreq[(uint8_t)needle[x]], fy = ix.bfreq[(uint8_t)needle[y]];
        return fx != fy ? fx < fy : x < y;
    });
    for (int k = 0; k < na; ++k) anchor[k] = order[k];

    // 多打一個字的情況：新關鍵字包含之前搜過的某個關鍵字，那麼符合的名稱一定在之前那批裡面，掃那一小批就好。
    const Matches* from = nullptr;
    for (const auto& kv : ix.cache)
        if (kv.second->hasNames && needle.find(kv.first) != std::string::npos &&
            (!from || kv.second->names.size() < from->names.size()))
            from = kv.second.get();
    if (from) {
        ScanNames(from->sub.data(), from->soff.data(), 0, (uint32_t)from->names.size(), needle, anchor, na,
                  [&](uint32_t k, uint32_t fl) { mark(out, from->names[k] >> 2, fl); });
        return out;
    }

    const uint32_t D = (uint32_t)ix.dchunk.size() - 1;
    std::vector<std::vector<uint32_t>> parts(D);
    const uint8_t bit = m == 1 ? ix.bmap[(uint8_t)needle[0]] : 0xFF;
    if (bit != 0xFF) {
        // 只有一個常見的字母：符合的名稱非常多，逐字掃反而慢。每個名稱含哪些字母事先記好了，直接查。
        const uint8_t ch = (uint8_t)needle[0];
        Pool::Get().Run(D, [&](uint32_t c) {
            for (uint32_t u = ix.dchunk[c], e = ix.dchunk[c + 1]; u < e; ++u) {
                if (!(ix.cmask[u] >> bit & 1)) continue;
                const bool prefix = ix.first[u] == ch;
                mark(parts[c], u, (prefix ? 1u : 0u) | (prefix && ix.loff[u + 1] - ix.loff[u] == 2 ? 2u : 0u));
            }
        });
    } else {
        Pool::Get().Run(D, [&](uint32_t c) {
            ScanNames(ix.low.data(), ix.loff.data(), ix.dchunk[c], ix.dchunk[c + 1], needle, anchor, na,
                      [&](uint32_t u, uint32_t fl) { mark(parts[c], u, fl); });
        });
    }
    size_t total = 0;
    for (const auto& v : parts) total += v.size();
    out.reserve(total);
    for (const auto& v : parts) out.insert(out.end(), v.begin(), v.end());
    return out;
}

// 符合的名稱 → 符合的節點（照編號排好、分段）。names 裡的名稱在 uflag 上要已經標好，這裡用完會清掉。
inline std::shared_ptr<Matches> Expand(const Index& ix, std::vector<uint32_t>&& names) {
    auto out = std::make_shared<Matches>();
    const uint32_t n = ix.size(), E = ix.echunks();
    out->parts.resize(E);
    size_t total = 0;
    for (const uint32_t packed : names) total += ix.pstart[(packed >> 2) + 1] - ix.pstart[packed >> 2];
    out->total = total;

    if (total >= 20000 && total >= n / 8) {
        // 符合的很多（例如只打了一個字母）：每個節點查一下自己的名稱有沒有被標記，各段平行做。
        Pool::Get().Run(E, [&](uint32_t c) {
            const uint32_t i0 = c * ix.echunk, i1 = std::min(n, (c + 1) * ix.echunk);
            uint32_t count = 0;
            for (uint32_t i = i0; i < i1; ++i) count += ix.uflag[ix.nameId[i]] & 1;
            std::vector<uint32_t>& part = out->parts[c];
            part.resize((size_t)count + 1);  // 多一格：下面不管符不符合都先寫，符合才往前走
            uint32_t k = 0;
            for (uint32_t i = i0; i < i1; ++i) {
                const uint32_t f = ix.uflag[ix.nameId[i]];
                part[k] = i << 2 | f >> 1;
                k += f & 1;
            }
            part.resize(count);
        });
    } else if (total) {
        // 符合的不多：把叫這些名稱的節點在位元圖上標出來，再照順序收成清單（順便把位元圖清回 0）。
        uint32_t wlo = 0xFFFFFFFFu, whi = 0;
        for (const uint32_t packed : names) {
            const uint32_t u = packed >> 2;
            const uint64_t pre = packed & 1 ? ~0ull : 0, exact = packed & 2 ? ~0ull : 0;
            for (uint32_t k = ix.pstart[u], e = ix.pstart[u + 1]; k < e; ++k) {
                const uint32_t id = ix.post[k], w = id >> 6;
                const uint64_t b = 1ull << (id & 63);
                ix.bitsHit[w] |= b;
                ix.bitsPre[w] |= b & pre;
                ix.bitsExact[w] |= b & exact;
                wlo = std::min(wlo, w);
                whi = std::max(whi, w);
            }
        }
        const uint32_t words = ix.echunk / 64;
        for (uint32_t w = wlo; w <= whi; ++w) {
            uint64_t x = ix.bitsHit[w];
            if (!x) continue;
            const uint64_t pre = ix.bitsPre[w], exact = ix.bitsExact[w];
            ix.bitsHit[w] = ix.bitsPre[w] = ix.bitsExact[w] = 0;
            std::vector<uint32_t>& part = out->parts[w / words];
            do {
                unsigned long b;
                _BitScanForward64(&b, x);
                x &= x - 1;
                part.push_back((w * 64 + b) << 2 | (uint32_t)(pre >> b & 1) | (uint32_t)(exact >> b & 1) << 1);
            } while (x);
        }
    }
    for (const uint32_t packed : names) ix.uflag[packed >> 2] = 0;
    if (names.size() <= 32768) {  // 留著，之後關鍵字變長時只要掃這一小批
        out->soff.reserve(names.size() + 1);
        out->soff.push_back(0);
        size_t bytes = 0;
        for (const uint32_t packed : names) bytes += ix.loff[(packed >> 2) + 1] - ix.loff[packed >> 2];
        out->sub.reserve(bytes + kLowPad);
        for (const uint32_t packed : names) {
            const uint32_t u = packed >> 2;
            out->sub.append(ix.low.data() + ix.loff[u], ix.loff[u + 1] - ix.loff[u]);  // 連後面的 \0 一起
            out->soff.push_back((uint32_t)out->sub.size());
        }
        out->sub.append(kLowPad, '\0');
        out->names = std::move(names);
        out->hasNames = true;
    }
    return out;
}

// 每段裡各節點 end 的最大值（見 Search 的 cover）。
inline void EnsureEnds(const Index& ix, Matches& m) {
    if (m.hasEnds) return;
    const uint32_t E = (uint32_t)m.parts.size();
    m.maxEnd.assign(E, 0);
    auto one = [&](uint32_t c) {
        uint32_t maxEnd = 0;
        for (const uint32_t packed : m.parts[c]) maxEnd = std::max(maxEnd, ix.end[packed >> 2]);
        m.maxEnd[c] = maxEnd;
    };
    if (m.total >= 50000) Pool::Get().Run(E, one);
    else
        for (uint32_t c = 0; c < E; ++c) one(c);
    m.hasEnds = true;
}

// 一個關鍵字符合的節點。最近搜過的會記住：退格、重打、或前面的關鍵字沒變時不用重找。
inline std::shared_ptr<Matches> TermMatches(const Index& ix, const std::string& needle) {
    auto& cache = ix.cache;
    for (size_t i = 0; i < cache.size(); ++i)
        if (cache[i].first == needle) {
            std::rotate(cache.begin(), cache.begin() + i, cache.begin() + i + 1);  // 移到最前面
            return cache[0].second;
        }
    auto m = Expand(ix, MatchNames(ix, needle));
    cache.insert(cache.begin(), {needle, m});
    size_t kept = 0;  // 最多記 16 個關鍵字、合計 300 萬筆（約 12 MB）
    for (size_t i = 0; i < cache.size(); ++i) {
        kept += cache[i].second->total;
        if (i > 0 && (i >= 16 || kept > 3'000'000)) {
            cache.resize(i);
            break;
        }
    }
    return m;
}

struct Hit {
    uint32_t id;
    float score;
};
inline bool Better(const Hit& x, const Hit& y) { return x.score != y.score ? x.score > y.score : x.id < y.id; }

// 每個關鍵字都要出現在路徑上，且項目本身的名稱至少符合一個。
// 排序加分：boostRoot（目前所在的資料夾）底下的 +30；favRoots（釘選資料夾）底下的 +20。
// top：分數最高的 limit 筆，由高到低；total：一共有幾筆符合。
inline void Search(const Index& ix, const std::vector<std::wstring>& terms, uint32_t boostRoot,
                   const std::vector<uint32_t>& favRoots, size_t limit, std::vector<Hit>& top, size_t& total) {
    top.clear();
    total = 0;
    const int nt = (int)terms.size();
    if (nt == 0 || nt > 8 || limit == 0 || ix.size() == 0) return;
    std::shared_ptr<Matches> m[8];
    size_t candidates = 0;
    for (int t = 0; t < nt; ++t) {
        m[t] = TermMatches(ix, Utf8(terms[t]));
        candidates += m[t]->total;
    }
    const uint32_t E = ix.echunks();
    // cover[t][c]：關鍵字 t 在第 c 段之前符合的節點裡，子樹延伸到最遠的位置。
    // 節點 i 有祖先符合關鍵字 t ⇔ 編號比 i 小且符合 t 的節點當中，有一個的子樹範圍超過 i。
    // 只有一個關鍵字時用不到（符合的節點自己就滿足了）。
    std::vector<uint32_t> cover;
    if (nt > 1) {
        cover.assign((size_t)nt * (E + 1), 0);
        for (int t = 0; t < nt; ++t) {
            EnsureEnds(ix, *m[t]);
            for (uint32_t c = 0; c < E; ++c) cover[(size_t)t * (E + 1) + c + 1] = std::max(cover[(size_t)t * (E + 1) + c], m[t]->maxEnd[c]);
        }
    }
    // 釘選資料夾的範圍，排好並去掉被別的釘選資料夾包住的
    std::vector<std::pair<uint32_t, uint32_t>> fav;
    for (uint32_t f : favRoots)
        if (f < ix.size()) fav.push_back({f, ix.end[f]});
    std::sort(fav.begin(), fav.end());
    {
        size_t k = 0;
        for (size_t i = 0; i < fav.size(); ++i)
            if (k == 0 || fav[i].first >= fav[k - 1].second) fav[k++] = fav[i];
        fav.resize(k);
    }
    const uint32_t boostEnd = boostRoot < ix.size() ? ix.end[boostRoot] : 0;

    // 最好的 limit 筆。節點是照編號由小到大送進來的，所以同分時先來的優先。
    struct Best {
        std::vector<Hit> v;
        size_t count = 0, fi = 0;
        float thr = 0;
        bool full = false;  // v 裡已經有 limit 筆分數不低於 thr 的：之後分數不超過 thr 的不用留
    };
    // 節點 i 符合了：own / pre / exact 的第 t 個位元是關鍵字 t 的「名稱包含／以它開頭／完全相同」。
    auto add = [&](Best& best, uint32_t i, uint32_t own, uint32_t pre, uint32_t exact) {
        ++best.count;
        while (best.fi < fav.size() && fav[best.fi].second <= i) ++best.fi;
        const bool inBoost = i > boostRoot && i < boostEnd, inFav = best.fi < fav.size() && i > fav[best.fi].first;
        float s = ix.rank[i] + (inBoost ? 30.0f : 0.0f) + (inFav ? 20.0f : 0.0f);
        for (int t = 0; t < nt; ++t) {
            if (!(own >> t & 1)) continue;
            s += 15.0f;
            if (pre >> t & 1) s += 10.0f;
            if (exact >> t & 1) s += 40.0f;
        }
        if (own >> (nt - 1) & 1) s += 40.0f;       // 最後一個關鍵字通常就是要找的東西
        if (best.full && s <= best.thr) return;  // 同分的話編號小的優先，而後面來的編號一定比較大
        best.v.push_back({i, s});
        if (best.v.size() >= limit * 2) {
            std::nth_element(best.v.begin(), best.v.begin() + (limit - 1), best.v.end(), Better);
            best.v.resize(limit);
            best.thr = best.v[limit - 1].score;
            best.full = true;
        }
    };
    auto combine = [&](uint32_t c, Best& best) {
        best.fi = 0;
        if (nt == 1) {
            for (const uint32_t packed : m[0]->parts[c])
                if ((packed >> 2) != boostRoot) add(best, packed >> 2, 1, packed & 1, packed >> 1 & 1);
            return;
        }
        const uint32_t *p[8], *e[8];
        uint32_t cov[8];
        for (int t = 0; t < nt; ++t) {
            const std::vector<uint32_t>& part = m[t]->parts[c];
            p[t] = part.data();
            e[t] = part.data() + part.size();
            cov[t] = cover[(size_t)t * (E + 1) + c];
        }
        for (;;) {
            uint32_t i = NONE;
            for (int t = 0; t < nt; ++t)
                if (p[t] != e[t]) i = std::min(i, *p[t] >> 2);
            if (i == NONE) break;
            uint32_t own = 0, pre = 0, exact = 0;
            for (int t = 0; t < nt; ++t)
                if (p[t] != e[t] && (*p[t] >> 2) == i) {
                    own |= 1u << t;
                    pre |= (*p[t] & 1u) << t;
                    exact |= ((*p[t] >> 1) & 1u) << t;
                    ++p[t];
                }
            bool all = true;
            for (int t = 0; t < nt; ++t)
                if (!(own >> t & 1) && cov[t] <= i) all = false;
            const uint32_t en = ix.end[i];
            for (int t = 0; t < nt; ++t)
                if (own >> t & 1) cov[t] = std::max(cov[t], en);
            if (all && i != boostRoot) add(best, i, own, pre, exact);
        }
    };
    if (candidates >= 50000) {
        std::vector<Best> parts(E);
        Pool::Get().Run(E, [&](uint32_t c) { combine(c, parts[c]); });
        for (const Best& b : parts) {
            total += b.count;
            top.insert(top.end(), b.v.begin(), b.v.end());
        }
    } else {
        Best best;
        best.v.reserve(std::min<size_t>(candidates, limit * 2));
        for (uint32_t c = 0; c < E; ++c) combine(c, best);
        total = best.count;
        top = std::move(best.v);
    }
    if (top.size() > limit) {
        std::nth_element(top.begin(), top.begin() + limit, top.end(), Better);
        top.resize(limit);
    }
    std::sort(top.begin(), top.end(), Better);
}

}  // namespace fjx
