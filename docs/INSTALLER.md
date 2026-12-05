# exe 安装包说明 — obs-region-capture-setup.exe

面向要发布、分发或维护安装包的人。读完你应该能回答：**这个 exe 做了什么、它凭什么判断能不能装、
装到哪、怎么干净卸掉、以及怎么重新打一个包。**

![安装器界面](images/installer-gui.png)

---

## 1. 产物

| 项 | 值 |
| --- | --- |
| 文件 | `installer/dist/obs-region-capture-setup.exe` |
| 体积 | **46.0 MB**（单文件，无需附带任何其它文件） |
| 形态 | PyInstaller `--onefile --noconsole` + 自绘图标 |
| 内置 | 插件 DLL（114,176 字节）+ `en-US.ini` + `zh-CN.ini` + `manifest.json` |
| 运行时 | 免安装，只依赖系统自带的 Qt/VC 运行时（PySide6 已打进包内） |
| 平台 | Windows 10/11 x64 |

**这一个文件同时是 GUI 与 CLI。** 界面双击即用；提权时它把自己重新拉起并带上
`--silent … --result <json>`，所以没有第二个可执行文件。

### 1.1 目录结构

```
installer/
├─ obs_plugin_installer.py    ← 全部逻辑 + Qt 界面 + CLI 入口（单文件）
├─ build_exe.py               ← 一键打包：定位 DLL → 生成 payload → 画图标 → 调 PyInstaller
├─ assets/icon.ico            ← 打包时生成（已被 .gitignore 忽略）
├─ payload/                   ← 打包时生成：待安装的文件 + manifest.json
├─ dist/                      ← 打包产物
└─ build/、*.spec、pyinstaller.log ← PyInstaller 中间产物
```

`installer/` 的产物目录全部在 `.gitignore` 里，仓库只保留两个 `.py`。

---

## 2. 界面说明

| 区域 | 内容 |
| --- | --- |
| 标题栏 | 产品名、版本、构建目标 OBS 版本、插件体积 |
| 横幅 | 四态彩色横幅：`info` 检测中 / `ok` 可以安装 / `warn` 有风险 / `bad` 不兼容 |
| OBS Studio 分组 | **安装位置**（可手输、可「浏览…」）、**检测到的安装**下拉框、「重新检测」 |
| 详情 | OBS 版本、插件状态（未安装 / 已安装且与安装包一致 / 已安装但构建不同）、语言文件、**安装方式**、旧版残留、临时残留、写入权限、OBS 进程状态 |
| 选项 | 三个复选框 + 强制安装（见 §3） |
| 按钮 | 左「卸载插件」、右「安装插件」（主题蓝，默认按钮） |
| 日志 | 带时间戳的逐步日志，安装/卸载全过程都写在这里 |

窗口标题为 **「OBS 区域捕捉插件安装程序」**。界面文本全部中文。

---

## 3. 四个选项

| 选项 | 默认 | 作用 |
| --- | --- | --- |
| 安装前自动关闭正在运行的 OBS Studio | ☑ | OBS 会占用插件 DLL。勾选则先结束 `obs64.exe`（并轮询等待句柄释放）；不勾选且 OBS 在运行则**拒绝安装**并给出提示 |
| 覆盖安装时，先自动干净卸载旧版本 | ☑ | 见 §6。取消勾选 = 原地覆盖写入（仍会扫掉 `.new` 等垃圾） |
| 卸载时一并清理场景集合中的「区域捕捉」源与热键 | ☐ | 见 §7。**默认关闭**，因为场景集合属于用户数据 |
| 强制安装（跳过版本兼容检查，自负风险） | ☐ | 版本不兼容时把「阻断」降级为「警告」，仍然安装 |

---

## 4. 它是怎么找到 OBS 的

按顺序尝试，**第一个通过校验的胜出**。校验条件：该目录下存在 `bin\64bit\obs64.exe`。

1. 用户在「安装位置」里手动指定/浏览的目录；
2. 注册表 `HKLM\SOFTWARE\OBS Studio` → `HKCU\SOFTWARE\OBS Studio`
   （默认值本身就是安装路径）；
3. 正在运行的 `obs64.exe`：`CreateToolhelp32Snapshot` 枚举进程 →
   `QueryFullProcessImageNameW` 取路径 → 上溯三级得到 `<OBS>`；
4. 卸载项的 `InstallLocation` / `DisplayIcon`；
5. 常见位置：`%ProgramFiles%`、`%ProgramFiles(x86)%`、`%LOCALAPPDATA%\Programs`、各盘符根下常见目录。

界面上「检测到的安装」下拉框列出**所有**命中项并标注版本号与来源，可随时切换。

