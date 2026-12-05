# 源码说明 — obs-region-capture

面向要读代码、改代码的人。读完本文你应该能回答：**这个插件由哪几块组成、区域是怎么被裁出来的、
加一个设置项要动哪些地方、哪些坑不能再踩一次。**

- 版本：1.1.0
- 构建目标：OBS Studio 32.2.2 / libobs **API 主版本 32**、Qt 6、MSVC v143、Windows SDK 10.0.26100
- 许可证：GPL-2.0-or-later
- 配套文档：`README.md`（总览与构建）、`docs/USAGE.md`（使用）、`docs/INSTALLER.md`（安装包）、
  `docs/TESTING.md`（测试与踩坑实录）

---

## 1. 一句话架构

插件注册**一个** OBS 视频源 `region_capture`。这个源内部为每台涉及的显示器各创建一个
**私有的内置 `monitor_capture` 子源**，渲染时把每台显示器上属于选中区域的部分**裁剪**出来、
按区域内的相对位置拼回去，得到一张「就是所选区域」的完整画面。选择区域时弹一个**全屏 Qt 绿框覆盖层**，
覆盖层只在屏幕上存在，**不进入渲染管线**。

```
                    ┌──────────────────────────────────────────┐
   用户拖绿框        │  RegionOverlay (QWidget, 全屏置顶, 半透明) │
   ───────────────► │  region-selector.cpp                      │
                    └───────────────┬──────────────────────────┘
                    双击确认 → 物理像素矩形
                                    │
                                    ▼
   ┌────────────────────────────────────────────────────────────────┐
   │ region_capture  (obs_source_info, id="region_capture")          │
   │  region-capture.c                                               │
   │                                                                 │
   │  rc->x, y, width, height  = 选中区域（虚拟桌面物理像素）          │
   │                                                                 │
   │  monitors[0..N-1]  每台覆盖到的显示器一个 slot：                  │
   │    ├─ obs_source_t*  = 私有 monitor_capture 子源                 │
   │    │                    (settings: monitor_id 字符串)            │
   │    └─ gs_texrender_t = 该 slot 的裁剪结果                        │
   └───────────────┬────────────────────────────────────────────────┘
                   │ video_render()
                   ▼
        对每个 slot：求「区域 ∩ 显示器」矩形 →
        gs_ortho(裁剪偏移) → obs_source_video_render(子源) → texrender
        → obs_source_draw(tex, 区域内的相对位置)
                   │
                   ▼
                最终一张「区域大小」的画面
                   │
                   └──► 可选：region-canvas.c 把 OBS 画布/输出分辨率改成区域大小
```

---

## 2. 文件清单

| 文件 | 行数 | 语言 | 职责 |
| --- | --- | --- | --- |
| `src/region-capture.h` | 205 | C | 唯一头文件：常量、`struct region_capture`、`struct monitor_slot`、Qt 桥接 API 声明 |
| `src/region-capture.c` | 945 | C | 源本体：显示器枚举、slot 生命周期、`obs_source_info` 回调、渲染裁剪、持久化；模块入口 |
| `src/region-canvas.c` | 323 | C | 画布跟随区域：改 OBS 分辨率、场景项规整、立即保存场景集合；运行时解析前端 API |
| `src/region-selector.cpp` | 991 | C++/Qt | 全屏绿框覆盖层：多屏坐标映射、绘制、鼠标/键盘交互、原生事件诊断 |
| `src/region-settings-dialog.cpp` | 656 | C++/Qt | 自定义设置窗口：替换 OBS 原生属性面板、控件布局、写回设置 |
| `data/locale/{en-US,zh-CN}.ini` | — | ini | 界面文本（模块 locale，部署到 `data\obs-plugins\obs-region-capture\locale\`） |
| `CMakeLists.txt` | 64 | CMake | 目标 `obs-region-capture`（MODULE 库），`PREFIX ""`（不生成 `lib` 前缀） |
| `buildspec.json` | — | JSON | 声明依赖版本：obs-studio `32.2.2`、obs-deps / Qt6 `2026-07-15` |
| `scripts/build.ps1` | — | PS | 自动探测 VS/Qt/libobs 后一键构建 |
| `scripts/install.ps1` | — | PS | 一键安装/卸载（自提权） |
| `installer/` | — | Python | PySide6 单文件图形安装器，见 `docs/INSTALLER.md` |

> 全项目 C/C++ 代码约 3120 行，其中 1647 行是 Qt 界面。

---

## 3. 关键数据结构

### 3.1 `struct monitor_slot` —— 一台显示器一个采集槽

```c
struct monitor_slot {
    obs_source_t   *source;       /* 私有 monitor_capture 子源 */
    gs_texrender_t *texrender;    /* 裁剪结果纹理（尺寸随裁剪尺寸变化而重建） */
    uint32_t tex_w, tex_h;        /* 上面那个 texrender 的当前尺寸 */
    char     monitor_id[256];     /* 设备接口路径，即子源的 monitor_id 设置 */
    int32_t  x, y;                /* 显示器在虚拟桌面中的物理像素位置 */
    uint32_t cx, cy;              /* 显示器物理尺寸 */
    bool     attached;            /* 是否已挂为本源的 active child */
};
```

**`monitor_id` 是 slot 的身份。** 它是
`EnumDisplayDevicesA(mi.szDevice, 0, &dev, EDD_GET_DEVICE_INTERFACE_NAME)` 得到的设备接口路径，
形如 `\\?\DISPLAY#DEL41B9#5&...#{e6f07b5f-...}`。OBS 32 的内置 `monitor_capture` 只认这个**字符串**键
（没有古老的 `monitor` INT 键），本机实测通过。

