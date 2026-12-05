# 测试报告 — obs-region-capture

- 测试日期：2026-09-13（源码语义与渲染验证）、2026-09-22（安装路径契约与安装版端到端验证）
- 测试环境：Windows 11 x64，OBS Studio **32.2.2**（官方安装版），VS2022 MSVC 14.44.35207，Windows SDK 10.0.26100.0
- 被测产物：`obs-ocam-region-capture.dll`（Release，51,712 字节，链接 Qt6Core/Gui/Widgets + obs.lib）

## 1. 测试方法：零污染隔离启动

为不污染用户 OBS 配置，搭建便携化隔离环境：

```
obs-portable/
├─ bin/64bit/      → junction → <OBS>\bin\64bit（OBS 的 CWD 相对路径依赖）
├─ data/           → junction → <OBS>\data
├─ obs-plugins/    → junction → <OBS>\obs-plugins
├─ config/obs-studio/global.ini           （FirstRun=false）
├─ config/obs-studio/basic/scenes/test-collection.json   （预置 OcamRegion 源）
└─ plugins-env/
   ├─ bin/obs-ocam-region-capture.dll     （OBS_PLUGINS_PATH）
   └─ data/obs-ocam-region-capture/locale/*.ini （OBS_PLUGINS_DATA_PATH）
```

启动命令（关键点：`-WorkingDirectory` 必须是 `bin\64bit`，否则 OBS 按 CWD 解析 locale 失败直接 exit -1）：

```powershell
$env:OBS_PLUGINS_PATH = "...\plugins-env\bin"
$env:OBS_PLUGINS_DATA_PATH = "...\plugins-env\data"
Start-Process obs64.exe -WorkingDirectory "...\obs-portable\bin\64bit" `
  -ArgumentList "--portable","--collection","test-collection","--multi","--disable-updater","--disable-missing-files-check"
