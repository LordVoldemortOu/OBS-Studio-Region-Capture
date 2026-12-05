# obs-region-capture

OBS Studio「绿框区域录屏采集」源插件。全屏半透明绿框拖拽框选区域，确认后 OBS 只采集该区域画面，
且**绿框永远不会进入录制画面**。支持**跨屏框选**。

- 源 ID：`region_capture`（显示名：**区域捕捉**）
- 热键 ID：`RegionCapture.SelectRegion`
- 平台：Windows 10/11 x64，OBS Studio 32.2.2（自带 Qt6）
- 许可证：GPL-2.0（见 `COPYING`）

> ⚠️ **从早期版本升级**：项目曾用名 `obs-ocam-region-capture`（源 ID `ocam_region_capture`）。
> 源 ID 变更后旧场景里的旧源会失效，需重新添加；安装脚本/安装器会自动清理遗留的
> `obs-ocam-*.dll` 与 `data/obs-plugins/obs-ocam-*` 目录。

## 文档

| 文档 | 内容 |
| --- | --- |
| **[docs/USAGE.md](docs/USAGE.md)** | **使用方法**：安装、添加源、绿框快捷键、设置项含义、画布跟随区域、热键、跨屏框选、常见问题 |
| **[docs/INSTALLER.md](docs/INSTALLER.md)** | **exe 安装包说明**：界面与选项、OBS 探测顺序、版本判定规则、覆盖安装与干净卸载、命令行参数、重新打包 |
| **[docs/SOURCE.md](docs/SOURCE.md)** | **源码说明**：架构与数据流、文件职责、关键数据结构、`obs_source_info` 回调表、坐标系约定、二次开发指引 |
| [docs/TESTING.md](docs/TESTING.md) | 测试方法、自动化脚本、每个坑的发现与修复过程 |
| **[docs/CI.md](docs/CI.md)** | **GitHub Actions 自动编译配置、上传仓库与下载产物说明** |

## 功能

| 功能 | 说明 |
| --- | --- |
| 绿框区域选择 | 全屏置顶半透明绿框覆盖层，8 个拖拽手柄，**双击确认 / 右键或 Esc 取消 / 方向键微调（Shift 大步）**，高 DPI 适配 |
| 跨屏框选 | 每台显示器一个内部采集 slot，渲染时按区域拼合，可一次框住多台显示器 |
| 选择区域 / 重新选择 | 设置窗口按钮：`选择区域`（预选当前区域，可微调）、`重新选择`（清空重新框选）、`恢复默认预设` |
| 实时区域裁剪 | 内部私有 `monitor_capture`（DXGI Desktop Duplication）子源 + `gs_ortho` 移位投影裁剪，只绘制选中矩形 |
| 绿框不入画 | 选择覆盖层是 Qt 置顶窗口，确认后关闭才恢复渲染，帧数据里不可能出现绿框 |
| 即时生效 | 双击确认区域后**立刻**刷新画布并把区域写回设置，无需再点「关闭」 |
| 设置持久化 | 区域坐标、显示器、光标开关随场景集合 JSON 保存，重启恢复 |
| 独立设置窗口 | 设置窗口不随主窗口最小化，也不会被主窗口关闭带走 |
| 多显示器 | 下拉框按 `EnumDisplayMonitors` 顺序列出所有显示器（含分辨率/位置/主屏标记） |

## 安装

### 方式一：图形安装器（推荐，无需命令行）

`obs-region-capture-setup.exe` —— 单文件图形安装器，双击即可：

- **自动寻找 OBS**：手动指定 → 注册表 `HKLM/HKCU\SOFTWARE\OBS Studio` → 运行中的 `obs64.exe`
  → 卸载项 `InstallLocation` → `%ProgramFiles%` / `%ProgramFiles(x86)%` / `%LOCALAPPDATA%\Programs`
  / 各盘符常见位置；有效性判据为存在 `<目录>\bin\64bit\obs64.exe`。
- **自动判断能否安装**：读取 `obs64.exe` 的 PE 版本资源（`version.dll`），与插件构建目标
  `libobs 32.2.2` 比对。**API 主版本一致 → 可安装**；不一致 → 红色横幅阻断，除非勾选「强制安装」。
- **自动安装**：写入 DLL 与 locale；目标为受保护目录时自动弹出 UAC 提权
  （可勾选安装前自动关闭正在运行的 OBS）。
- **覆盖安装**：检测到已安装旧版本时，默认**先自动干净卸载旧版本再全新安装**
  （旧的 DLL、语言文件、`.new`/`.pdb` 残渣、改名前的 `obs-ocam-*` 模块一并清除），
  安装后还会复核「目录里除了本插件没有别的东西」。也可取消勾选改为原地覆盖写入。
- **干净卸载**：「卸载插件」按钮 / `--uninstall`。删除 `obs-plugins\64bit\obs-region-capture.dll`、
  `data\obs-plugins\obs-region-capture\`（含 locale）、旧版残留、写权限探测临时文件，
  以及 `%APPDATA%\obs-studio\plugin_config\obs-region-capture`；**卸载后会复核无残留**，
  有残留就报错而不是假装成功。文件被占用时（OBS 在运行）会直接拒绝而不是删一半。
- **场景集合清理（可选）**：勾选后卸载时还会把场景集合里的「区域捕捉」源与残留热键一并移除，
  并在原文件旁生成 `.bak` 备份。默认关闭，因为场景集合属于用户数据。
- 支持命令行：

  ```
  obs-region-capture-setup.exe --check --obs <目录> --result out.json
  obs-region-capture-setup.exe --silent --obs <目录> [--close-obs] [--force]
                               [--keep-old] [--result out.json]
  obs-region-capture-setup.exe --silent --obs <目录> --uninstall [--purge-config]
  obs-region-capture-setup.exe --verify-payload --result out.json
  ```

### 方式二：PowerShell 脚本

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install.ps1
# 卸载： powershell -ExecutionPolicy Bypass -File scripts\install.ps1 -Uninstall
```