> 不用 `tasklist` 找进程：它的输出是本地化/GBK 编码，会破坏解码；`PROCESSENTRY32.szExeFile`
> 是 UTF-16，安全。

---

## 5. 它是怎么判断能不能装的

### 5.1 读版本号

直接读 `bin\64bit\obs64.exe` 的 **PE 版本资源**：`version.dll` 的
`GetFileVersionInfoSizeW` / `GetFileVersionInfoW` / `VerQueryValueW`，
优先取 `\StringFileInfo\040904B0\FileVersion`，取不到则回退到 `\` 的定点信息。

版本串会**截断**：真实构建常带尾巴，
`10.0.26100.8972 (WinBuild.160101.0800)` → 解析为 `(10, 0, 26100, 8972)`。

### 5.2 判定规则

以 **libobs API 主版本**为界：

| 情况 | 横幅 | 行为 |
| --- | --- | --- |
| 主版本与构建目标一致（本插件为 **32**） | 绿色 · 可以安装 | 正常安装 |
| 主版本不同 | 红色 · 不兼容 | **阻断安装**；勾选「强制安装」后降级为黄色警告并放行 |
| 读不到版本号 | 黄色 · 风险提示 | 提示无法判定，允许安装 |

判定依据写在 `payload/manifest.json` 的 `built_for_obs`（本包为 `32.2.2`）。

举例：本机 OBS `32.2.2` → `ok`；把 `notepad.exe` 冒充成 `obs64.exe` 得到 `10.0.26100.8972` → `bad`。

---

## 6. 安装流程（含覆盖安装）

```
1. 有 OBS 在运行？
     ├─ 勾了「自动关闭」→ 结束 obs64.exe，轮询「进程已退出 + DLL 可写」最多约 10 秒
     └─ 没勾          → 直接报错退出，不改动任何文件
2. 校验目标目录 + 读版本 + 兼容性判定（不兼容则中止）
3. 盘点现状：旧 DLL / *.dll.new / *.dll.old / *.pdb / 改名前的 obs-ocam-* / 写探测临时文件
4a. 默认路径：先【干净卸载】清掉上述全部，确认磁盘无残留
4b. 或 --keep-old：保留原文件，只扫掉 .new/.old/.pdb 这类必然无用的垃圾
5. 写入 DLL 与 locale
6. 复核：DLL 的 md5 与 manifest 一致、两个 locale 都在、
   obs-plugins\64bit 里除了本插件没有别的东西
