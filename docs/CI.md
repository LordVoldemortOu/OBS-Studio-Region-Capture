# GitHub Actions 自动编译说明

本仓库已配置好 GitHub Actions：**把代码推送到 GitHub 后会自动编译出 Windows x64 的 `obs-region-capture.dll`**，并把可用产物上传到 Actions 的 Artifacts（打 tag 时还会自动创建 Release）。

## 一、上传 GitHub

在 `D:\CPP_project\OBS_plugin` 目录下执行：

```powershell
cd D:\CPP_project\OBS_plugin
git init
git add .
git commit -m "Initial import: obs-region-capture with CI"
git branch -M main
git remote add origin https://github.com/<你的用户名>/<你的仓库名>.git
git push -u origin main
```

> 仓库请保持 **Public** 或确认账号有 Actions 额度；私有仓库同样可用，只是受 GitHub 免费额度限制。

## 二、自动编译触发条件

`.github/workflows/build.yml` 在以下情况触发：

| 事件 | 行为 |
| --- | --- |
| `push` 到 `main` / `master` | 编译并上传 Artifacts |
| `pull_request` 到 `main` / `master` | 编译验证，不发布 |
| 推送任意 tag（如 `git tag 1.1.0 && git push origin 1.1.0`） | 编译 + 上传 Artifacts + 创建 GitHub Release |
| 在 Actions 页面手动点 **Run workflow** | 编译并上传 Artifacts |

## 三、CI 做了什么

1. `actions/checkout@v4` 拉取源码。
2. `cmake --preset windows-x64` 按 `buildspec.json` **自动下载/克隆依赖并构建 libobs**：
   - OBS 32.2.2 源码（git 浅克隆，按 tag）
   - `obs-deps` 预编译依赖（SHA256 校验）
   - Qt6（`obs-deps` 官方包，SHA256 校验）
   - 构建 `libobs` + `obs-frontend-api` 的 Development 组件
3. `cmake --build --preset windows-x64 --config RelWithDebInfo` 编译插件 DLL。
4. 把产物按 OBS 插件目录布局打包：

```
artifacts/
├─ obs-plugins/
│  └─ 64bit/
│     └─ obs-region-capture.dll
├─ data/
│  └─ obs-plugins/
│     └─ obs-region-capture/
│        └─ locale/{en-US.ini,zh-CN.ini}
├─ README.md
└─ COPYING
```

5. 同时上传一个 `obs-region-capture-windows-x64.zip`（可直接解压到 OBS 安装目录）。

## 四、下载编译产物

进入 GitHub 仓库 → **Actions** → 点击最新一次成功的 workflow run → 页面底部 **Artifacts**：

- `obs-region-capture-windows-x64-<commit>`：完整目录结构
- `obs-region-capture-windows-x64-zip`：单个 zip，解压后把里面的
  `obs-plugins\64bit\obs-region-capture.dll` 和 `data\obs-plugins\obs-region-capture\locale\`
  分别复制到 OBS 安装目录对应位置即可。

或者用 GitHub CLI：

```powershell
gh run list --workflow "Build OBS Plugin" --limit 5
gh run download <run-id> -D artifacts
```

## 五、依赖版本

写在 `buildspec.json`，升级 OBS 版本时改这里即可：

| 依赖 | 版本 |
| --- | --- |
| OBS Studio 源码 | 32.2.2 |
| obs-deps | 2026-07-15 |
| Qt6 | 2026-07-15 |
| 目标平台 | Windows x64 |

## 六、本地构建（同样可用）

需要 VS2022 + CMake 3.28+：

```powershell
cd D:\CPP_project\OBS_plugin
cmake --preset windows-x64
cmake --build --preset windows-x64 --config RelWithDebInfo
cmake --install build_x64 --prefix release --config RelWithDebInfo
```

首次配置会自动下载依赖并构建 libobs，耗时较长；之后增量构建很快。
