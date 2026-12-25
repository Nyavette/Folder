// 每次都跑。列清單時只登記案例，不建立檔案或 Shell 物件。
void FileCases(SelfSuite& suite, const std::wstring& dir) {
    FJ_CASE("local folder link", {
        std::wstring p = L"file:///D:/Example/Folder";
        NormalizeOpenPath(p);
        return p == LR"(D:\Example\Folder)";
    });
    FJ_CASE("UTF-8 folder link decoded once", {
        std::wstring p = L"FILE://localhost/C:/%E6%B8%AC%E8%A9%A6%20%23%2520#part";
        NormalizeOpenPath(p);
        return p == LR"(C:\測試 #%20)";
    });
    FJ_CASE("UNC folder link", {
        std::wstring p = L"file://server/share/a%20b";
        NormalizeOpenPath(p);
        return p == LR"(\\server\share\a b)";
    });
    FJ_CASE("escaped file path", {
        std::wstring escaped = LR"(C:\\Users\\Example\\Temp\\c.png)";
        NormalizeOpenPath(escaped);
        return escaped == LR"(C:\Users\Example\Temp\c.png)";
    });
    FJ_CASE("escaped UNC path", {
        std::wstring unc = LR"(\\\\server\\share\\folder)";
        NormalizeOpenPath(unc);
        return unc == LR"(\\server\share\folder)";
    });
    std::vector<Item> items;
    FJ_CASE("LoadDir lists 3 files + 1 folder", {
        WriteAll(dir + L"\\測試 a.txt", "hello");
        WriteAll(dir + L"\\File10.txt", "x");
        WriteAll(dir + L"\\file2.txt", "xx");
        CreateDirectoryW((dir + L"\\zeta").c_str(), nullptr);
        return LoadDir(dir, items) && items.size() == 4;
    });
    FJ_CASE("sort: folders first, natural order (file2 < File10)", {
        SortItems(items, {});
        return items.size() == 4 && items[0].name == L"zeta" && items[1].name == L"file2.txt" && items[2].name == L"File10.txt";
    });
    FJ_CASE("sort by size descending", {
        SortItems(items, {2, true});
        return items.size() == 4 && items[1].name == L"測試 a.txt";
    });
    std::wstring nf;
    FJ_CASE("new folder created", {
        nf = OpNewFolder(dir);
        return !nf.empty() && PathIsDirectoryW(nf.c_str());
    });
    FJ_CASE("second new folder gets a distinct name", {
        return OpNewFolder(dir) == dir + L"\\新增資料夾 (2)";
    });
    FJ_CASE("data object for drag/copy", {
        const auto b = dir + L"\\測試 b.txt";
        WriteAll(b, "hello");
        return DataObjectFor({b, nf}) != nullptr;
    });
    FJ_CASE("ParentOf/NameOf/Trim", {
        return ParentOf(L"D:\\a\\b") == L"D:\\a" && ParentOf(L"D:\\a") == L"D:\\" && ParentOf(L"D:\\").empty() &&
               NameOf(L"D:\\a\\b\\") == L"b" && Trim(L"D:") == L"D:\\";
    });
}
