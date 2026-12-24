<h1 align="center"><img src="../assets/fm.png" width="88" alt="Folder"><br>Folder</h1>
<p align="center"><strong>中文</strong> · <a href="../../README.md">English</a></p>

<p align="center">Windows 多分頁檔案管理器。釘選常用資料夾，跨磁碟搜尋檔案。</p>

<p align="center"><a href="https://github.com/Nyavette/Folder/releases/latest/download/Folder.exe"><strong>下載 Windows x64 版 Folder.exe</strong></a></p>

<p align="center"><kbd>Alt</kbd> + <kbd>&#96;</kbd> 顯示或隱藏 Folder　·　<kbd>Ctrl</kbd> + <kbd>F</kbd> 搜尋目前資料夾　·　<kbd>Ctrl</kbd> + <kbd>L</kbd> 切回全域搜尋</p>

## 設為預設檔案管理器

點選左下角的「設定」，開啟「設為預設檔案管理器」。之後開啟資料夾或磁碟機時，Windows 會使用 Folder。按 <kbd>Win</kbd> + <kbd>E</kbd> 也能直接開啟 Folder。

**搬移或刪除 Folder 前，請先關閉這個選項**，讓 Windows 恢復使用檔案總管。

## 在 Windows 上編譯

安裝 Visual Studio C++ 建置工具與 Windows SDK 後，在專案根目錄執行下列指令。

```powershell
.\app\scripts\build.bat fm
```

開啟 `bin\fm.exe`。關閉視窗後，Folder 會留在系統匣。若想先試用並保留 Windows 原有設定，可執行 `bin\fm.exe --demo`。

[開發與測試說明](../../AGENTS.md) · [MIT 授權](../../LICENSE)