### 3.2 `struct region_capture` —— 源实例

| 字段 | 含义 |
| --- | --- |
| `source` | 本源的 `obs_source_t *`（弱引用语义由 libobs 管理，不额外 addref） |
| `monitors[]`, `monitor_count` | 覆盖到的显示器槽；上限 `REGION_MAX_MONITORS`（16） |
| `monitor_index` | **锚定显示器**：区域中心所在那台。驱动下拉框与「恢复默认预设」 |
| `x, y, width, height` | 选中区域，**虚拟桌面物理像素**（跨屏时可能横跨多台显示器） |
| `capture_cursor` | 是否采集鼠标指针（透传给每个子源） |
| `sync_canvas` | 是否让 OBS 画布/输出分辨率跟随区域（默认开） |
| `selecting` | 绿框覆盖层是否打开；**为真时 `video_render()` 直接 return** |
| `rescan_accum` | 周期性重扫显示器的累加器（`video_tick` 里用） |
| `hotkey_id` | `RegionCapture.SelectRegion` 热键 id |

### 3.3 `obs_source_info region_capture_info`

| 回调 | 实现要点 |
| --- | --- |
| `.id` | `"region_capture"`（`REGION_CAPTURE_SOURCE_ID`） |
| `.type` | `OBS_SOURCE_TYPE_INPUT` |
| `.output_flags` | `VIDEO \| CUSTOM_DRAW \| DO_NOT_DUPLICATE \| SRGB`（`CUSTOM_DRAW` 意味着必须自己完成绘制；`SRGB` 声明按 sRGB 处理） |
| `.create` | 初始化 slot 数组、注册热键，并**立即 `load_state_from_settings()`**（见坑 3） |
| `.destroy` | 先 `region_capture_close_settings()`（对话框持有裸指针），再销毁 slot |
| `.get_width/height` | 直接返回 `rc->width/height`（区域尺寸即源尺寸） |
| `.get_defaults` | 主显示器全屏；与 `region_capture_default_region()` **同一份逻辑** |
| `.get_properties` | 只放一个「区域捕捉设置…」按钮 + 当前区域信息；随后触发隐藏原生窗口、弹出自定义窗口 |
| `.update` | 重新读取设置；**region-only 变更时条件跳过 slot 同步**（避免无谓重建子源） |
| `.video_tick` | 周期性重扫显示器（热插拔/分辨率变化），约每 2 秒一次 |
| `.video_render` | 裁剪+拼合，见下节 |
| `.show` / `.hide` | **挂/摘 active child**，这是子源能被采集的唯一时机（坑 4） |
| `.save` / `.load` | 源设置序列化 + 热键绑定序列化（`obs_hotkey_save/load`） |
| `.icon_type` | `OBS_ICON_TYPE_DESKTOP_CAPTURE` |

