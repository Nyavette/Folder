// 隱藏的清單使用實際項目座標，驗證拖放命中與 Shell 的檔案操作。
bool SelfTestDrop(const std::wstring& dir, bool grid, bool pins = false) {
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES};
    InitCommonControlsEx(&icc);
    auto inst = GetModuleHandleW(nullptr);
    HWND host = CreateWindowW(L"STATIC", L"", WS_POPUP, 0, 0, 600, 400, nullptr, nullptr, inst, nullptr);
    HWND list = g.list = MakeList(host, inst, grid);
    MoveWindow(list, 160, 0, 440, 400, FALSE);
    const auto dest = dir + (pins ? L"\\pin" : L"\\list") + (grid ? L"-grid" : L"-rows");
    const auto a = dir + L"\\one.png", b = dir + L"\\two.png";
    CreateDirectoryW(dest.c_str(), nullptr);
    WriteAll(a, "one");
    WriteAll(b, "two");
    g.items.resize(3);
    g.items[0].name = L"test";
    g.items[0].path = dest;
    g.items[0].dir = true;
    g.items[1].path = a;
    g.items[2].path = b;
    ListView_SetItemCount(list, 3);
    ListView_SetItemState(list, 1, LVIS_SELECTED, LVIS_SELECTED);
    ListView_SetItemState(list, 2, LVIS_SELECTED, LVIS_SELECTED);
    auto obj = DataObjectFor(SelectedPaths());
    auto drop = Microsoft::WRL::Make<FolderDrop>(pins ? host : list, pins);
    if (pins) {
        g.pins.push_back({L"test", dest, false});
        g.zones.push_back({{8, 10, 148, 42}, Z_NAV, 1, dest});
        g.zones.push_back({{8, 44, 148, 76}, Z_NAV, 0, dest});
    }
    auto point = [&](int i) {
        RECT r{};
        if (pins) r = g.zones[i].rc;
        else ListView_GetItemRect(list, i, &r, grid ? LVIR_ICON : LVIR_BOUNDS);
        POINT p{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
        if (!pins && !grid) p.x = r.left + S(12);
        ClientToScreen(pins ? host : list, &p);
        return POINTL{p.x, p.y};
    };
    const DWORD allowed = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
    DWORD effect = allowed;
    bool ok = !!obj;
    for (auto source : {DataObjectFor({dest}), DataObjectFor({dir})}) {
        effect = allowed;
        drop->DragEnter(source.Get(), MK_LBUTTON, point(0), &effect);
        ok &= source && !effect && g.dropFolder == -1 && g.dropPin == -1;
        drop->DragLeave();
    }
    if (!pins) {
        POINTL blank = point(0);
        blank.x += grid ? ThumbSize().cx / 2 + S(8) : 300;
        effect = allowed;
        drop->DragEnter(obj.Get(), MK_LBUTTON, point(0), &effect);
        ok &= effect != 0;
        drop->DragOver(MK_LBUTTON, blank, &effect);
        ok &= !effect && g.dropFolder == -1;
        effect = allowed;
        drop->Drop(obj.Get(), 0, blank, &effect);
        ok &= !effect && PathFileExistsW(a.c_str()) && PathFileExistsW(b.c_str());
    }
    effect = allowed;
    drop->DragEnter(obj.Get(), MK_LBUTTON, point(1), &effect);
    ok &= !effect;
    if (pins) ok &= SUCCEEDED(RegisterDragDrop(host, drop.Get()));
    effect = allowed;
    DWORD keys = grid ? MK_CONTROL : 0;
    drop->DragOver(keys | MK_LBUTTON, point(0), &effect);
    ok &= effect == (grid ? DROPEFFECT_COPY : DROPEFFECT_MOVE);
    effect = allowed;
    ok &= SUCCEEDED(drop->Drop(obj.Get(), keys, point(0), &effect));
    ok &= ReadAll(dest + L"\\one.png") == "one" && ReadAll(dest + L"\\two.png") == "two" &&
          !!PathFileExistsW(a.c_str()) == grid && !!PathFileExistsW(b.c_str()) == grid && g.dropFolder == -1;
    if (pins) {
        ok &= g.dropPin == -1;
        RevokeDragDrop(host);
        g.pins.clear();
        g.zones.clear();
    }
    RevokeDragDrop(list);
    DestroyWindow(host);
    if (grid) ImageList_Destroy(g.thumbIml);
    g.items.clear();
    g.list = nullptr;
    return ok;
}

void ShellCases(SelfSuite& suite, const std::wstring& dir) {
    const std::wstring root = dir + L"\\operations", a = root + L"\\測試 a.txt", b = root + L"\\測試 b.txt";
    std::wstring nf;
    FJ_CASE("rename", {
        if (!CreateDirectoryW(root.c_str(), nullptr)) return false;
        WriteAll(a, "hello");
        return OpRename(a, L"測試 b.txt", true) && PathFileExistsW(b.c_str()) && !PathFileExistsW(a.c_str());
    });
    FJ_CASE("delete to recycle bin", {
        nf = OpNewFolder(root);
        return !nf.empty() && OpDelete({b, nf}, true) && !PathFileExistsW(b.c_str()) && !PathIsDirectoryW(nf.c_str());
    });
    FJ_CASE("restore from recycle bin", {
        return RestoreFromRecycleBin({b, nf}) == 2 && PathFileExistsW(b.c_str()) && PathIsDirectoryW(nf.c_str()) && ReadAll(b) == "hello";
    });
    FJ_CASE("rows: move two files into folder", { return SelfTestDrop(dir, false); });
    FJ_CASE("grid: Ctrl-drop copies two files", { return SelfTestDrop(dir, true); });
    FJ_CASE("pin: move two files", { return SelfTestDrop(dir, false, true); });
    FJ_CASE("pin: Ctrl-drop copies two files", { return SelfTestDrop(dir, true, true); });
}

void BackgroundDeleteCase(SelfSuite& suite, const std::wstring& root) {
    FJ_CASE("background delete and undo after navigation", {
        const auto inst = GetModuleHandleW(nullptr);
        WNDCLASSW wc{};
        wc.hInstance = inst;
        wc.lpfnWndProc = WndProc;
        wc.lpszClassName = L"FolderDeleteCheck";
        const auto other = root + L"\\other", target = root + L"\\sample.txt";
        if (!RegisterClassW(&wc) || !CreateDirectoryW(other.c_str(), nullptr) || PathFileExistsW(target.c_str())) return false;
        g.dataDir = root;
        HWND host = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 800, 600, nullptr, nullptr, inst, nullptr);
        if (!host) return false;
        g.tabs.emplace_back();
        DoLayout();
        WriteAll(target, "sample");
        bool ok = Navigate(root);
        StartDelete({target}, false);
        ok &= activeDeletes && Navigate(other) && IsWindowEnabled(g.wnd);
        MSG msg;
        while (activeDeletes && GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
        ok &= g.dir == other && !PathFileExistsW(target.c_str()) && !g_undoDeletes.empty();
        UndoDelete();
        ok &= g.dir == other && ReadAll(target) == "sample";
        DestroyWindow(host);
        return ok;
    });
}
