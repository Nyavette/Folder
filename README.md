<h1 align="center"><img src="app/assets/fm.png" width="88" alt="Folder"><br>Folder</h1>
<p align="center"><a href="app/docs/README.cn.md">中文</a> · <strong>English</strong></p>

<p align="center">A tabbed file manager for Windows. Pin your favorite folders and search across drives.</p>

<p align="center"><kbd>Alt</kbd> + <kbd>&#96;</kbd> Show or hide Folder　·　<kbd>Ctrl</kbd> + <kbd>F</kbd> Search this folder　·　<kbd>Ctrl</kbd> + <kbd>L</kbd> Search all drives</p>

## Build on Windows

Install Visual Studio C++ Build Tools and the Windows SDK. From the repository root, run

```powershell
.\app\scripts\build.bat fm
```

Run `bin\fm.exe`. Closing the window keeps Folder in the system tray. To try it without changing Windows settings, run `bin\fm.exe --demo`.

## Open folders with Folder

In Settings (設定), turn on **設為預設檔案管理器** to open folders, drives and <kbd>Win</kbd> + <kbd>E</kbd> in Folder. **Turn this off before moving or deleting `fm.exe`** to restore File Explorer.

[Build and test guide](AGENTS.md) · [MIT License](LICENSE)