---

## 4. 区域是怎么被裁出来的（`region_video_render`）

对每个 slot 依次执行：

1. 取子源当前纹理尺寸 `sw × sh`；
2. 求**交集**：选中区域 ∩ 该显示器矩形 = `[ix, iy) × [ix2, iy2)`；无交集则跳过；
3. 求裁剪偏移 `ox = ix - slot->x`、`oy = iy - slot->y`，并把宽高夹到子源纹理范围内；
4. 若 texrender 不存在或尺寸变了 → 重建（`gs_texrender_destroy` + `gs_texrender_create`）；
5. `gs_texrender_begin(tr, iw, ih)` → `gs_ortho(ox, ox+iw, oy, oy+ih, -100, 100)`
   —— **用移位投影实现裁剪**，把「显示器上的一块」光栅化到 slot 纹理；
6. `obs_source_video_render(slot->source)` 渲染子源，`gs_texrender_end()`；
7. `obs_source_draw(tex, ix - rc->x, iy - rc->y, iw, ih, false)`
   —— 把这块贴回**它在区域内的位置**，于是多屏拼合无缝。

`region_video_render` 开头有两条短路：`selecting` 为真、或区域/显示器为空时，**什么都不画**。
后者保证「绿框不可能出现在录制画面里」。

---

## 5. 三条必须维持的不变式

这三条各自对应一个曾经踩过的坑，改动相关代码时请保持。

### 5.1 子源只能挂在源自身的 `.show` / `.hide` 里

`obs_source_add_active_child()` 内部按 **parent 的 `show_refs`** 计数循环：
`show_refs == 0` 时它什么都不做。场景集合加载时只调 `create` 不调 `update`，
若在 `create` 里挂 child 就是空转 → 子源永不激活 → duplicator 不捕获 → **黑屏**。

正确做法：`.show` 里 attach、`.hide` 里 detach，并用 `slot->attached` 防止引用计数失衡。

### 5.2 状态初始化必须在 `create` 里完成

场景集合加载只调 `create`（不调 `.update`），所以 `load_state_from_settings()` 必须由
`region_create()` 调用一次，否则新加载的场景里源尺寸为 0。

### 5.3 画布变更前后都要规整场景项，且必须「改画布之后再规整」

OBS 32 的场景集合有**相对坐标模式**（`version >= 2` 的集合）。在该模式下：

- `obs_sceneitem_set_scale(item, v)` 会写成 `v * scale_ref.y / canvas.y`
- 渲染时又乘回 `canvas.y / scale_ref.y`

`scale_ref` 是**创建该场景项时**的画布尺寸，`canvas` 是**当前**画布尺寸。
两次换算只有在同一画布尺寸下才互相抵消 —— 所以「先改场景项、再改画布」会把新旧高度比
永久烙进 `item->scale`（例如 2308×1248 → 3840×2160 后 `scale = 1.7307`，画面放大 1.73 倍溢出预览）。

因此 `region_canvas_sync_to_region()` 的顺序是固定的：

```
normalize_scene_items(..., "pre-reset")    ← 尽力而为，防止 reset 被拒时留下坏值
写 Video/BaseCX..OutputCY
obs_frontend_reset_video()                 ← 同步返回，返回时已是新尺寸
normalize_scene_items(..., "post-reset")   ← 权威的一遍
```

另外两点：

- `obs_reset_video()` 只对齐 **output**（宽 `& 0xFFFFFFFC`、高 `& 0xFFFFFFFE`），base 原样保存。
  「尺寸已正确」的短路判断必须按**对齐后**的值比较，否则每次都白做一次视频重置（预览会闪一下）。
- 录制/推流进行中时 `obs_reset_video()` 会被拒绝，此时要打警告日志并返回 false，
  而不是假装成功。

---

## 6. 坐标系与 DPI

| 场景 | 用的坐标系 |
| --- | --- |
| `rc->x/y/width/height`、`monitor_slot.x/y/cx/cy`、设置窗口里的 X/Y/宽/高 | **虚拟桌面物理像素**（`EnumDisplayMonitors` 的口径） |
| Qt 绿框的 widget 几何、鼠标事件坐标 | **逻辑像素**（受每屏缩放影响） |

