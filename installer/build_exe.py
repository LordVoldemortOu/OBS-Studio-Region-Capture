"""Build the standalone Windows installer exe for obs-region-capture.

	E:\\software\\python3\\python.exe installer\\build_exe.py

What it does:

  1. locates the freshly built plugin DLL and the locale files
  2. stages them under installer/payload/ together with a manifest.json that
     records the plugin version, the libobs version it was built against and
     the DLL md5 (the GUI reads all of that at runtime - nothing is hardcoded)
  3. generates installer/assets/icon.ico if it does not exist yet
  4. runs PyInstaller (one-file, windowed) and prints the resulting exe

Useful flags:

	--dll <path>        use a specific obs-region-capture.dll
	--skip-icon         do not (re)generate the icon
	--console           build with a console window (for debugging)
	--keep-payload      do not rebuild installer/payload/ from scratch

The repo is expected to sit next to its build output, but the machine-specific
build directory used by this project is also probed as a fallback.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent          # <repo>/installer
REPO = HERE.parent                              # <repo>
PAYLOAD = HERE / "payload"
ASSETS = HERE / "assets"
DIST = HERE / "dist"
WORK = HERE / "build"

PLUGIN_ID = "obs-region-capture"
EXE_NAME = "obs-region-capture-setup"

DLL_CANDIDATES = [
    REPO / "build" / (PLUGIN_ID + ".dll"),
    REPO / "out" / "build_x64" / "RelWithDebInfo" / (PLUGIN_ID + ".dll"),
    # machine-specific fallback used while developing this project
    Path(r"E:\WorkBuddy\obs-plugin-build\build") / (PLUGIN_ID + ".dll"),
]

# Qt/PySide6 subsystems this tool never touches. Dropping them keeps the
# one-file exe at a sane size instead of shipping the whole Qt SDK.
EXCLUDES = [
    "PySide6.QtWebEngineCore", "PySide6.QtWebEngineWidgets", "PySide6.QtWebEngineQuick",
    "PySide6.QtQml", "PySide6.QtQuick", "PySide6.QtQuickWidgets", "PySide6.QtQuick3D",
    "PySide6.Qt3DCore", "PySide6.Qt3DRender", "PySide6.Qt3DInput", "PySide6.Qt3DLogic",
    "PySide6.Qt3DAnimation", "PySide6.Qt3DExtras",
    "PySide6.QtCharts", "PySide6.QtDataVisualization", "PySide6.QtGraphs",
    "PySide6.QtMultimedia", "PySide6.QtMultimediaWidgets",
    "PySide6.QtPdf", "PySide6.QtPdfWidgets",
    "PySide6.QtDesigner", "PySide6.QtUiTools", "PySide6.QtHelp",
    "PySide6.QtTest", "PySide6.QtSql", "PySide6.QtOpenGL", "PySide6.QtOpenGLWidgets",
    "PySide6.QtBluetooth", "PySide6.QtNfc", "PySide6.QtPositioning", "PySide6.QtLocation",
    "PySide6.QtSerialPort", "PySide6.QtSensors", "PySide6.QtRemoteObjects", "PySide6.QtScxml",
    "PySide6.QtNetworkAuth", "PySide6.QtTextToSpeech", "PySide6.QtWebSockets",
    "PySide6.QtWebChannel", "PySide6.QtSvgWidgets", "PySide6.QtSpatialAudio",
    "PySide6.QtStateMachine", "PySide6.QtHttpServer", "PySide6.QtConcurrent",
    "tkinter", "unittest",
]


def md5_file(p: Path) -> str:
    h = hashlib.md5()
    with open(p, "rb") as f:
        for c in iter(lambda: f.read(1 << 16), b""):
            h.update(c)
    return h.hexdigest()


def find_dll(explicit: str) -> Path:
    if explicit:
        p = Path(explicit)
        if not p.is_file():
            sys.exit("找不到指定的 DLL：%s" % p)
        return p
    env = os.environ.get("OBS_REGION_CAPTURE_DLL")
    if env and Path(env).is_file():
        return Path(env)
    for c in DLL_CANDIDATES:
        if c.is_file():
            return c
    sys.exit("找不到已编译的插件 DLL。请先编译，或用 --dll <路径> 指定。\n已尝试：\n  "
             + "\n  ".join(str(c) for c in DLL_CANDIDATES))


def plugin_version() -> str:
    cmake = REPO / "CMakeLists.txt"
    if cmake.is_file():
        m = re.search(r"project\s*\([^)]*VERSION\s+([0-9][0-9.]*)", cmake.read_text(encoding="utf-8"))
        if m:
            return m.group(1)
    return "0.0.0"


def built_for_obs() -> str:
    spec = REPO / "buildspec.json"
    if spec.is_file():
        try:
            data = json.loads(spec.read_text(encoding="utf-8"))
            v = data.get("dependencies", {}).get("obs-studio", {}).get("version")
            if v:
                return str(v)
        except Exception:
            pass
    return ""


def make_icon() -> Path:
    """Draw the app icon (green capture frame on a dark tile) and save an .ico."""
    from PIL import Image, ImageDraw

    ASSETS.mkdir(parents=True, exist_ok=True)
    ico = ASSETS / "icon.ico"

    base = 512
    img = Image.new("RGBA", (base, base), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([0, 0, base - 1, base - 1], radius=int(base * 0.22), fill=(30, 34, 40, 255))

    m = int(base * 0.22)
    w = int(base * 0.085)
    d.rectangle([m, m, base - m - 1, base - m - 1], outline=(46, 230, 107, 255), width=w)

    # corner ticks make it read as a "capture frame"
    tick = int(base * 0.10)
    for (x0, y0, x1, y1) in [
        (m, m, m + tick, m), (m, m, m, m + tick),
        (base - m - 1 - tick, m, base - m - 1, m), (base - m - 1, m, base - m - 1, m + tick),
        (m, base - m - 1, m + tick, base - m - 1), (m, base - m - 1 - tick, m, base - m - 1),
        (base - m - 1 - tick, base - m - 1, base - m - 1, base - m - 1),
        (base - m - 1, base - m - 1 - tick, base - m - 1, base - m - 1),
    ]:
        d.line([x0, y0, x1, y1], fill=(46, 230, 107, 255), width=w)

    r = int(base * 0.10)
    cx, cy = base - m - int(r * 1.9), m + int(r * 1.9)
    d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=(255, 77, 79, 255))

    img.save(ico, format="ICO",
             sizes=[(256, 256), (128, 128), (64, 64), (48, 48), (32, 32), (16, 16)])
    return ico


def stage_payload(dll: Path, version: str, obs_ver: str) -> dict:
    if PAYLOAD.exists():
        shutil.rmtree(PAYLOAD)
    (PAYLOAD / "locale").mkdir(parents=True, exist_ok=True)

    shutil.copy2(dll, PAYLOAD / (PLUGIN_ID + ".dll"))

    locales = sorted((REPO / "data" / "locale").glob("*.ini"))
    if not locales:
        sys.exit("找不到语言文件：%s" % (REPO / "data" / "locale"))
    for ini in locales:
        shutil.copy2(ini, PAYLOAD / "locale" / ini.name)

    manifest = {
        "plugin_id": PLUGIN_ID,
        "plugin_name": "区域捕捉 (Region Capture)",
        "plugin_version": version,
        "built_for_obs": obs_ver,
        "built_at": time.strftime("%Y-%m-%d %H:%M:%S"),
        "dll_md5": md5_file(PAYLOAD / (PLUGIN_ID + ".dll")),
        "dll_size": (PAYLOAD / (PLUGIN_ID + ".dll")).stat().st_size,
        "locales": [p.name for p in locales],
    }
    (PAYLOAD / "manifest.json").write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")
    return manifest


def main() -> int:
    ap = argparse.ArgumentParser(description="Build obs-region-capture-setup.exe")
    ap.add_argument("--dll", default="")
    ap.add_argument("--console", action="store_true", help="keep a console window")
    ap.add_argument("--skip-icon", action="store_true")
    ap.add_argument("--keep-payload", action="store_true")
    args = ap.parse_args()

    dll = find_dll(args.dll)
    version = plugin_version()
    obs_ver = built_for_obs()

    print("插件 DLL   : %s (%d 字节)" % (dll, dll.stat().st_size))
    print("插件版本   : %s" % version)
    print("目标 OBS   : %s" % (obs_ver or "(未知)"))

    if not args.keep_payload:
        man = stage_payload(dll, version, obs_ver)
        print("payload    : %s" % PAYLOAD)
        for p in sorted(PAYLOAD.rglob("*")):
            if p.is_file():
                print("             %-28s %8d" % (p.relative_to(PAYLOAD), p.stat().st_size))
        print("DLL md5    : %s" % man["dll_md5"])
    else:
        print("payload    : 沿用现有 %s" % PAYLOAD)

    icon = ASSETS / "icon.ico"
    if args.skip_icon:
        print("图标       : 跳过")
    else:
        icon = make_icon()
        print("图标       : %s (%d 字节)" % (icon, icon.stat().st_size))

    for d in (DIST, WORK):
        if d.exists():
            shutil.rmtree(d)

    cmd = [
        sys.executable, "-m", "PyInstaller",
        "--noconfirm", "--clean", "--onefile",
        "--console" if args.console else "--noconsole",
        "--name", EXE_NAME,
        "--add-data", "%s%s%s" % (PAYLOAD, os.pathsep, "payload"),
        "--add-data", "%s%s%s" % (icon, os.pathsep, "assets"),
        "--distpath", str(DIST),
        "--workpath", str(WORK),
        "--specpath", str(HERE),
    ]
    for mod in EXCLUDES:
        cmd += ["--exclude-module", mod]
    if icon.is_file():
        cmd += ["--icon", str(icon)]
    cmd.append(str(HERE / "obs_plugin_installer.py"))

    print("\n运行 PyInstaller…")
    env = dict(os.environ)
    env.pop("PYTHONPATH", None)
    proc = subprocess.run(cmd, cwd=str(HERE), env=env, capture_output=True, text=True,
                          encoding="utf-8", errors="replace")
    log = HERE / "pyinstaller.log"
    log.write_text((proc.stdout or "") + "\n" + (proc.stderr or ""), encoding="utf-8")

    exe = DIST / (EXE_NAME + ".exe")
    if proc.returncode != 0 or not exe.is_file():
        print("PyInstaller 失败（退出码 %s），完整输出见 %s" % (proc.returncode, log))
        tail = (proc.stderr or proc.stdout or "").strip().splitlines()[-25:]
        for line in tail:
            print("   " + line)
        return 1

    print("PyInstaller 日志：%s" % log)
    print("")
    print("=== 构建完成 ===")
    print("exe : %s" % exe)
    print("大小: %.1f MB" % (exe.stat().st_size / 1024 / 1024))
    print("时间: %s" % time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(exe.stat().st_mtime)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