```

## 2. 发现并修复的问题（4 个）

### 问题 1：子源显示器参数用错契约 → 采集到 DUMMY（黑屏）

- **现象**：日志 `[duplicator-monitor-capture: 'ocam_region_capture_internal'] update settings: display: (0x0) ... setting_id: DUMMY`。
- **根因**：OBS 32.x 的 `monitor_capture` 设置键是 **`monitor_id`（字符串，设备接口路径）**，不存在 `monitor`(INT) / `compatibility` 旧键；我们传的整型索引被忽略，默认 `DUMMY` = 无效显示器。
- **修复**：枚举显示器时用 `EnumDisplayDevicesA(mi.szDevice, 0, &device, EDD_GET_DEVICE_INTERFACE_NAME)` 取 `DeviceID`（回退 `mi.szDevice`），以 `monitor_id` 字符串传给子源；`method=0`(AUTO)、`capture_cursor` 一并传递。
- **验证**：修复后日志出现
  ```
  display: DELL U2723QX (3840x2160)
  cursor: true
  method: DXGI
  setting_id: \\?\DISPLAY#DEL4277#5&d4ca7f1&0&UID4355#{e6f07b5f-...}
  ```

### 问题 2：插件 locale 目录层级错误

- **现象**：`Failed to load 'en-US' text for module: 'obs-ocam-region-capture.dll'`。
- **根因**：libobs 在 `<data_path>\<module>\locale\<lang>.ini` 查找（无额外 `data` 段），测试环境误放为 `...\obs-ocam-region-capture\data\locale\`。
- **修复**：仓库保持标准 `data/locale/` 源码布局不变；部署时 locale 上移一层为 `...\obs-ocam-region-capture\locale\`。
- **验证**：后续启动无该报错（剩余 decklink 报错为 OBS 自带模块既有现象，与本项目无关）。

### 问题 3：场景集合加载时不触发 `.update` → 子源以零值创建

- **现象**：加载既有源时日志无 `[ocam region capture] updated:` 行，子源 `setting_id` 为空。
- **根因**：libobs 从场景集合创建源时**只调 `create`，不调 `update`**；原实现把全部状态初始化推迟到 update/tick，子源在首个 `video_tick` 由兜底逻辑创建时 `monitor_id`/`capture_cursor` 还是零值。
- **修复**：新增 `load_state_from_settings()`，在 `create` 回调内直接读取 settings 初始化状态（`monitor_index`/区域/光标）并解析显示器几何，随后立即创建子源；`update` 改为复用同一函数。
- **验证**：子源创建日志紧随集合加载，参数完整（见问题 1 日志）。

### 问题 4：`obs_source_add_active_child` 调用时机错误 → 子源永不激活（黑屏）

- **现象**：duplicator 设置全部正确，但预览纯黑；渲染循环正常（30 FPS）、无任何错误日志。
- **根因**：读 libobs 32.2.2 源码（`obs-source.c:4695`）证实 `obs_source_add_active_child()` 按 **parent 当前 `show_refs` 次数**给 child 加激活引用：在 `create`（尚未 show，`show_refs=0`）里调用时**循环体一次都不执行**，子源从未激活 → duplicator 的 tick 不跑 → 无捕获纹理 → `obs_source_get_width(child)==0` → `video_render` 直接 return。
- **对照实验**：在测试集合中加一个内置 `monitor_capture` 参考源 `DisplayRef`（同显示器同参数）——内置源画面正常、我们的源黑，证实为插件问题而非环境问题。
- **修复**：子源挂载迁移到源自身 `.show`/`.hide` 生命周期（新增 `attach_child`/`detach_child`，带 `child_attached` 状态防重复/防失衡）；`ensure_child` 延迟创建成功时若源正在显示则立即补挂；`destroy` 时按状态对称摘除。
- **验证**：预览中 OcamRegion 正确显示桌面 (100,100) 640×480 裁剪内容（Chrome 窗口顶部），与 DisplayRef 同屏对照（截图 `docs/images/verify-preview.png`）。

## 3. 渲染验证（截图）

![验证截图](images/verify-preview.png)

- 左上 640×480 = OcamRegion 输出：虚拟桌面物理像素 (100,100) 起的 640×480 区域（桌面左上 Chrome 窗口顶部）；
- 右上（缩放 0.25）= 内置显示器采集参考源：全屏画面（含 OBS 预览递归，属正常现象）；
- 两者同屏且内容对应正确 → 裁剪偏移与物理像素坐标语义正确；
- 预览中无绿框残留。

> 截图工具说明：测试环境的 .NET `Add-Type` 与 COM 实例化被安全策略禁用，改用系统 Python + PIL
> `ImageGrab`（全屏 DWM 合成像素）与 ctypes `PrintWindow`（窗口内容）双途径取证。

## 4. 持久化验证

1. 预置集合含 `monitor=0, region=(100,100) 640x480, capture_cursor=true` → OBS 加载日志与子源参数一致（加载路径 ✓）。
2. 优雅关闭 OBS（`CloseMainWindow`）→ 集合 JSON 被 OBS 重写：
   - 关闭前：`mtime 17:03:10  hash 140F7451...`
   - 关闭后：`mtime 18:17:32  hash CF113E76...`
   - 重写后的 JSON 完整保留 `region_x/y/width/height`、`monitor`、`capture_cursor`、热键 `OcamRegionCapture.SelectRegion` 结构（保存路径 ✓）。

## 5. 安装路径契约（原先的文档错误）与安装版端到端验证

### 5.1 正确的插件目录是 `obs-plugins\64bit`，不是 `bin\64bit`

初版 README / `CMakeLists.txt` / `build.ps1` 把安装目标写成 `bin/64bit` —— **这是错的**，`bin\64bit`
是 OBS **可执行文件**所在目录。权威依据（`libobs/obs-windows.c:37-39`）：

```c
static const char *module_bin[]  = {"../../obs-plugins/64bit"};
static const char *module_data[] = {"../../data/obs-plugins/%module%"};
void add_default_module_paths(void) { ... obs_add_module_path(module_bin[i], module_data[i]); }
```

即 libobs 注册的默认模块搜索路径（相对 `obs64.exe`）为：

| 用途 | 相对路径 | 绝对示例（本机） |
| --- | --- | --- |
| 插件 DLL | `../../obs-plugins/64bit` | `E:\Program Files\obs-studio\obs-plugins\64bit\` |
| 模块数据（locale 等） | `../../data/obs-plugins/%module%` | `E:\Program Files\obs-studio\data\obs-plugins\obs-ocam-region-capture\` |

实测本机 `E:\Program Files\obs-studio\` 布局佐证：`obs-plugins\64bit\` 下有 65 个官方插件 DLL
（aja/decklink/win-capture…），`data\obs-plugins\<模块>\` 为各模块数据。

> 另注：`OBSBasic.cpp` 的 `AddExtraModulePaths()` 只负责 `OBS_PLUGINS_PATH`/`OBS_PLUGINS_DATA_PATH`
> 环境变量与 `%ProgramData%`、`%APPDATA%` 旧路径，**不含**安装目录 —— 安装目录走的是
> `libobs` 的 `add_default_module_paths()`。

**修复**：`CMakeLists.txt` install 目标改为 `obs-plugins/64bit` + `data/obs-plugins/<module>`；
`README.md` 安装章节更正并加醒目提示；`scripts/build.ps1` 输出提示同步更正；
新增 `scripts/install.ps1`（注册表 `HKLM\SOFTWARE\OBS Studio` 默认值探测 OBS 路径 →
必要时自提权 → 复制 DLL 与 locale → 三项校验）。卸载：`-Uninstall`。

### 5.2 安装版端到端验证（2026-09-22）

安装结果（`scripts/install.ps1` 日志）：

```
admin   : True
OBS     : E:\Program Files\obs-studio
bin     : E:\Program Files\obs-studio\obs-plugins\64bit
data    : E:\Program Files\obs-studio\data\obs-plugins\obs-ocam-region-capture
source  : E:\WorkBuddy\obs-plugin-build\build
copied  : obs-ocam-region-capture.dll (51712 bytes) -> ...\obs-plugins\64bit
copied  : en-US.ini / zh-CN.ini -> ...\data\obs-plugins\obs-ocam-region-capture\locale
OK x3   (dll + en-US.ini + zh-CN.ini)
```

**关键验证手法**：本次启动**刻意清除** `OBS_PLUGINS_PATH` / `OBS_PLUGINS_DATA_PATH`，
使插件唯一的加载来源就是真实安装目录（而非先前的开发注入目录），日志铁证：

```
05:48:40.473: Portable mode: true
05:48:43.611: [ocam region capture] plugin loading (linked against libobs 32.2.2)
05:48:43.611: [ocam region capture] source "ocam_region_capture" registered
05:48:44.397:     obs-ocam-region-capture.dll          <- 出现在 Loaded Modules
05:48:44.414: ==== Startup complete ====
05:48:44.543: [duplicator-monitor-capture: 'DisplayRef'] update settings:
                 display: DELL U2723QX (3840x2160)   cursor: true   method: DXGI