### 方式三：手动复制

注意：**Windows 版 OBS 的插件 DLL 目录是 `obs-plugins\64bit`，不是 `bin\64bit`**
—— `libobs/obs-windows.c` 注册的默认模块搜索路径为 `../../obs-plugins/64bit` 与
`../../data/obs-plugins/%module%`，均相对 `obs64.exe` 所在目录：

```
<OBS安装目录>/
├─ obs-plugins/64bit/
│  └─ obs-region-capture.dll                 ← 复制 build/obs-region-capture.dll
└─ data/obs-plugins/obs-region-capture/
   └─ locale/{en-US.ini,zh-CN.ini}           ← 复制 data/locale 下的内容
```

对照：本机 `E:\Program Files\obs-studio\` 下官方插件的实际布局即为
`obs-plugins\64bit\*.dll` + `data\obs-plugins\<模块名>\`。

依赖：插件链接 Qt6 Core/Gui/Widgets，OBS 自带（`bin\64bit\Qt6Core.dll` 等），无需额外分发。

### 方式四：环境变量注入（免污染安装目录，适合开发调试）

OBS 启动前设置（OBS 30+ 官方支持）：

```powershell
$env:OBS_PLUGINS_PATH      = "C:\path\to\plugins\bin"   # 平铺放 DLL
$env:OBS_PLUGINS_DATA_PATH = "C:\path\to\plugins\data"
```

数据目录结构需为 `<OBS_PLUGINS_DATA_PATH>\obs-region-capture\locale\*.ini`
（注意 locale 直接位于模块目录下，**没有**多余的 `data` 层级）。

## 构建

### GitHub Actions 自动编译（推荐）

仓库已配置好 `.github/workflows/build.yml`：push 到 GitHub 后自动下载 OBS/Qt6 依赖并编译出
Windows x64 DLL，产物上传到 Actions Artifacts；推送 tag 时自动创建 Release。
详见 **[docs/CI.md](docs/CI.md)**。

### 本地自动依赖方式

依赖：Visual Studio 2022（MSVC v143，x64）、CMake 3.28+。

```powershell
cd D:\CPP_project\OBS_plugin
cmake --preset windows-x64
cmake --build --preset windows-x64 --config RelWithDebInfo
cmake --install build_x64 --prefix release --config RelWithDebInfo
```

`cmake/windows/buildspec.cmake` 会按 `buildspec.json` 自动克隆 OBS 32.2.2 源码、
下载 obs-deps 与 Qt6（SHA256 校验）并构建 libobs，无需手动准备依赖。

产物：`build_x64/obs-region-capture.dll`（RelWithDebInfo 配置下在 `build_x64/RelWithDebInfo/`）。

### 重新打包图形安装器

```powershell
python installer\build_exe.py
# 产物：installer\dist\obs-region-capture-setup.exe
```

脚本会自动定位 `build/obs-region-capture.dll`，生成 `installer/payload/` + `manifest.json` +
应用图标，再用 PyInstaller（`--onefile --noconsole`）打包。

## 使用

三步：

1. OBS → 来源 → 添加 → **区域捕捉**（新源默认是主显示器全屏）；
2. 双击这个源打开**设置窗口** → **【选择区域】** → 拖绿框 → **左键双击确认**；
3. 需要的话勾上 **画布跟随区域**，让录制分辨率等于区域大小、没有黑边。

绿框内：拖拽调整、方向键微调、**双击确认**、**右键 / Esc 取消**。
热键 `设置 → 热键 → 区域捕捉 → 选择区域` 可在任意界面唤起选择器。

> 完整说明（含每个设置项的含义、跨屏框选、画布跟随区域的注意事项、排查手册）见
> **[docs/USAGE.md](docs/USAGE.md)**。

## 工作原理

```
RegionCapture(region_capture)              ← 场景源，尺寸 = 区域宽高
   ├─ 私有子源 monitor_capture #0          ← OBS 内置显示采集（DXGI Duplication）
   ├─ 私有子源 monitor_capture #1          ← 跨屏时每台显示器一个 slot
   └─ video_render:
        texrender ← gs_ortho(区域偏移) 裁剪渲染子源
        再用 default effect 绘制 texrender（多 slot 拼合）
```

- 区域坐标保存为虚拟桌面**物理像素**（OBS 每显示器 DPI aware，与采集管线一致）；
- 子源按 OBS 30+ 的 `monitor_id` **字符串契约**（设备接口路径）寻址显示器；
- 子源在本源 `.show`/`.hide` 生命周期内挂为 active child（`obs_source_add_active_child` 仅在
  本源已有 show 引用时才生效——这是最容易踩的坑，详见 `docs/TESTING.md`）；
- 「画布跟随区域」会把画布分辨率改为区域大小，并把场景项规整为铺满画布
  （`pos 0,0` / `scale 1,1`），录制输出即区域大小、无黑边。

## 已知限制

- 混合 DPI 多显示器下，区域坐标为物理像素，跨屏移动显示器后建议重新框选；
- 显示器热插拔后如区域失效，重新执行一次「选择区域」即可；
- 绿框选择器交互（拖拽/键盘）依赖 Qt UI 线程，暂不支持远程/无头环境；
- 插件内**不使用应用级模态窗口**：模态框会让 Qt 屏蔽进程内其它顶层窗口的鼠标消息，
  导致绿框内双击/右键失灵（详见 `docs/TESTING.md`）。

## 许可证

GPL-2.0-or-later。本插件为独立进程内加载的 OBS 模块，不修改 OBS 核心代码。