两者之间靠 `region-selector.cpp` 里的 `ScreenPairs` 转换：

- `buildScreenPairs()` 把 Qt 的 `QScreen`（逻辑）与 `EnumDisplayMonitors`（物理）按顺序配对；
- `logicalSpanToPhysical()` / `physicalSpanToLogical()` 做跨屏整体的区间映射；
- `mapXOn()/mapYOn()` 做单屏内的换算。

**高 DPI 坐标不可往返**：150% 缩放下 `100 → qRound(66.67)=67 → qRound(100.5)=101`。
所以「进绿框什么都不改就确认」必须**原样返回进入时的物理矩形**（代码里比较
`orig` 与 `initialSel`），不能靠逻辑坐标绕一圈再算回来。拖拽产生的 ±1px 是固有误差。

---

## 7. Qt 桥接 API（`region-capture.h` 声明，实现分散在三个文件）

所有函数都**必须在 UI 线程调用**。

| 函数 | 实现于 | 作用 |
| --- | --- | --- |
| `region_capture_enum_monitors()` | region-capture.c | 按 `EnumDisplayMonitors` 顺序枚举显示器供下拉框使用 |
| `region_capture_monitor_rect()` | region-capture.c | 读单个显示器几何 |
| `region_capture_default_region()` | region-capture.c | 内置预设 = 主显示器全屏；与 `.get_defaults` 同源，保证不漂移 |
| `region_capture_show_selector()` | region-selector.cpp | 打开绿框覆盖层；`keep_current=true` 预选当前区域 |
| `region_capture_apply_selection()` | region-capture.c | 确认选择：写设置 → 同步 slot → 刷新画布 → **立即保存场景集合** |
| `region_capture_apply_settings()` | region-capture.c | 设置窗口写回一整套状态 |
| `region_capture_open_settings()` | region-settings-dialog.cpp | 打开自定义设置窗口 |
| `region_capture_request_auto_open()` | region-settings-dialog.cpp | 由 `get_properties()` 调用：隐藏原生属性窗并改为弹自定义窗 |
| `region_capture_close_settings()` | region-settings-dialog.cpp | 关闭自定义窗口；**必须在源析构前调用**（它持有裸指针） |
| `region_canvas_sync_to_region()` | region-canvas.c | 画布/输出跟随区域 |
| `region_canvas_save_project()` | region-canvas.c | 立即把场景集合写盘 |

### 7.1 绿框覆盖层的实现要点（`region-selector.cpp`）

- `RegionOverlay` 继承 `QWidget`，窗口标志
  `Qt::Window | FramelessWindowHint | WindowStaysOnTopHint | Tool`，
  加 `WA_TranslucentBackground` + `WA_NoSystemBackground`，几何设为**所有屏的并集**。
- `paintEvent()`：整屏铺 110/255 的黑色遮罩，选区内挖空（透明），再画 1px 纯绿边框 + 8 个手柄；
  空选区时走 `drawEmptyHint()` 画一张中央提示卡片（否则用户会以为「绿框没出现」）。
- 交互：左键拖拽新建 / 拖手柄缩放、方向键微调 1px（带 Shift 时更大步长）、
  **左键双击确认**、**右键任意位置取消**、`Esc` 取消、**空选区时左键双击也取消**。
- `NativeMouseSpy`（`QAbstractNativeEventFilter`，由环境变量
  `OBS_REGION_CAPTURE_DEBUG_INPUT=1` 开启）用于诊断「鼠标消息到不了 Qt」这类问题 ——
  它曾用来定位「应用级模态窗口导致绿框输入被 Qt 丢弃」的坑。

### 7.2 自定义设置窗口的实现要点（`region-settings-dialog.cpp`）

OBS 的属性面板**无法自定义布局**（`properties-view.cpp` 对每个属性一律
`QFormLayout::addRow(标签, 控件)`），所以本项目自己弹 Qt 窗口：

