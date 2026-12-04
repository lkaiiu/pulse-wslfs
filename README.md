# pulse-wslfs

Pulse 文件管理器的 WSL 文件系统扩展 · WSL filesystem extension for Pulse

把本机已注册的 WSL 发行版挂载成 Pulse 的虚拟文件系统：浏览目录、复制到宿主机、从宿主机粘贴进去。

Mounts the WSL distributions registered on your machine as Pulse virtual filesystems: browse
directories, copy files out to Windows, and paste files in.

## 功能 · Features

- 发行版列表活读注册表（`HKCU\Software\Microsoft\Windows\CurrentVersion\Lxss`），新装的发行版重启 Pulse 后出现
  The distribution list is read live from the registry; a newly installed distribution appears after a Pulse restart.
- 每个发行版一个 VFS 提供者，走 `\\wsl.localhost\<name>`（9P）
  One VFS provider per distribution over the 9P share.
- 双向复制、目录创建、重命名、删除
  Two-way copy, mkdir, rename, delete.
- `.vhdx` 在文件列表里有角标；发行版所在的文件夹才显示发行版列（插件设置里可关掉这一列），右键「打开对应的 WSL 发行版」直接进入所属发行版
  `.vhdx` files carry an icon badge; the distribution column shows only in a folder that holds a
  distribution's virtual disk (and can be switched off on the plugin's settings page), and the
  context command opens the owning distribution.
- 底栏常驻项「WSL 发行版」，一个直接进、多个弹选择器
  A status-bar item opens the distribution directly, or shows a picker when there are several.

## 需要注意 · Caveat

删除和覆盖直接落盘，不经过 Pulse 的暂存流程，因而是**不可撤销**的。

Deletions and overwrites are written straight to disk and are **not undoable**. Staging a deletion
would hold a second copy of the same bytes until the next operation, which for multi-gigabyte
images or vhdx files silently costs the same space twice inside the distribution.

## 构建 · Build

需要 Pulse 源码树里的 SDK（`sdk/native`，preview 3）与 VS Build Tools（C++ 工作负载）。

Build against the SDK in a Pulse source tree plus VS Build Tools:

```powershell
python tools/extensions/pulse_ext.py --json build <this repo> --config Release
python tools/extensions/pulse_ext.py --json native-manifest manifest.json `
    --library build/com_lkaiiu_pulse_wslfs.dll --output build/manifest.json
python tools/extensions/pulse_ext.py --json pack build/manifest.json `
    --output build/com.lkaiiu.pulse.wslfs.pulse-ext
```

`CMakeLists.txt` 里的 `PULSE_SDK_INCLUDE` 指向你的 Pulse 源码树：

```cmake
set(PULSE_SDK_INCLUDE "D:/path/to/pulse/sdk/native/include" CACHE PATH "")
```

## 许可 · License

MIT，见 LICENSE。
