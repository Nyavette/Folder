# Folder 開發指南

使用 Windows、Visual Studio C++ 建置工具、Windows SDK、Python 3.10 以上、Git 和 Windows PowerShell。以下命令均在專案根目錄執行。

## 建置與測試

每批修改完成後，代理須依序建置開發版、執行測試、驗證修改項目，再完成正式版建置與狀態核對。

```bat
app\scripts\build.bat dev
python app/tests/main.py once
```

第 0 組每次執行，第 1、3、7 組分別在上次全數通過後滿 1、3、7 天執行。未到期、失敗或未完整執行時，保留原通過時間。將 `once` 換成 `check` 可檢查測試結構，`list` 可列出案例，`watch` 可監看存檔。

原生案例用 `FJ_CASE` 登記在對應組的 `.inc` 檔。測試使用獨立的 `--demo` 執行個體，不接管檔案總管。自訂效能測試資料放在 `app/tests/1_tests/bench-dirs.local.txt` 和 `bench-terms.local.txt`，不要提交本機路徑、搜尋字或測試結果。

## 正式版更新

依完整路徑確認本專案的 `bin\fm.exe` 是否正在執行。

- 未執行時，執行 `app\scripts\build.bat fm`，確認執行檔已更新，保持程式關閉。
- 已執行時，先等檔案操作、重新命名及索引工作結束。記錄程序 ID、各主視窗的標題、位置和顯示狀態，以及每個視窗的分頁順序、完整路徑和作用中分頁。

目前的單一主視窗版本可用 `python app/scripts/release.py` 協助更新，需先建置開發版並安裝 `pywin32` 和 `psutil`。腳本會隱藏視窗並保存快照，呼叫 `build.bat fm`，等待程式自行重啟，再比對分頁。快照存於 `obj/`，請勿提交。

編譯失敗時保留原程序，修正後重試。不要強制終止程序。確認舊程序已退出、新程序已載入新版，並逐一核對視窗及分頁。若有差異，依快照還原後再核對。回報測試結果、實際核對的視窗與分頁數，以及任何未恢復的狀態。