05:48:44.543: [duplicator-monitor-capture: 'ocam_region_capture_internal'] update settings:
                 display: DELL U2723QX (3840x2160)   cursor: true   method: DXGI
                 setting_id: \\?\DISPLAY#DEL4277#5&d4ca7f1&0&UID4355#{e6f07b5f-...}
05:48:44.543: [ocam region capture] internal monitor_capture source created
```

要点：
- 无 `Failed to load 'en-US' text for module: 'obs-ocam-region-capture.dll'` —— locale 布局正确；
- 我们的子源与 OBS **内置** `monitor_capture`（DisplayRef）解析出**完全相同的**显示器
  `setting_id` 与 `method: DXGI` —— 契约正确；
- `==== Startup complete ====`，无崩溃。

渲染截图（安装版实际输出）：OcamRegion 预览显示 (100,100) 640×480 区域内容，
同屏 DisplayRef 显示全屏对照，两者同时正确出画。

![安装版验证截图](images/verify-installed.png)

### 5.3 安装脚本的两个环境坑（已修）

1. **中文路径经 `-File` 参数传递会乱码**：脚本位于 `E:\WorkBuddy\OBS插件\...`，最初用
   `Start-Process powershell -File <路径>` 提权重启时，路径里的"插件"二字被 ANSI 码页破坏，
   子进程报 `built DLL not found: E:\WorkBuddy\OBS??\...`。
   改为 `-EncodedCommand`（UTF-16LE base64）传递，彻底规避参数编组编码问题。
2. **日志编码**：日志若用 `-Encoding ASCII` 写盘，中文路径会显示成 `??`，看起来像脚本出错，
   实为**日志自身的显示假象**（stdout 显示是正确的）。已改为 `-Encoding UTF8`。

## 6. 退出 OBS 时的崩溃（真实根因：插件泄漏，已修）

**早先的判断是错的。** 最初把「每次退出 OBS 必弹崩溃框」归因于搜狗 `SogouPY.dll` / 360 `tsbx.dll`
注入导致的 detach 阶段 `0xC000000D`（环境性）。后来对照用户真实会话日志发现判别特征：

```
N source(s) were remaining
```

出现在日志尾部。真实根因在插件侧：

- `normalize_scene_items()` 调用 `obs_frontend_get_current_scene()`，该函数返回的是**新引用**，
  但从未 `obs_source_release()` → 场景被永久钉住；
- 退出时 `obs_free_data()` 里的 `FREE_OBS_HASH_TABLE` **无视引用计数、按哈希序强毁**对象
  → 之后 `obs_sceneitem_release()` 踩已 free 的内存。

修复（补上 `obs_source_release()`）后，便携环境 `exit_crash_test.py dialog` 连跑两次均为 clean：
`scene item normalised` ×4、`canvas synced to the confirmed region` 与 `region confirmed` 同毫秒、
**无** `N source(s) were remaining`；用户 5 份历史日志则全部带该行，互为印证。

> 教训：`obs_frontend_get_current_scene()` 这类 `obs_frontend_get_*` 接口普遍返回**新引用**，
> 必须配对 release。「进程退出时崩溃 + 日志出现 `N source(s) were remaining`」是本类泄漏的
> 可靠指纹，不要急着归因给第三方 DLL 注入。

## 7. 绿框交互自动化验收（`verify.py`）

`E:\WorkBuddy\obs-plugin-build\verify.py` 一条命令跑完 4 条流程，全部用 `SendInput` 真实注入鼠标，
按钮坐标从**设置对话框自身矩形**推导（不写死屏幕坐标）：

| 流程 | 动作 | 结果 |
| --- | --- | --- |
| A | 双击绿框内确认 | PASS，`region confirmed: physical=(100,100 1720x980)` 与输入完全一致 |
| B | 任意位置右键取消 | PASS |
| C | 重新选择 + 拖拽新建 | PASS |
| D | 左上角手柄缩放 | PASS |

同时验证：绿框内 alpha=1 命中正常、无模态窗口告警、双击确认后画布即时刷新并落盘。

## 8. 图形安装器（`installer/`）自动化验收

安装器是 PySide6 单文件 exe（`installer/dist/obs-region-capture-setup.exe`，46.0 MB）。
两套测试均落在 `%TEMP%`，不触碰真实 OBS 安装（`--check` 除外，它是只读的）。

### 8.1 安装器逻辑冒烟测试 —— 46/46 PASS

`E:\WorkBuddy\obs-plugin-build\test_installer.py`（用 `importlib` 加载 `obs_plugin_installer.py`，
并把 `running_obs_pids()` 打桩为空，以便在用户开着 OBS 时也能测文件逻辑）覆盖：

- 探测（注册表来源 `SOFTWARE\OBS Studio`）、版本判定（32.2.2 → ok；10.0.26100 → bad；force → warn）；
- 版本串解析在 `WinBuild` 后缀处截断（`10.0.26100.8972 (WinBuild.160101.0800)` → `(10, 0, 26100, 8972)`）；
- 安装（DLL + 两个 locale、md5 校验、state 报告 installed+identical）、幂等重装、卸载；
- 不兼容 OBS 拒绝安装、勾选强制安装后放行、非 OBS 目录拒绝；
- CLI `--check`；
- **覆盖安装 = 先自动干净卸载旧版本**：预置旧 DLL + `.dll.new` + `.pdb` + `obs-ocam-*` + 写探测临时文件，
  安装后断言「磁盘上只剩 DLL 与 locale 目录」；
- **`--keep-old` 原地覆盖**同样成功，且仍会扫掉 `.new` 垃圾；
- **干净卸载**：断言 residue 为空、locale 树消失、`obs-plugins\64bit` 目录本身保留（不动 OBS 自己的东西）；
- **锁定文件**：独占句柄持有 DLL 时 `is_locked()` 为真，卸载**拒绝启动**而不是删一半；
- **`--purge-config`**：用伪造 `APPDATA` 造出场景集合与 `basic.ini`，断言本插件源/悬挂引用/热键被移除、
  无关源与热键保留、`.bak` 备份已生成；
- **错误码管线**（回归守卫）：若 DLL 未以 `use_last_error=True` 打开，`ctypes.get_last_error()` 恒为 0，
  用户取消 UAC（`ERROR_CANCELLED == 1223`）会被显示成「错误码 0」；同时断言
  `elevate_and_wait(<不存在的文件>)` 直接返回 2，**不去惊动 shell 弹系统对话框**。

### 8.2 打包 exe 端到端测试 —— 20/20 PASS

`E:\WorkBuddy\obs-plugin-build\test_exe.py`：

| # | 检查 | 结果 |
| --- | --- | --- |
| 1 | `--verify-payload`：包内 DLL(114176)/en-US.ini/zh-CN.ini 完整且 md5 匹配 | PASS |
| 2 | `--check` 对真实 OBS：version=32.2.2 level=ok | PASS |
| 3 | `--check` 对非 OBS 目录：exit=1 并给出「这不是 OBS 安装目录」 | PASS |
| 4 | GUI 启动并截图（标题「OBS 区域捕捉插件安装程序」） | PASS |
| 5 | `--silent` 覆盖安装进预置了旧版与残渣的伪造 OBS（复制真实 `obs64.exe` 复用版本判定） | PASS |
| 6 | 旧 DLL 已被替换（114176） | PASS |
| 7 | 日志明确报告「自动干净卸载」与「无残留」 | PASS |
| 8 | `obs-plugins\64bit` 里无 `.new`/`.old`/`.pdb` 垃圾 | PASS |
| 9 | 改名前的 `obs-ocam-*` 模块已清除 | PASS |
| 10–12 | `--silent --uninstall` 干净卸载：DLL 消失、安装目录无残留、locale 树消失 | PASS |
| 13–18 | `--uninstall --purge-config`：源移除、悬挂项移除、无关源保留、备份生成、热键清除、无关热键保留 | PASS |
| 19 | 全程未产生崩溃日志（`%TEMP%\obs-region-capture-setup.log`） | PASS |

> 打包用 `--onefile --noconsole` + `--exclude-module` 裁剪 Qt 子系统（WebEngine/Qml/Quick/Multimedia/
> Pdf/Designer/Sql/OpenGL/Test…）。`--noconsole` 下未处理异常会静默消失，因此 exe 覆写
> `sys.excepthook` 写 `%TEMP%\obs-region-capture-setup.log` 并弹 MessageBox。

### 8.3 两个让测试「反噬」的坑（已修）

1. **测试路径踩到映射的网络盘 → 在用户桌面上弹系统对话框**
   最初用 `Z:\definitely-not-here.exe` 去验证提权失败码。本机 `Z:` 映射到 NAS
   `\\oceanserver\share`，于是 `ShellExecuteExW(..., "runas")` 触发 Windows 的
   「网络错误：Windows 无法访问 \\oceanserver\share\..."（0x80070002）**系统弹窗**，
   每跑一次测试弹一次。修法：
   - 测试一律使用 `%TEMP%` 下的本地路径，**绝不用裸盘符**（A/B/P/X/Y/Z 都可能被映射）；
   - `elevate_and_wait()` 增加前置判定 `Path(exe).is_file()`，缺失时直接返回
     `ERROR_FILE_NOT_FOUND(2)`，把「惊动 shell」的可能性从产品代码里去掉；
   - 「错误码可读性」改为用 `CreateFileW(<不存在的本地文件>)` 验证 `use_last_error` 管线，零 UI。
2. **`is_locked()` 的句柄原型**：`ctypes.windll.kernel32.CreateFileW` 默认按 32 位整数返回句柄，
   与 `INVALID_HANDLE_VALUE`（0xFFFFFFFFFFFFFFFF）**永远不相等** → 占用探测形同虚设，
   「干净卸载」退化成「删到一半报 WinError 32」。必须显式声明
   `restype = ctypes.c_void_p` 与 `argtypes`。另外**目录不能这样探测**：对目录调用 `CreateFileW`
   需要 `FILE_FLAG_BACKUP_SEMANTICS`，否则必然失败并把每个目录都当成「被占用」→
   `is_locked()` 只应作用于文件（`path.is_file()`）。

### 8.4 待人工验证

- **首次安装的 UAC 提权全程**（`Program Files` 写入权限）：`Start-Process -Verb RunAs` 在
  agent 沙箱内被静默拦截，必须由用户手动点一次 UAC 确认，无法自动化；
- 安装器在**未装 OBS**、**多版本 OBS 并存**、**便携版 OBS** 上的探测表现；
- 「卸载时清理场景集合」在真实场景集合（多个场景/分组/嵌套引用）上的表现。

## 9. 测试结论与待人工验证项

**已自动验证**：插件加载/注册、locale、`monitor_id` 契约、create 初始化、`.show`/`.hide` 激活、
区域裁剪渲染、光标设置传递、场景集合加载与保存持久化、热键注册结构、
**安装路径契约与安装版端到端加载**（清除环境变量后仅从 `obs-plugins\64bit` 加载）、
**绿框四条交互流程**、**退出崩溃修复**、**图形安装器的逻辑与打包 exe**。

**待人工验证**（需真实鼠标/键盘交互或真实多屏环境，无法自动化）：

- 跨屏框选的实际效果；「画布跟随区域」对录制分辨率的实际输出（应输出=区域大小、无黑边）；
- 真实手感（鼠标拖拽/双击体感）；实时保存是否即时落盘；
- 多显示器下跨屏框选与锚定显示器夹取；4K 200% DPI 与混合 DPI 场景；
- 安装器的 UAC 提权全程。

> 安装脚本/安装器已可一键部署与卸载，但**首次安装到 `Program Files` 需要人工点击一次 UAC 提权确认**。