- `get_properties()` 在 `OBSBasicProperties` 构造函数内被调用，**早于窗口 `show()`**，
  因此可以给原生属性窗口设 `Qt::WA_DontShowOnScreen` 让它**完全不显示**，之后异步 `hide()`
  （**只能 hide 不能 close** —— close 会触发 `reject()` 弹出「设置已修改是否保存」）。
  窗口用 moc 类名 `OBSBasicProperties` 识别。
- 自定义窗口 parent 挂 OBS 主窗口（moc 类名 `OBSBasic`），不能挂那个会被销毁的原生属性窗口。
- 用 `obs_in_task_thread(OBS_TASK_UI)` 过滤掉脚本/WebSocket 触发的 `get_properties`。
- **不使用应用级模态窗口**：模态会让 Qt 把进程内其它顶层窗口标记 `BlockedByModal` +
  `EnableWindow(FALSE)`，绿框的 `WM_LBUTTONDOWN` 能到 OBS 消息队列却会在 `mousePressEvent`
  之前被丢弃 → 绿框内双击/右键全部失灵，按一下 `Esc` 又恢复。改用
  `new` + `WA_DeleteOnClose` + `show()`。
- 窗口持有 `struct region_capture *` 裸指针，所以源析构前必须调 `region_capture_close_settings()`；
  另用 `g_generation` 代次号让过期回调自动失效。
- **`showEvent()` 里把原生 owner 清掉**（`SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, 0)`）：
  带 parent 的窗口在 Windows 上有原生 owner，主窗口最小化会**隐藏所有 owned 窗口**且不发
  minimize 事件（`changeEvent` 方案无效）。清掉原生 owner 保留 Qt parent，生命周期仍归 OBS。
- 布局：`[选择区域][重新选择][恢复默认预设] ☑捕捉光标` 一行 → 显示器 → `宽度|高度` →
  `X|Y` → `☑画布跟随区域` → `[关闭]`；编辑用 `scheduleApply()` 防抖后统一写回。

---

## 8. 立即保存：为什么

libobs 只在**退出 / 手动保存 / 切换场景集合**时序列化到磁盘。用户改完区域没保存就崩溃，
设置就丢了。所以每次确认编辑都会调 `region_canvas_save_project()`，
它通过运行时解析的 `obs_frontend_save`（→ `OBSBasic::SaveProject()`）立刻落盘。

`region-canvas.c` 里前端 API 全部**运行时解析**（`GetModuleHandleA` + `GetProcAddress`），
因为 OBS 只装 `obs_frontend_api.dll` 而**不提供 `.lib`**：

```
obs_frontend_get_profile_config   → 就是前端 activeConfiguration（同一对象）
obs_frontend_reset_video          → OBSBasic::ResetVideo()
obs_frontend_get_current_scene    → ⚠️ 返回【新引用】，用完必须 obs_source_release()
obs_frontend_save                 → OBSBasic::SaveProject()
```

---

## 9. 构建

### 9.1 依赖

- Visual Studio 2022（MSVC v143，x64）
- CMake 3.20+ + Ninja
- libobs 头文件与 `obs.lib` 导入库（对应你要支持的 OBS 版本）
- Qt6（Core/Gui/Widgets），推荐 OBS 官方 `obs-deps` 的 Qt6 包

### 9.2 便捷方式

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build.ps1
# 或显式指定
powershell -ExecutionPolicy Bypass -File scripts\build.ps1 `
  -ObsIncludeDir "C:\obs-studio\libobs" `
  -ObsImportLib "C:\obs-studio\build\libobs\obs.lib" `
  -QtRoot "C:\obs-deps\Qt6"
```

产物：`build/obs-region-capture.dll`（约 111.5 KB）

### 9.3 手动方式

```powershell
cmake -S . -B build -G Ninja `
  -DOBS_INCLUDE_DIR=<libobs 头文件目录> `
  -DOBS_IMPORT_LIB=<obs.lib 路径> `
  -DQT_ROOT=<Qt6 前缀目录>
