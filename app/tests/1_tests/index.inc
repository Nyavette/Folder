// 搜尋的對照組：用最直接的寫法（每個名稱逐一比對，再沿著父節點把結果往下傳）重算一次。
// 慢，但一眼看得出對不對；Search 的結果要和它完全一樣。
void SlowSearch(const Index& ix, const std::vector<std::wstring>& low, const std::vector<float>& frec, const std::vector<std::wstring>& terms,
                uint32_t boostRoot, const std::vector<uint32_t>& favRoots, std::vector<Hit>& hits) {
    const uint32_t n = ix.size();
    const int nt = (int)terms.size();
    const uint8_t full = uint8_t((1u << nt) - 1);
    enum : uint8_t { IN_BOOST = 1, IN_FAV = 2 };
    std::vector<uint8_t> cum(n), under(n), fav(n, 0), depth(n, 0);
    for (uint32_t f : favRoots) fav[f] = 1;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t p = ix.parent[i];
        if (p != NONE) depth[i] = (uint8_t)std::min(255, depth[p] + 1);
        const std::wstring& nm = low[i];
        uint8_t own = 0;
        for (int t = 0; t < nt; ++t)
            if (nm.find(terms[t]) != nm.npos) own |= uint8_t(1u << t);
        const uint8_t c = own | (p != NONE ? cum[p] : 0);
        cum[i] = c;
        const uint8_t above = p != NONE ? under[p] : 0;
        under[i] = above | (i == boostRoot ? IN_BOOST : 0) | (fav[i] ? IN_FAV : 0);
        if (c != full || !own || i == boostRoot) continue;
        float s = frec[i] + (0.0f - depth[i] * 2.0f - (uint32_t)nm.size() * 0.3f) + ((above & IN_BOOST) ? 30.0f : 0.0f) +
                  ((above & IN_FAV) ? 20.0f : 0.0f);
        for (int t = 0; t < nt; ++t) {
            if (!(own & (1u << t))) continue;
            s += 15.0f;
            if (nm.size() >= terms[t].size() && nm.compare(0, terms[t].size(), terms[t]) == 0) s += 10.0f;
            if (nm == terms[t]) s += 40.0f;
        }
        if (own & (1u << (nt - 1))) s += 40.0f;
        hits.push_back({i, s});
    }
    std::sort(hits.begin(), hits.end(), Better);
}

