# Folder

Windows 多分頁檔案管理器。釘選常用資料夾，快速搜尋目前資料夾或整顆磁碟。

[MIT 授權](LICENSE)

將 `fm.exe` 放在固定位置，雙擊即可使用。關閉視窗後會留在系統匣，按 <kbd>Alt</kbd> + <kbd>`</kbd> 可叫出或隱藏視窗。

點左下角「設定」，開啟「設為預設檔案管理器」，就能用 Folder 開啟資料夾、磁碟機及 Win + E。關閉開關即可還原 Windows 檔案總管。**搬移或刪除 `fm.exe` 前，請先關閉「設為預設檔案管理器」，否則資料夾和 Win + E 可能無法開啟。**

## 自行編譯

安裝 Visual Studio C++ 建置工具與 Windows SDK，在專案根目錄執行 `app\scripts\build.bat fm`，輸出為 `bin\fm.exe`。可加上 `--demo` 試用，保留檔案總管原有行為。

[開發與測試說明](AGENTS.md)
