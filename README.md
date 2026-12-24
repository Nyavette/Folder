<h1 align="center"><img src="app/assets/fm.png" width="88" alt="Folder"><br>Folder</h1>
<p align="center"><a href="app/docs/README.cn.md">中文</a> · <strong>English</strong></p>

<p align="center">A tabbed file manager for Windows. Pin your favorite folders and search across drives.</p>

<p align="center"><a href="https://github.com/Nyavette/Folder/releases/latest/download/Floder.exe"><strong>Download Floder.exe for Windows x64</strong></a></p>

<p align="center"><kbd>Alt</kbd> + <kbd>&#96;</kbd> Show or hide Folder　·　<kbd>Ctrl</kbd> + <kbd>F</kbd> Search this folder　·　<kbd>Ctrl</kbd> + <kbd>L</kbd> Switch to global search</p>

## Set Folder as your default file manager

Open **Settings** in the lower-left corner and turn on **Set as default file manager**. Windows will open folders and drives in Folder. Press <kbd>Win</kbd> + <kbd>E</kbd> to open Folder directly.

**Before moving or deleting Folder, turn this setting off** to restore File Explorer.

## Build on Windows

Install Visual Studio C++ Build Tools and the Windows SDK. From the repository root, run

```powershell
.\app\scripts\build.bat fm
```

Run `bin\fm.exe`. Closing the window keeps Folder in the system tray. To try it without changing Windows settings, run `bin\fm.exe --demo`.

[Build and test guide](AGENTS.md) · [MIT License](LICENSE)