// 用同一次真實磁碟掃描驗證索引、搜尋和快取。列清單時不會執行任何案例。
void IndexCases(SelfSuite& suite, const std::wstring& dir) {
    std::shared_ptr<Index> index;
    uint32_t ids[3]{NONE, NONE, NONE};
    FJ_CASE("index contains file and folder under file root", {
        WriteAll(dir + L"\\File10.txt", "x");
        WriteAll(dir + L"\\file2.txt", "xx");
        CreateDirectoryW((dir + L"\\zeta").c_str(), nullptr);
        std::atomic<uint32_t> counter{0};
        CrawlOptions opt;
        opt.threads = 4;
        opt.fileRoots.insert(Lower(dir));
        index = Crawl(counter, opt);
        if (!index) return false;
        ids[0] = Resolve(*index, dir + L"\\file2.txt");
        ids[1] = Resolve(*index, dir + L"\\zeta");
        ids[2] = Resolve(*index, dir + L"\\nope");
        return ids[0] != NONE && ids[1] != NONE && ids[2] == NONE;
    });
    if (!suite.listing && (!index || index->size() < 4)) return;
    FJ_CASE("index flags", {
        return ids[0] != NONE && ids[1] != NONE && !index->isDir(ids[0]) && index->isDir(ids[1]);
    });
    FJ_CASE("search by folder + file term finds exactly the file", {
        std::vector<Hit> hits;
        size_t found = 0;
        Search(*index, SplitLower(NameOf(dir) + L" file2", L" "), NONE, {}, 500, hits, found);
        return found == 1 && hits.size() == 1 && hits[0].id == ids[0];
    });
    // 快取放在子目錄，避免改變改名測試所在目錄的檔案數。
    const auto cachePath = dir + L"\\zeta\\ix.bin";
    FJ_CASE("index save/load round trip", {
        auto back = SaveIndex(*index, cachePath) ? LoadIndex(cachePath) : nullptr;
        return back && ids[0] != NONE && back->size() == index->size() && back->path(ids[0]) == index->path(ids[0]);
    });
    FJ_CASE("warm index finds renamed file and drops old name", {
        const auto oldPath = dir + L"\\file2.txt", newPath = dir + L"\\改名後的檔案.txt";
        if (!MoveFileW(oldPath.c_str(), newPath.c_str())) return false;
        auto back = LoadIndex(cachePath, {Lower(dir)});
        if (!MoveFileW(newPath.c_str(), oldPath.c_str()) || !back) return false;
        std::vector<Hit> hits;
        size_t found = 0;
        Search(*back, SplitLower(NameOf(dir) + L" 改名後的檔案", L" "), NONE, {}, 500, hits, found);
        if (found != 1 || hits.size() != 1 || Lower(back->path(hits[0].id)) != Lower(newPath)) return false;
        Search(*back, SplitLower(NameOf(dir) + L" file2", L" "), NONE, {}, 500, hits, found);
        return found == 0 && hits.empty();
    });
    const uint32_t n = index ? index->size() : 0;
    std::vector<std::wstring> low(n);
    FJ_CASE("every sampled path resolves back to its node", {
        Index& ix = *index;
        for (uint32_t i = 0; i < n; ++i) low[i] = Lower(std::wstring(ix.name(i)));

        // 路徑 → 編號
        bool resolves = true;
        for (uint32_t i = 0; i < n; i += std::max<uint32_t>(1, n / 3000)) {
            const uint32_t r = Resolve(ix, ix.path(i));
            resolves = resolves && r != NONE && Lower(ix.path(r)) == Lower(ix.path(i));
        }
        return resolves;
    });

    uint32_t boost = NONE;
    std::vector<uint32_t> favs;
    std::vector<float> frec(n, 0.0f);
    const wchar_t* const queries[] = {L"a", L"e", L"s", L"er", L"sys", L"users", L"windows", L"program files", L"s a", L"a s",
                                      L"pro win", L"x64 debug", L"測試", L"測", L"file2", L"FILE10.txt", L".txt", L"zzqqxxyy",
                                      L"a a", L"a b c d e f g h", L"system32 dr", L"c: users", L"d: s", L"data local temp"};
    // Search 的結果（前 500 筆與總數）和對照組一樣嗎
    auto agrees = [&](const std::vector<std::wstring>& terms) {
        Index& ix = *index;
        std::vector<Hit> want, got;
        size_t found = 0;
        SlowSearch(ix, low, frec, terms, boost, favs, want);
        Search(ix, terms, boost, favs, 500, got, found);
        bool ok = found == want.size() && got.size() == std::min<size_t>(500, want.size());
        for (size_t i = 0; ok && i < got.size(); ++i) ok = got[i].id == want[i].id && got[i].score == want[i].score;
        return ok;
    };
    bool cached = true;
    FJ_CASE("search matches the reference implementation", {
        Index& ix = *index;
        // 加權用的資料：目前資料夾、幾個釘選資料夾（故意有巢狀的）、幾個使用頻率
        boost = Resolve(ix, dir);
        for (uint32_t i = 1; i < n && favs.size() < 8; i += n / 9 + 1) {
            const uint32_t d = ix.isDir(i) ? i : ix.parent[i];
            if (d == NONE) continue;
            favs.push_back(d);
            if (ix.parent[d] != NONE && favs.size() % 2) favs.push_back(ix.parent[d]);
        }
        {
            std::vector<std::pair<uint32_t, float>> v;
            for (uint32_t i = 0; i < n; i += n / 500 + 1) v.push_back({i, frec[i] = float(i % 37) + 0.5f});
            v.push_back({v[3].first, frec[v[3].first] = 77.0f});  // 同一個節點設兩次：以後面的為準
            ix.SetFrec({{0, 5.0f}});                              // 先設一次別的，確認重設時會還原
            ix.SetFrec(v);
        }
        bool same = true;
        std::wstring bad;
        for (const wchar_t* q : queries) {
            const auto terms = SplitLower(std::wstring(q) + (q[0] == L'f' ? L" " + NameOf(dir) : L""), L" ");
            const bool ok = agrees(terms);
            if (!ok && bad.empty()) bad = q;
            same = same && ok;
            cached = cached && agrees(terms);  // 第二次走的是快取
        }
        if (!bad.empty()) suite.detail = " (first mismatch: " + U8(bad) + ")";
        return same;
    });
    FJ_CASE("repeated search (cached terms) gives the same result", {
        return cached;
    });

    FJ_CASE("typing a query one character at a time matches the reference", {
        Index& ix = *index;
        // 一個字一個字打：後面的字是從前一次符合的名稱裡再篩出來的，結果要和從頭找一樣
        bool typing = true;
        for (const wchar_t* w : {L"system32", L"program files", L"測試 a", L"file10.txt", L"appdata roaming", L"x64"}) {
            ix.cache.clear();
            const std::wstring word = w;
            for (size_t len = 1; len <= word.size() && typing; ++len) typing = agrees(SplitLower(word.substr(0, len), L" "));
        }
        ix.SetFrec({});
        return typing;
    });

    FJ_CASE("rebuilding from shuffled, non-deduplicated nodes gives the same index", {
        Index& ix = *index;
        // 節點順序打亂、名稱不去重複地重建一次（舊版索引檔就是這樣的資料），結果要一樣
        RawNodes raw;
        raw.parent.resize(n);
        raw.off.resize(n);
        raw.len.resize(n);
        raw.flags.resize(n);
        for (uint32_t i = 0; i < n; ++i) {  // 節點 i 放到 n-1-i：子節點反而排在父節點前面
            const uint32_t k = n - 1 - i;
            const auto nm = ix.name(i);
            raw.parent[k] = ix.parent[i] == NONE ? NONE : n - 1 - ix.parent[i];
            raw.off[k] = (uint32_t)raw.buf.size();
            raw.len[k] = (uint16_t)nm.size();
            raw.flags[k] = ix.flags[i];
            raw.buf.append(nm);
        }
        const auto re = Build(raw);
        bool rebuilt = re && re->size() == n && re->unique() == ix.unique();
        for (const wchar_t* q : {L"sys", L"users", L"program files", L"測試", L"x64 debug"}) {
            if (!rebuilt) break;
            const auto terms = SplitLower(q, L" ");
            std::vector<Hit> a, b;
            size_t fa = 0, fb = 0;
            Search(ix, terms, NONE, {}, 100000, a, fa);
            Search(*re, terms, NONE, {}, 100000, b, fb);
            std::vector<std::wstring> pa, pb;
            for (const Hit& h : a) pa.push_back(ix.path(h.id));
            for (const Hit& h : b) pb.push_back(re->path(h.id));
            std::sort(pa.begin(), pa.end());
            std::sort(pb.begin(), pb.end());
            rebuilt = fa == fb && pa == pb;
        }
        return rebuilt;
    });
}