7. 提示「重新启动 OBS Studio，在『来源』里添加『区域捕捉』」
```

**覆盖安装为什么默认先卸载再装？** 两件事同时成立才算「覆盖安装成功」：
旧版本的任何痕迹都不该留下，且新版本的校验必须真的通过。
先清后装让这两点都变成可断言的事实，而不是「大概覆盖上去了」。

**关闭 OBS 后为什么要等？** 进程退出 ≠ 文件句柄释放。Windows 会在进程消失后再多持有映射一小会儿，
这正是「覆盖安装偶尔失败」的来源。所以第 1 步会一直轮询到能对 DLL 打开写句柄为止。

### 6.1 产物布局

```
<OBS安装目录>/
├─ obs-plugins/64bit/obs-region-capture.dll
└─ data/obs-plugins/obs-region-capture/locale/{en-US.ini,zh-CN.ini}
```

**Windows 版 OBS 的插件目录是 `obs-plugins\64bit`，不是 `bin\64bit`** —— 后者只放
`obs64.exe` 与 Qt6。依据：`libobs/obs-windows.c` 注册的默认模块搜索路径为
`../../obs-plugins/64bit` 与 `../../data/obs-plugins/%module%`，都相对 `obs64.exe`。

---

## 7. 「干净卸载」的定义

安装器对以下路径负责。**卸载完毕后会逐个复核，只要还有一个存在就报错**，
不报告「已成功卸载」。

| 类别 | 路径 |
| --- | --- |
| 插件本体 | `<OBS>\obs-plugins\64bit\obs-region-capture.dll` |
| 插件数据 | `<OBS>\data\obs-plugins\obs-region-capture\`（含 locale 整棵树） |
| 崩溃残留 | 上述两者的 `.new` / `.old` / `.pdb` 变体 |
| 改名前的旧模块 | `<OBS>\obs-plugins\64bit\obs-ocam-region-capture.dll` 及其数据目录 |
| 安装器自己的临时文件 | `<OBS>\obs-plugins\64bit\.region-capture-*` |
| 模块配置 | `%APPDATA%\obs-studio\plugin_config\obs-region-capture` |

**不会碰的**：OBS 自己的任何文件与目录（`obs-plugins\64bit` 目录本身保留）、
用户配置、场景集合（除非显式要求，见下）。

**占用保护**：动手前先探测这些文件是否被占用（以独占写方式尝试打开）。有占用就**直接拒绝并列出
是哪些文件**，而不是删掉一半再失败。

### 7.1 可选的「清理场景集合」

卸载插件文件后，用户的场景集合里仍然保存着他添加过的「区域捕捉」源，OBS 会把它显示为加载失败。
勾选第三个选项（或加 `--purge-config`）后，安装器会：

1. 遍历 `%APPDATA%\obs-studio\basic\scenes\*.json`，移除本插件的源
   **以及所有对它的引用**（场景 `items` 里的条目、`scene_order` 里的条目），
   避免留下悬挂引用；
2. 从每个 `%APPDATA%\obs-studio\basic\profiles\<profile>\basic.ini` 里删掉本插件的热键行；
3. 每个改动过的文件都在**旁边**生成 `.bak-region-capture-<时间戳>` 备份。

**默认关闭**，因为场景集合是用户数据 —— 静默删用户的东西不是「干净」，是危险。

---

## 8. 提权（UAC）

目标目录位于受保护位置（如 `Program Files`）时，安装/卸载需要管理员权限。安装器会：

1. 先**探测**：往 `<OBS>\obs-plugins\64bit` 写一个临时文件试一下，成功就不提权；
2. 需要提权时用 `ShellExecuteExW` + `lpVerb="runas"` 把自己重新拉起，参数带上
   `--silent --obs <目录> --result <json>`，然后等待子进程结束并读取那份 JSON；
3. 用户点了「否」取消 UAC（`ERROR_CANCELLED == 1223`）时提示
   **「已取消 UAC 提权，未做任何修改」**，不报错误框。

细节：必须以 `ctypes.WinDLL("shell32", use_last_error=True)` 打开 `shell32`，否则
`ctypes.get_last_error()` 恒返回 0，取消 UAC 会被显示成「错误码 0」。
另外在调用 shell 之前会先检查目标可执行文件是否存在 —— 否则 shell 可能弹出**系统级**
「网络错误」对话框（例如把 `Z:\xxx.exe` 当成映射网络盘去访问）。

---

## 9. 命令行

```
obs-region-capture-setup.exe                                        # 启动图形界面
obs-region-capture-setup.exe --check   --obs <目录> --result <json>  # 只检测版本与兼容性
obs-region-capture-setup.exe --silent  --obs <目录> [选项] [--result <json>]
obs-region-capture-setup.exe --silent  --obs <目录> --uninstall [--purge-config]
obs-region-capture-setup.exe --verify-payload --result <json>        # 自检包内文件完整性
obs-region-capture-setup.exe --help
```

| 参数 | 含义 |
| --- | --- |
| `--obs <目录>` | 目标 OBS 安装目录（非 OBS 目录会被拒绝） |
| `--silent` | 无界面执行 |
| `--uninstall` | 卸载而不是安装 |
| `--close-obs` | 安装/卸载前自动结束正在运行的 OBS |
| `--keep-old` | 覆盖安装时不先卸载旧版本，直接原地覆盖 |
| `--purge-config` | 卸载时同时清理场景集合里的源与热键（自动备份） |
| `--force` | 版本不兼容时仍然安装 |
| `--result <json>` | 把日志与结果写入该 JSON |
| `--check` | 只探测与判定，不改动任何文件 |
| `--verify-payload` | 校验包内 DLL/locale 是否完整、md5 是否与 manifest 一致 |

**退出码**：`0` 成功；`1` 失败（失败原因写在 `--result` 的 `error` 字段与 `log` 里）。

`--result` 的 JSON 结构：

```json
{
  "ok": true,
  "obs": "e:\\Program Files\\obs-studio",
  "version": "32.2.2",
  "verdict": { "level": "ok", "headline": "…", "detail": "…" },
  "change": "install",
  "log": ["12:34:56  已写入  …"],
  "error": ""
}
```

---

## 10. 日志

| 日志 | 位置 | 什么时候有 |
| --- | --- | --- |
| 界面日志 | GUI 底部日志区 | 每次操作 |
| 命令行日志 | `--result` 指定的 JSON + stdout | `--silent` / `--check` |
| 崩溃日志 | `%TEMP%\obs-region-capture-setup.log` | 仅当出现未捕获异常 |

因为 exe 是 `--noconsole` 构建的，未处理异常会**静默消失**（没有窗口、没有可读的退出码），
所以程序覆盖了 `sys.excepthook`：把堆栈追加写到上面那个日志，并弹一个 MessageBox。
**如果用户报「点了没反应」，先看这个文件。**

---

## 11. 重新打包

```powershell
python installer\build_exe.py
# 产物：installer\dist\obs-region-capture-setup.exe
```

脚本会依次：

1. 定位插件 DLL（按序尝试 `build/`、`out/build_x64/RelWithDebInfo/`、
   `E:\WorkBuddy\obs-plugin-build\build\`）；
2. 从 `CMakeLists.txt` 的 `project(... VERSION x.y.z)` 读插件版本，
   从 `buildspec.json` 的 `dependencies.obs-studio.version` 读构建目标 OBS 版本；
3. 生成 `payload/`（DLL + locale + `manifest.json`，含 `dll_md5` 与 `dll_size`）；
4. 用 PIL 画一张 512px 图标（深底 + 绿框 + 红点）存成多尺寸 ICO；
5. 调 PyInstaller：

   ```
   --onefile --noconsole --icon assets/icon.ico
   --add-data "payload;payload" --add-data "assets;assets"
   --exclude-module PySide6.QtWebEngineCore …（QtQml/QtQuick/QtMultimedia/QtPdf/
     QtDesigner/QtSql/QtOpenGL/QtTest/tkinter/unittest）
   ```

裁剪 Qt 子系统把体积从 100MB+ 压到 46 MB。若不带这些排除项，体积会翻倍。

**重新打包后建议立刻跑一次 `--verify-payload`**，确认包内文件确实完整 ——
一个缺文件的包在内网分发出去很难回收。

---

## 12. 测试

两个脚本，都不动真实 OBS（`--check` 除外，它是只读的），全部落在 `%TEMP%`：

| 脚本 | 覆盖 | 结果 |
| --- | --- | --- |
| `E:\WorkBuddy\obs-plugin-build\test_installer.py` | 安装器逻辑：探测、判定、安装、覆盖安装自动干净卸载、`--keep-old`、干净卸载零残留、锁定文件拒绝、`--purge-config` 场景集合清理、错误码管线 | **46/46 PASS** |
| `E:\WorkBuddy\obs-plugin-build\test_exe.py` | 打包后 exe：payload 完整性、`--check` 真/假目录、GUI 启动截图、覆盖安装、卸载、`--purge-config`、崩溃日志 | **20/20 PASS** |

唯一无法自动化的是 **第一次 UAC 弹窗**（agent 沙箱会静默拦截提权请求），需要人工点一次。

> ⚠️ **写测试时不要把路径建在裸盘符上**。`Z:\does-not-exist.exe` 看起来很安全，
> 直到 `Z:` 恰好是映射的网络盘 —— 那时 `ShellExecuteExW("runas")` 会在用户桌面上弹一个
> **系统级**「网络错误」对话框，每跑一次弹一次。一律用 `%TEMP%` 下的本地路径。

---

## 13. 常见问题

**Q：双击后什么都没发生？**
先看 `%TEMP%\obs-region-capture-setup.log`。没有该文件说明程序正常启动了，
可能是窗口开在别的地方——`Alt+Tab` 找一下「OBS 区域捕捉插件安装程序」。

**Q：提示「未找到 OBS Studio」？**
点「浏览…」手动指定到 OBS 安装目录（要包含 `bin\64bit\obs64.exe` 的那一层），
或者确认注册表 `HKLM\SOFTWARE\OBS Studio` 的默认值。

**Q：红色横幅说不兼容，但我就是想试？**
勾选「强制安装」。

**Q：安装时提示 OBS 正在运行？**
勾选「安装前自动关闭正在运行的 OBS Studio」，或手动退出 OBS 后重试。
**未保存的录制会丢失**，请自行确认。

**Q：安装完了但在「来源」里找不到？**
必须**完全重启 OBS**（DLL 只在启动时加载）。另外确认装的是正确的 OBS ——
安装器详情里显示的「安装位置」就是它写入的目标。

**Q：卸载后 OBS 里那个源变成加载失败了？**
这是预期行为：插件文件被移除，但场景集合里还留着源。
重新安装插件即可恢复；或勾选第三个选项卸载，把源一并清掉（会先备份）。

**Q：卸载报「下列文件正被其它进程占用」？**
列出的是占用的具体文件。完全退出 OBS 后重试；若仍然占用，
检查安全软件是否锁定该目录。

**Q：exe 会被杀软误报吗？**
PyInstaller 单文件包偶发误报（自解压行为）。本项目未做代码签名。
如遇误报可改用 `scripts\install.ps1` 或手动复制。