cmake --build build --config RelWithDebInfo
```

CMake 变量全部可选（为空时跳过对应设置）；`CMAKE_AUTOMOC` 已开，Qt 的 `Q_OBJECT` 无需额外处理。

### 9.4 部署布局

```
<OBS安装目录>/
├─ obs-plugins/64bit/obs-region-capture.dll
└─ data/obs-plugins/obs-region-capture/locale/{en-US.ini,zh-CN.ini}
```

**注意是 `obs-plugins\64bit`，不是 `bin\64bit`。** libobs 在
`libobs/obs-windows.c` 里注册的默认模块路径是 `../../obs-plugins/64bit` 与
`../../data/obs-plugins/%module%`，都相对 `obs64.exe` 所在目录；`bin\64bit` 只放
`obs64.exe` 与 Qt6。

---

## 10. 本地化

`OBS_MODULE_USE_DEFAULT_LOCALE(REGION_CAPTURE_MODULE, "en-US")`，模块名 `obs-region-capture`。
运行时查找顺序即 `<数据目录>\obs-plugins\obs-region-capture\locale\<语言>.ini`，
**locale 直接位于模块目录下，没有多余的 `data` 层级**。

代码里一律用 `obs_module_text("Key")`；新增文案的步骤是：

1. 在 `data/locale/en-US.ini` 与 `zh-CN.ini` 同时加键；
2. 代码里 `obs_module_text("Key")`（C）或 `region-settings-dialog.cpp` 里的 `T("Key")`（C++）；
3. 重新构建并部署 locale（安装器/脚本会同步）。

现有键见 `data/locale/zh-CN.ini`（界面文本共 22 条）。

---

## 11. 二次开发指引

**加一个设置项**（以「捕捉光标」为例，已实现，可作为模板）：

1. `region-capture.h`：`struct region_capture` 加字段；
2. `region-capture.c`：`region_defaults()` 给默认值 → `load_state_from_settings()` 读 →
   `region_save()` 写 → 影响子源的项在 `sync_monitors()` / `sync_monitor_cursor()` 里透传；
3. `region_capture_apply_settings()` 的签名与实现加该参数；
4. `region-settings-dialog.cpp`：建控件、`scheduleApply()` 里收集、`T("Key")` 取文案；
5. 两个 locale 文件加键；
6. 重新构建 + 部署 + 跑验收脚本（见 `docs/TESTING.md`）。

**加一个源级别行为**（不改 UI）：多数情况下只需动 `region-capture.c`，注意保持第 5 节三条不变式。

**改渲染逻辑**：只动 `region_video_render()`，但要记住 texrender 尺寸变化必须重建，
以及在 `selecting` 状态下必须不画。

---

## 12. 不要再踩的坑（速查）

详见 `docs/TESTING.md`，这里只列结论：

| # | 坑 | 结论 |
| --- | --- | --- |
| 1 | 子源显示器参数用错契约 | 用 `monitor_id` **字符串**（设备接口路径），没有 `monitor` INT 键 |
| 2 | locale 目录层级 | `<模块数据目录>\locale\*.ini`，无额外 `data` 层 |
| 3 | 场景集合加载不触发 `.update` | 状态初始化放 `create` |
| 4 | `obs_source_add_active_child` 在 `create` 里无效 | 挂到自己的 `.show`/`.hide` |
| 5 | 属性面板无法自定义布局 | 自己弹 Qt 窗口 |
| 6 | 前端 API 无 `.lib` | 运行时 `GetProcAddress` |
| 7 | 应用级模态窗口静默杀死绿框输入 | 插件内一律不用模态窗口 |
| 8 | 高 DPI 坐标不可往返 | 「没改就确认」要原样返回进入时的物理矩形 |
| 9 | 相对坐标模式下改画布顺序 | **先 reset 视频、后规整场景项** |
| 10 | `obs_frontend_get_current_scene()` 返回新引用 | 必须 `obs_source_release()`，否则退出 OBS 崩溃 |
| 11 | Qt 结构体成员不能叫 `slots` | 会被 Qt 关键字宏展开成语法错误，改名 `monitors` |
| 12 | 带 parent 的 Qt 窗口被 owner 最小化带走 | `showEvent()` 里清 `GWLP_HWNDPARENT` |

---

## 13. 相关文档

- `README.md` —— 项目总览、功能表、四种安装方式、工作原理
- `docs/USAGE.md` —— 面向用户的完整使用说明
- `docs/INSTALLER.md` —— exe 安装包说明与命令行参数
- `docs/TESTING.md` —— 测试方法、自动化脚本、每个坑的发现与修复过程
