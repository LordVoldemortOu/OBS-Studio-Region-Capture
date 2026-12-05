"""OBS region-capture plugin installer (PySide6 GUI).

What it does, in the order the user asked for:

  1. find every OBS Studio installation on the machine
     (registry -> uninstall entry -> the usual directories -> a running obs64.exe)
  2. read that installation's version straight out of obs64.exe's version
     resource and decide whether this plugin can be installed into it
  3. copy obs-region-capture.dll into <OBS>\\obs-plugins\\64bit and the locale
     files into <OBS>\\data\\obs-plugins\\obs-region-capture\\locale
  4. elevate itself (UAC) when the target lives under Program Files

Layout expected next to the exe / inside the PyInstaller bundle:

    payload/obs-region-capture.dll
    payload/locale/*.ini
    payload/manifest.json

The module is also usable head-less:

    obs-plugin-setup.exe --silent --obs "e:\\Program Files\\obs-studio" --result out.json
    obs-plugin-setup.exe --silent --obs <dir> --uninstall
    obs-plugin-setup.exe --check --obs <dir>          (prints JSON to --result)
"""

from __future__ import annotations

import ctypes
import ctypes.wintypes as wt
import hashlib
import json
import os
import shutil
import sys
import time
import traceback
from pathlib import Path

# --------------------------------------------------------------------------
# identity / constants
# --------------------------------------------------------------------------

APP_TITLE = "OBS 区域捕捉插件安装程序"
PLUGIN_ID = "obs-region-capture"
#: after the 2026-10-01 rename the old module must be cleaned up, otherwise
#: OBS ends up with two sources registered under different ids
LEGACY_IDS = ("obs-ocam-region-capture",)
#: `obs_source_info.id` values - what actually appears in a scene collection
SOURCE_IDS = ("region_capture", "ocam_region_capture")

FALLBACK_MANIFEST = {
    "plugin_id": PLUGIN_ID,
    "plugin_name": "区域捕捉 (Region Capture)",
    "plugin_version": "1.1.0",
    "built_for_obs": "32.2.2",
    "built_at": "",
    "dll_md5": "",
}


# --------------------------------------------------------------------------
# small helpers
# --------------------------------------------------------------------------

def is_admin() -> bool:
    try:
        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        return False


def md5_file(path: Path) -> str:
    h = hashlib.md5()
    try:
        with open(path, "rb") as f:
            for chunk in iter(lambda: f.read(1 << 16), b""):
                h.update(chunk)
    except OSError:
        return ""
    return h.hexdigest()


def human_size(n: int) -> str:
    for unit in ("B", "KB", "MB", "GB"):
        if n < 1024 or unit == "GB":
            return "%.1f %s" % (n, unit) if unit != "B" else "%d B" % n
        n /= 1024.0
    return "%d B" % n


def clean_version(text: str) -> str:
    """'10.0.26100.8972 (WinBuild.160101.0800)' -> '10.0.26100.8972'."""
    if not text:
        return ""
    return str(text).split()[0].split("(")[0].strip().rstrip(".")


def parse_version(text: str) -> tuple:
    """'32.2.2' / '32.2.2.0' -> (32, 2, 2). Stops at the first junk component."""
    text = clean_version(text)
    if not text:
        return ()
    parts = []
    for chunk in text.replace("-", ".").split("."):
        digits = "".join(c for c in chunk if c.isdigit())
        if not digits:
            break
        parts.append(int(digits))
    return tuple(parts[:4])


def version_str(v: tuple) -> str:
    return ".".join(str(x) for x in v) if v else "未知"


# --------------------------------------------------------------------------
# resource / payload resolution
# --------------------------------------------------------------------------

def resource_root() -> Path:
    """Directory that *contains* `payload/` (PyInstaller aware).

    `OBS_REGION_CAPTURE_PAYLOAD` may point straight at a payload directory -
    handy for exercising the installer from source.
    """
    override = os.environ.get("OBS_REGION_CAPTURE_PAYLOAD")
    if override:
        p = Path(override)
        if (p / (PLUGIN_ID + ".dll")).is_file():
            return p.parent
    base = getattr(sys, "_MEIPASS", None)
    if base:
        return Path(base)
    return Path(__file__).resolve().parent


def payload_dir() -> Path:
    return resource_root() / "payload"


def load_manifest() -> dict:
    man = dict(FALLBACK_MANIFEST)
    p = payload_dir() / "manifest.json"
    if p.is_file():
        try:
            man.update(json.loads(p.read_text(encoding="utf-8")))
        except Exception:
            pass
    return man


def payload_files() -> dict:
    """{'dll': Path, 'locale': [Path, ...]} - raises if the payload is broken."""
    root = payload_dir()
    dll = root / (PLUGIN_ID + ".dll")
    locale_dir = root / "locale"
    locales = sorted(locale_dir.glob("*.ini")) if locale_dir.is_dir() else []
    if not dll.is_file():
        raise RuntimeError("安装包内部缺少插件文件：%s" % dll)
    return {"dll": dll, "locale_dir": locale_dir, "locales": locales}


# --------------------------------------------------------------------------
# OBS discovery
# --------------------------------------------------------------------------

def _file_version(path: Path) -> dict:
    """ProductVersion / FileVersion / ProductName out of a PE resource."""
    out = {}
    sp = str(path)
    if not path.is_file():
        return out
    try:
        size = ctypes.windll.version.GetFileVersionInfoSizeW(sp, None)
        if not size:
            return out
        buf = ctypes.create_string_buffer(size)
        if not ctypes.windll.version.GetFileVersionInfoW(sp, 0, size, buf):
            return out
        ptr = ctypes.c_void_p()
        ln = ctypes.c_uint()
        for name in ("ProductVersion", "FileVersion", "ProductName"):
            sub = "\\StringFileInfo\\040904B0\\" + name
            if ctypes.windll.version.VerQueryValueW(buf, sub, ctypes.byref(ptr), ctypes.byref(ln)) and ln.value:
                out[name] = ctypes.wstring_at(ptr.value, ln.value).rstrip("\x00")
        if "FileVersion" not in out:
            if ctypes.windll.version.VerQueryValueW(buf, "\\", ctypes.byref(ptr), ctypes.byref(ln)) and ln.value:
                fixed = ctypes.cast(ptr, ctypes.POINTER(ctypes.c_uint32 * 13)).contents
                out["FileVersion"] = "%d.%d.%d.%d" % (
                    fixed[2] >> 16, fixed[2] & 0xFFFF, fixed[1] >> 16, fixed[1] & 0xFFFF)
    except Exception:
        pass
    return out


def is_obs_dir(path: Path) -> bool:
    return (path / "bin" / "64bit" / "obs64.exe").is_file()


def running_obs_pids() -> list:
    """PIDs of running obs64.exe processes (no tasklist: its output is GBK)."""
    TH32CS_SNAPPROCESS = 0x00000002

    class PROCESSENTRY32(ctypes.Structure):
        _fields_ = [("dwSize", wt.DWORD), ("cntUsage", wt.DWORD),
                    ("th32ProcessID", wt.DWORD),
                    ("th32DefaultHeapID", ctypes.POINTER(wt.ULONG)),
                    ("th32ModuleID", wt.DWORD), ("cntThreads", wt.DWORD),
                    ("th32ParentProcessID", wt.DWORD), ("pcPriClassBase", wt.LONG),
                    ("dwFlags", wt.DWORD), ("szExeFile", ctypes.c_char * 260)]

    pids = []
    snap = ctypes.windll.kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    if snap in (0, -1):
        return pids
    entry = PROCESSENTRY32()
    entry.dwSize = ctypes.sizeof(PROCESSENTRY32)
    try:
        ok = ctypes.windll.kernel32.Process32First(snap, ctypes.byref(entry))
        while ok:
            name = entry.szExeFile.decode("ascii", "ignore").lower()
            if name in ("obs64.exe", "obs32.exe"):
                pids.append(int(entry.th32ProcessID))
            ok = ctypes.windll.kernel32.Process32Next(snap, ctypes.byref(entry))
    finally:
        ctypes.windll.kernel32.CloseHandle(snap)
    return pids


def kill_obs() -> list:
    """Terminate every obs64.exe. Returns the PIDs that were killed."""
    killed = []
    for pid in running_obs_pids():
        PROCESS_TERMINATE = 0x0001
        h = ctypes.windll.kernel32.OpenProcess(PROCESS_TERMINATE, False, pid)
        if not h:
            continue
        try:
            if ctypes.windll.kernel32.TerminateProcess(h, 0):
                killed.append(pid)
        finally:
            ctypes.windll.kernel32.CloseHandle(h)
    return killed


def is_locked(path: Path) -> bool:
    """True if the file cannot be replaced right now (loaded by a process).

    A DLL that some process has mapped cannot be opened for writing, and
    os.replace() on it raises PermissionError. Probing first lets us fail
    *before* touching the working installation.

    Directories are never "locked" here: opening a directory with CreateFileW
    needs FILE_FLAG_BACKUP_SEMANTICS, so probing one would always fail and make
    every install look blocked.
    """
    if not path.is_file():
        return False
    GENERIC_WRITE = 0x40000000
    OPEN_EXISTING = 3
    INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    # WITHOUT these prototypes ctypes returns the handle as a 32-bit int, so
    # INVALID_HANDLE_VALUE (0xFFFFFFFFFFFFFFFF) never matches and a locked file
    # silently looks writable - which is how an uninstall ends up half-done.
    k32.CreateFileW.restype = ctypes.c_void_p
    k32.CreateFileW.argtypes = [wt.LPCWSTR, wt.DWORD, wt.DWORD, ctypes.c_void_p,
                                wt.DWORD, wt.DWORD, ctypes.c_void_p]
    k32.CloseHandle.argtypes = [ctypes.c_void_p]
    h = k32.CreateFileW(str(path), GENERIC_WRITE, 0, None, OPEN_EXISTING, 0, None)
    if h is None or h == INVALID_HANDLE_VALUE:
        return True
    k32.CloseHandle(h)
    return False


def locked_paths(paths) -> list:
    return [p for p in paths if is_locked(Path(p))]


def appdata_plugin_config_dir(module_id: str):
    """Where OBS stores per-module config (obs_module_config_path), or None."""
    appdata = os.environ.get("APPDATA") or ""
    if not appdata:
        return None
    return Path(appdata) / "obs-studio" / "plugin_config" / module_id


def _registry_candidates() -> list:
    import winreg

    found = []
    for hive, sub in [
        (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\OBS Studio"),
        (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\OBS Studio"),
        (winreg.HKEY_CURRENT_USER, r"SOFTWARE\OBS Studio"),
    ]:
        try:
            with winreg.OpenKey(hive, sub) as key:
                try:
                    val, _ = winreg.QueryValueEx(key, "")
                    if val:
                        found.append((str(val), "注册表 %s" % sub))
                except OSError:
                    pass
                for name in ("InstallLocation", "InstallDir", "Path"):
                    try:
                        val, _ = winreg.QueryValueEx(key, name)
                        if val:
                            found.append((str(val), "注册表 %s\\%s" % (sub, name)))
                    except OSError:
                        pass
        except OSError:
            pass

    # the uninstall entry carries DisplayIcon sometimes
    for sub in (r"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall",
                r"SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall"):
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, sub) as root:
                i = 0
                while True:
                    try:
                        child = winreg.EnumKey(root, i)
                        i += 1
                    except OSError:
                        break
                    try:
                        with winreg.OpenKey(root, child) as sk:
                            name = winreg.QueryValueEx(sk, "DisplayName")[0]
                            if "OBS" not in str(name):
                                continue
                            for key_name in ("InstallLocation", "DisplayIcon"):
                                try:
                                    val = str(winreg.QueryValueEx(sk, key_name)[0])
                                except OSError:
                                    continue
                                if not val:
                                    continue
                                candidate = val.split('"')[1] if val.startswith('"') else val
                                candidate = candidate.split(",")[0]
                                if key_name == "DisplayIcon":
                                    candidate = str(Path(candidate).parent.parent.parent)
                                found.append((candidate, "卸载信息 %s" % child))
                    except OSError:
                        pass
        except OSError:
            pass
    return found


def _running_obs_dir() -> list:
    """Where does the currently running obs64.exe live?"""
    out = []
    PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
    PROCESS_VM_READ = 0x0010
    for pid in running_obs_pids():
        h = ctypes.windll.kernel32.OpenProcess(
            PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, False, pid)
        if not h:
            continue
        try:
            buf = ctypes.create_unicode_buffer(32768)
            size = wt.DWORD(32768)
            if ctypes.windll.kernel32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)):
                # <obs>\bin\64bit\obs64.exe -> <obs>
                out.append((str(Path(buf.value).parent.parent.parent), "正在运行的 OBS 进程"))
        finally:
            ctypes.windll.kernel32.CloseHandle(h)
    return out


def _common_dirs() -> list:
    out = []
    for env, sub in (("ProgramFiles", "obs-studio"), ("ProgramFiles(x86)", "obs-studio"),
                     ("LOCALAPPDATA", r"Programs\obs-studio"), ("ProgramW6432", "obs-studio")):
        base = os.environ.get(env)
        if base:
            out.append((str(Path(base) / sub), "默认安装目录 %" + env + "%"))
    # also walk one level of drive roots for a portable copy
    for drive in ("C:", "D:", "E:", "F:"):
        out.append((drive + r"\obs-studio", "常见位置 %s" % drive))
        out.append((drive + r"\OBS", "常见位置 %s" % drive))
    return out


def discover_obs(extra: str = "") -> list:
    """Every usable OBS installation, best candidate first.

    Returns [{'path': Path, 'source': str, 'version': str, 'version_tuple': (..),
              'plugin': {...}}, ...]
    """
    seen = set()
    results = []

    ordered = []
    if extra:
        ordered.append((extra, "手动指定"))
    ordered += _registry_candidates()
    ordered += _running_obs_dir()
    ordered += _common_dirs()

    for raw, source in ordered:
        if not raw:
            continue
        try:
            path = Path(str(raw)).expanduser()
        except Exception:
            continue
        try:
            key = str(path.resolve()).lower()
        except OSError:
            key = str(path).lower()
        if key in seen:
            continue
        seen.add(key)
        if not is_obs_dir(path):
            continue
        results.append(probe_obs(path, source))
    return results


def plugin_state(obs_dir: Path, manifest: dict) -> dict:
    """What is currently deployed in that OBS installation?"""
    bin_dir = obs_dir / "obs-plugins" / "64bit"
    dll = bin_dir / (PLUGIN_ID + ".dll")
    data_dir = obs_dir / "data" / "obs-plugins" / PLUGIN_ID
    locale_dir = data_dir / "locale"

    st = {
        "installed": dll.is_file(),
        "dll": dll,
        "dll_size": 0,
        "dll_md5": "",
        "same_as_payload": False,
        "locale_dir": locale_dir,
        "locales": sorted(p.name for p in locale_dir.glob("*.ini")) if locale_dir.is_dir() else [],
        "legacy": [str(bin_dir / (lid + ".dll")) for lid in LEGACY_IDS
                   if (bin_dir / (lid + ".dll")).is_file()],
        "scratch": sorted(str(p) for p in bin_dir.glob(".region-capture-*")),
        "writable": False,
        "bin_dir_exists": bin_dir.is_dir(),
    }
    if st["installed"]:
        st["dll_size"] = dll.stat().st_size
        st["dll_md5"] = md5_file(dll)
        st["same_as_payload"] = bool(manifest.get("dll_md5")) and st["dll_md5"] == manifest["dll_md5"]

    probe = bin_dir / (".region-capture-write-test-%d.tmp" % os.getpid())
    try:
        bin_dir.mkdir(parents=True, exist_ok=True)
        with open(probe, "wb") as f:
            f.write(b"x")
        probe.unlink()
        st["writable"] = True
    except Exception:
        st["writable"] = False
    try:
        probe.unlink()
    except Exception:
        pass
    return st


def probe_obs(obs_dir: Path, source: str = "") -> dict:
    info = _file_version(obs_dir / "bin" / "64bit" / "obs64.exe")
    ver = clean_version(info.get("FileVersion") or info.get("ProductVersion") or "")
    return {
        "path": obs_dir,
        "source": source,
        "version": ver,
        "version_tuple": parse_version(ver),
        "product": info.get("ProductName", ""),
    }


# --------------------------------------------------------------------------
# compatibility verdict
# --------------------------------------------------------------------------

STATUS_OK = "ok"
STATUS_WARN = "warn"
STATUS_BAD = "bad"


def verdict(info: dict, manifest: dict, force: bool = False) -> dict:
    """Decide whether the plugin may be installed into `info`'s OBS."""
    built = parse_version(manifest.get("built_for_obs", ""))
    got = info.get("version_tuple") or ()
    res = {"level": STATUS_OK, "headline": "", "detail": ""}

    if not got:
        res.update(level=STATUS_WARN,
                   headline="无法读取 OBS 版本，仍然可以安装",
                   detail="没有从 obs64.exe 里读到版本信息。只要这是 64 位 OBS Studio，"
                          "插件通常仍能加载；若启动后插件列表里没有「区域捕捉」，请确认 OBS 版本。")
        return res

    if not built:
        res.update(level=STATUS_WARN, headline="安装包未记录目标版本",
                   detail="将按原样安装。")
        return res

    if got[:1] == built[:1]:
        if got == built:
            res.update(level=STATUS_OK,
                       headline="检测到 OBS Studio %s，可以安装" % version_str(got),
                       detail="与该插件的构建目标 libobs %s 完全一致。" % version_str(built))
        else:
            newer = got > built
            res.update(level=STATUS_OK,
                       headline="检测到 OBS Studio %s，可以安装" % version_str(got),
                       detail=("插件构建于 libobs %s；主版本相同（%d.x），ABI 兼容，可以加载。"
                               % (version_str(built), built[0])))
            if newer:
                res["detail"] += " 当前 OBS 比插件新，如遇异常请同步更新插件。"
            else:
                res["detail"] += " 当前 OBS 比插件旧，建议先升级 OBS。"
        return res

    # different major version -> libobs API major differs, plugins are not
    # ABI-compatible across that boundary
    res.update(level=STATUS_BAD,
               headline="OBS Studio %s 与本插件不兼容" % version_str(got),
               detail="插件是针对 libobs %s（API 主版本 %d）构建的，而本机 OBS 的 API 主版本是 %d。"
                      "跨主版本时插件的二进制接口不保证兼容，安装后可能无法加载甚至导致 OBS 崩溃。"
                      % (version_str(built), built[0], got[0]))
    if force:
        res["level"] = STATUS_WARN
        res["headline"] += "（已勾选强制安装）"
    return res


# --------------------------------------------------------------------------
# install / uninstall
# --------------------------------------------------------------------------

class Installer:
    """Runs the actual file operations. Every step appends to `log`."""

    def __init__(self, obs_dir: Path, manifest: dict, payload: dict, force: bool = False):
        self.obs = Path(obs_dir)
        self.manifest = manifest
        self.payload = payload
        self.force = force
        self.log = []
        self.errors = []

    def _step(self, msg):
        self.log.append("%s  %s" % (time.strftime("%H:%M:%S"), msg))

    # -- helpers ----------------------------------------------------------
    @property
    def bin_dir(self) -> Path:
        return self.obs / "obs-plugins" / "64bit"

    @property
    def data_dir(self) -> Path:
        return self.obs / "data" / "obs-plugins" / PLUGIN_ID

    @property
    def locale_dir(self) -> Path:
        return self.data_dir / "locale"

    def _copy(self, src: Path, dst: Path):
        dst.parent.mkdir(parents=True, exist_ok=True)
        tmp = dst.with_name(dst.name + ".new")
        shutil.copy2(src, tmp)
        os.replace(tmp, dst)
        self._step("已写入  %s  (%s)" % (dst, human_size(dst.stat().st_size)))

    def _remove(self, path: Path) -> bool:
        """Delete a file or tree. Returns True if something was actually there."""
        if not path.exists():
            return False
        if path.is_dir():
            shutil.rmtree(path)
        else:
            try:
                os.chmod(path, 0o666)
            except OSError:
                pass
            path.unlink()
        self._step("已删除  %s" % path)
        return True

    # -- inventory: what is on disk, what is locked, what is left over -----
    def owned_paths(self) -> list:
        """Every path this plugin can own: current + legacy + temp variants."""
        out = []
        for pid in (PLUGIN_ID,) + tuple(LEGACY_IDS):
            out.append(self.bin_dir / (pid + ".dll"))
            for suffix in (".new", ".old", ".pdb"):
                out.append(self.bin_dir / (pid + ".dll" + suffix))
            out.append(self.obs / "data" / "obs-plugins" / pid)
        # our own write-permission probe files, should one survive a crash
        if self.bin_dir.is_dir():
            out.extend(sorted(self.bin_dir.glob(".region-capture-*")))
        return out

    def residue(self) -> list:
        """Paths of ours that still exist - the definition of "not clean"."""
        return [p for p in self.owned_paths() if p.exists()]

    def existing(self) -> dict:
        """Describe whatever is installed right now."""
        dll = self.bin_dir / (PLUGIN_ID + ".dll")
        st = {"any": False, "installed": dll.is_file(), "md5": "", "same": False,
              "legacy": [], "leftovers": [], "residue": []}
        if st["installed"]:
            st["md5"] = md5_file(dll)
            st["same"] = bool(self.manifest.get("dll_md5")) and \
                st["md5"] == self.manifest.get("dll_md5")
        for pid in LEGACY_IDS:
            if (self.bin_dir / (pid + ".dll")).is_file():
                st["legacy"].append(pid + ".dll")
            if (self.obs / "data" / "obs-plugins" / pid).exists():
                st["legacy"].append("data\\obs-plugins\\" + pid)
        for p in self.owned_paths():
            if not p.exists() or p == dll or p == self.data_dir:
                continue
            if any(lid in str(p) for lid in LEGACY_IDS):
                continue  # already reported as legacy
            st["leftovers"].append(str(p))
        st["residue"] = [str(p) for p in self.residue()]
        st["any"] = bool(st["residue"])
        return st

    def remove_installation(self, quiet: bool = False) -> list:
        """Clean removal of every trace of the plugin.

        Refuses to start when anything is locked, so a half-removed install
        (the classic "uninstall left the DLL behind") cannot happen. Audits the
        result and raises if anything is left, i.e. "clean" is enforced, not
        assumed.
        """
        stuck = locked_paths(self.owned_paths())
        if stuck:
            raise RuntimeError(
                "下列文件正被其它进程占用，无法干净卸载：\n  " +
                "\n  ".join(str(p) for p in stuck) +
                "\n\n请先完全退出 OBS Studio（以及可能扫描该目录的安全软件）后重试。")

        removed = []
        for p in self.owned_paths():
            try:
                if self._remove(p):
                    removed.append(p)
            except OSError as e:
                raise RuntimeError(
                    "删除 %s 失败：%s\n\n"
                    "请确认 OBS Studio 已完全退出后重试。" % (p, e)) from e

        cfg = appdata_plugin_config_dir(PLUGIN_ID)
        if cfg is not None and cfg.exists() and self._remove(cfg):
            removed.append(cfg)

        left = self.residue()
        if left:
            raise RuntimeError("卸载后仍有残留，已中止：\n  " +
                               "\n  ".join(str(p) for p in left))
        if not removed and not quiet:
            self._step("没有发现已安装的插件，磁盘上本来就没有")
        return removed

    # -- operations -------------------------------------------------------
    def _ensure_obs_closed(self, close_obs: bool, action: str = "写入"):
        """OBS holds the DLL open; either close it or fail before touching disk."""
        if not running_obs_pids():
            return
        if not close_obs:
            raise RuntimeError("OBS 正在运行，插件 DLL 被占用，无法%s。\n"
                               "请先完全退出 OBS Studio，"
                               "或勾选「安装前自动关闭 OBS」。" % action)
        pids = kill_obs()
        self._step("已结束正在运行的 OBS：%s" % (", ".join("pid %d" % p for p in pids) or "无"))
        for _ in range(24):
            if not running_obs_pids():
                break
            time.sleep(0.25)
        if running_obs_pids():
            raise RuntimeError("OBS 进程仍未退出，插件 DLL 无法%s。" % action)
        # the process is gone but Windows may still hold the mapping briefly -
        # this is what makes an overwrite install fail intermittently
        target = self.bin_dir / (PLUGIN_ID + ".dll")
        for _ in range(40):
            if not is_locked(target):
                return
            time.sleep(0.25)
        raise RuntimeError("OBS 已退出，但插件 DLL 仍被系统占用，无法%s。" % action)

    def check(self):
        if not is_obs_dir(self.obs):
            raise RuntimeError("这里不是 OBS 安装目录（找不到 bin\\64bit\\obs64.exe）：%s" % self.obs)
        self._step("目标 OBS：%s" % self.obs)
        info = probe_obs(self.obs)
        self._step("OBS 版本：%s" % (info["version"] or "未知"))
        v = verdict(info, self.manifest, self.force)
        self._step("兼容性判定：%s" % v["headline"])
        if v["level"] == STATUS_BAD:
            raise RuntimeError(v["headline"] + "\n" + v["detail"] +
                               "\n\n如果要强行安装，请勾选「强制安装」。")
        if v["level"] == STATUS_WARN:
            self._step("提示：" + v["detail"])
        if not self.manifest.get("built_for_obs"):
            self._step("警告：安装包未记录目标 OBS 版本")

    def install(self, close_obs: bool = False, remove_old: bool = True):
        self._step("=== 开始安装 %s %s ===" % (
            self.manifest.get("plugin_name", PLUGIN_ID), self.manifest.get("plugin_version", "")))

        self._ensure_obs_closed(close_obs, "写入")
        self.check()

        if self.force:
            self._step("已勾选强制安装：跳过版本兼容阻断")

        st = self.existing()
        if st["installed"]:
            self._step("检测到已安装的「区域捕捉」：md5 %s（与本次安装包%s）" % (
                st["md5"][:12] or "?", "一致" if st["same"] else "不同，将被更新"))
        for item in st["legacy"]:
            self._step("检测到旧版残留：%s" % item)
        if st["leftovers"]:
            self._step("检测到上次安装的残留：%s" % ", ".join(st["leftovers"]))

        if remove_old and st["any"]:
            self._step("覆盖安装：先自动干净卸载旧版本…")
            removed = self.remove_installation(quiet=True)
            self._step("旧版本已干净移除（%d 项），确认磁盘上已无残留" % len(removed))
        elif st["any"]:
            # user asked to keep the old files in place: only sweep garbage that
            # can never be wanted, so the overwrite still lands on a clean slate
            keep = {self.bin_dir / (PLUGIN_ID + ".dll"), self.data_dir}
            for p in self.owned_paths():
                if p.exists() and p not in keep:
                    self._remove(p)
            self._step("覆盖安装：保留原有文件，直接覆盖写入")
        else:
            self._step("未检测到旧版本，执行全新安装")

        self._copy(self.payload["dll"], self.bin_dir / (PLUGIN_ID + ".dll"))
        for ini in self.payload["locales"]:
            self._copy(ini, self.locale_dir / ini.name)

        self.verify_installed()
        self._step("=== 安装完成 ===")
        self._step("重新启动 OBS Studio，在「来源」里添加「区域捕捉」即可。")

    def verify_installed(self):
        """Post-conditions: correct bytes, all locales, and nothing else left."""
        dll = self.bin_dir / (PLUGIN_ID + ".dll")
        if not dll.is_file():
            raise RuntimeError("安装失败：找不到 %s" % dll)
        want = self.manifest.get("dll_md5") or md5_file(self.payload["dll"])
        got = md5_file(dll)
        if want and got != want:
            raise RuntimeError("安装后校验失败：DLL 校验值不一致（%s != %s）。" % (got[:12], want[:12]))
        self._step("校验通过  md5=%s" % got)

        missing = [p.name for p in self.payload["locales"]
                   if not (self.locale_dir / p.name).is_file()]
        if missing:
            raise RuntimeError("语言文件缺失：%s" % ", ".join(missing))

        allowed = {dll, self.data_dir}
        stray = [p for p in self.owned_paths() if p.exists() and p not in allowed]
        if stray:
            raise RuntimeError("安装目录里还残留着旧文件，已中止：\n  " +
                               "\n  ".join(str(p) for p in stray))

    def uninstall(self, close_obs: bool = False, purge_config: bool = False):
        self._step("=== 开始卸载 ===")
        self._ensure_obs_closed(close_obs, "卸载")
        removed = self.remove_installation()
        if removed:
            self._step("共移除 %d 项，磁盘上已无残留" % len(removed))
        if purge_config:
            self._purge_user_config()
        self._step("残留检查：安装目录 / 数据目录 / 模块配置目录 均已清空")
        self._step("=== 卸载完成（干净卸载）===")

    # -- optional: user data (scene collections, hotkeys) ------------------
    @staticmethod
    def _collect_source_names(node, names: set):
        if isinstance(node, list):
            for item in node:
                Installer._collect_source_names(item, names)
        elif isinstance(node, dict):
            if node.get("id") in SOURCE_IDS and isinstance(node.get("name"), str):
                names.add(node["name"])
            for v in node.values():
                Installer._collect_source_names(v, names)

    @staticmethod
    def _strip_node(node, names: set) -> int:
        """Drop our sources and every reference to them, in place."""
        removed = 0
        if isinstance(node, list):
            keep = []
            for item in node:
                if isinstance(item, dict) and (
                        item.get("id") in SOURCE_IDS or
                        ("id" not in item and item.get("name") in names)):
                    removed += 1
                    continue
                removed += Installer._strip_node(item, names)
                keep.append(item)
            node[:] = keep
        elif isinstance(node, dict):
            for v in node.values():
                removed += Installer._strip_node(v, names)
        return removed

    def _purge_user_config(self) -> list:
        """Remove the plugin's sources from scene collections + stale hotkeys.

        This is *user data*, so it only ever runs when explicitly asked for, and
        every file it touches is backed up next to the original first.
        """
        appdata = os.environ.get("APPDATA") or ""
        if not appdata:
            self._step("跳过场景集合清理：找不到 %APPDATA%")
            return []
        stamp = time.strftime("%Y%m%d-%H%M%S")
        touched = []

        scenes = Path(appdata) / "obs-studio" / "basic" / "scenes"
        for path in sorted(scenes.glob("*.json")):
            try:
                data = json.loads(path.read_text(encoding="utf-8"))
            except Exception:
                continue
            names = set()
            self._collect_source_names(data, names)
            if not names:
                continue
            hit = self._strip_node(data, names)
            if not hit:
                continue
            bak = path.with_name(path.name + ".bak-region-capture-" + stamp)
            shutil.copy2(path, bak)
            path.write_text(json.dumps(data, ensure_ascii=False, indent=4), encoding="utf-8")
            self._step("场景集合 %s：移除 %d 处「%s」引用（备份 %s）"
                       % (path.name, hit, "/".join(sorted(names)), bak.name))
            touched.append(path)

        profiles = Path(appdata) / "obs-studio" / "basic" / "profiles"
        for ini in sorted(profiles.glob("*/basic.ini")):
            try:
                text = ini.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            lines = text.splitlines(keepends=True)
            kept = [l for l in lines
                    if "RegionCapture.SelectRegion" not in l.split("=", 1)[0]]
            if len(kept) == len(lines):
                continue
            bak = ini.with_name(ini.name + ".bak-region-capture-" + stamp)
            shutil.copy2(ini, bak)
            ini.write_text("".join(kept), encoding="utf-8")
            self._step("热键绑定：已从 %s 清除（备份 %s）" % (ini, bak.name))
            touched.append(ini)

        if not touched:
            self._step("场景集合与热键配置里没有本插件的残留")
        return touched


# --------------------------------------------------------------------------
# head-less entry point (also used by the elevated child process)
# --------------------------------------------------------------------------

def verify_payload() -> dict:
    """Self-check: are the bundled plugin files complete and intact?"""
    out = {"ok": False, "manifest": {}, "files": [], "problems": []}
    try:
        man = load_manifest()
        out["manifest"] = man
        files = payload_files()
        dll = files["dll"]
        got = md5_file(dll)
        out["files"].append({"name": dll.name, "size": dll.stat().st_size, "md5": got,
                             "role": "plugin dll"})
        if man.get("dll_md5") and got != man["dll_md5"]:
            out["problems"].append("DLL 校验值与 manifest 不符（包已损坏）")
        for ini in files["locales"]:
            out["files"].append({"name": ini.name, "size": ini.stat().st_size,
                                 "md5": md5_file(ini), "role": "locale"})
        if not files["locales"]:
            out["problems"].append("缺少语言文件")
        out["ok"] = not out["problems"]
    except Exception as e:
        out["problems"].append(str(e))
    return out


def run_silent(obs: str, uninstall: bool, close_obs: bool, force: bool,
               result_path: str, check_only: bool = False,
               verify_only: bool = False, remove_old: bool = True,
               purge_config: bool = False) -> int:
    if verify_only:
        out = verify_payload()
        if result_path:
            try:
                Path(result_path).write_text(json.dumps(out, ensure_ascii=False, indent=2),
                                             encoding="utf-8")
            except OSError:
                pass
        return 0 if out["ok"] else 1

    out = {"ok": False, "log": [], "error": "", "obs": obs,
           "version": "", "verdict": None, "killed": []}
    manifest = load_manifest()
    try:
        payload = {} if check_only else payload_files()
        inst = Installer(Path(obs), manifest, payload, force=force)
        if check_only:
            if not is_obs_dir(Path(obs)):
                raise RuntimeError("这里不是 OBS 安装目录（找不到 bin\\64bit\\obs64.exe）：%s" % obs)
            info = probe_obs(Path(obs))
            out["version"] = info["version"]
            out["verdict"] = verdict(info, manifest, force)
            out["ok"] = True
        else:
            if uninstall:
                inst.uninstall(close_obs, purge_config=purge_config)
            else:
                inst.install(close_obs, remove_old=remove_old)
            out["ok"] = True
        out["log"] = inst.log
        out["change"] = "uninstall" if uninstall else "install"
    except Exception as e:
        out["error"] = str(e)
        out["trace"] = traceback.format_exc()
        try:
            out["log"] = inst.log  # type: ignore[possibly-undefined]
        except Exception:
            out["log"] = []
    if result_path:
        try:
            Path(result_path).write_text(json.dumps(out, ensure_ascii=False, indent=2),
                                         encoding="utf-8")
        except OSError:
            pass
    return 0 if out["ok"] else 1


def elevate_and_wait(args: list, timeout_s: float = 600.0):
    """Re-run this exe elevated. Returns (launched, pid_or_None, error)."""
    class SHELLEXECUTEINFOW(ctypes.Structure):
        _fields_ = [("cbSize", wt.DWORD), ("fMask", ctypes.c_ulong),
                    ("hwnd", wt.HWND), ("lpVerb", wt.LPCWSTR), ("lpFile", wt.LPCWSTR),
                    ("lpParameters", wt.LPCWSTR), ("lpDirectory", wt.LPCWSTR),
                    ("nShow", ctypes.c_int), ("hInstApp", wt.HINSTANCE),
                    ("lpIDList", ctypes.c_void_p), ("lpClass", wt.LPCWSTR),
                    ("hkeyClass", wt.HKEY), ("dwHotKey", wt.DWORD),
                    ("hIcon", wt.HANDLE), ("hProcess", wt.HANDLE)]

    SEE_MASK_NOCLOSEPROCESS = 0x00000040
    SEE_MASK_NOASYNC = 0x00000100

    if getattr(sys, "frozen", False):
        exe = sys.executable
    else:
        # running from source: re-launch the interpreter with this script
        exe = sys.executable
        args = [str(Path(__file__).resolve())] + args

    # Refuse early if the binary is not there. ShellExecuteExW with "runas" on a
    # missing path can pop up a *system* dialog (e.g. "Windows cannot access
    # \\server\share\...") - we would rather return our own error code.
    if not Path(exe).is_file():
        return False, None, 2  # ERROR_FILE_NOT_FOUND

    sei = SHELLEXECUTEINFOW()
    sei.cbSize = ctypes.sizeof(sei)
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC
    sei.lpVerb = "runas"
    sei.lpFile = exe
    sei.lpParameters = subprocess_list2cmdline(args)
    sei.lpDirectory = None
    sei.nShow = 1
    # use_last_error=True is required, otherwise ctypes.get_last_error() always
    # reports 0 and a cancelled UAC prompt (ERROR_CANCELLED == 1223) is
    # indistinguishable from a genuine launch failure.
    shell32 = ctypes.WinDLL("shell32", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    if not shell32.ShellExecuteExW(ctypes.byref(sei)):
        err = ctypes.get_last_error() or kernel32.GetLastError()
        return False, None, err
    h = sei.hProcess
    if not h:
        return True, None, 0
    try:
        kernel32.WaitForSingleObject(h, int(timeout_s * 1000))
    finally:
        kernel32.CloseHandle(h)
    return True, None, 0


def subprocess_list2cmdline(args: list) -> str:
    """subprocess.list2cmdline without importing subprocess twice."""
    import subprocess
    return subprocess.list2cmdline([str(a) for a in args])


# --------------------------------------------------------------------------
# GUI
# --------------------------------------------------------------------------

def run_gui():
    from PySide6.QtCore import Qt, QTimer, QThread, Signal
    from PySide6.QtGui import QFont, QIcon, QPixmap, QPainter, QColor, QPen
    from PySide6.QtWidgets import (
        QApplication, QWidget, QVBoxLayout, QHBoxLayout, QLabel, QPushButton,
        QLineEdit, QPlainTextEdit, QFileDialog, QCheckBox, QFrame, QMessageBox,
        QSizePolicy, QComboBox, QGroupBox,
    )

    manifest = load_manifest()
    plugin_title = manifest.get("plugin_name", "区域捕捉")
    plugin_ver = manifest.get("plugin_version", "?")
    built_for = manifest.get("built_for_obs", "?")

    try:
        payload_size = human_size(payload_files()["dll"].stat().st_size)
    except Exception:
        payload_size = "?"

    # ---------------- worker thread: never block the UI on file I/O -------
    class Worker(QThread):
        progress = Signal(str)
        done = Signal(bool, str)

        def __init__(self, fn):
            super().__init__()
            self.fn = fn

        def run(self):
            try:
                self.fn(self.progress.emit)
                self.done.emit(True, "")
            except Exception as e:
                self.done.emit(False, str(e))

    # ---------------- window ---------------------------------------------
    class Window(QWidget):
        def __init__(self):
            super().__init__()
            self.setWindowTitle(APP_TITLE)
            self.resize(780, 660)
            ico = resource_root() / "assets" / "icon.ico"
            if ico.is_file():
                self.setWindowIcon(QIcon(str(ico)))

            root = QVBoxLayout(self)
            root.setContentsMargins(18, 16, 18, 14)
            root.setSpacing(12)

            # --- header ---
            head = QHBoxLayout()
            logo = QLabel()
            logo.setFixedSize(52, 52)
            logo.setPixmap(self._make_logo(52))
            head.addWidget(logo)
            col = QVBoxLayout()
            col.setSpacing(2)
            t = QLabel(plugin_title)
            f = QFont()
            f.setPointSize(15)
            f.setBold(True)
            t.setFont(f)
            col.addWidget(t)
            sub = QLabel("版本 %s · 针对 libobs %s 构建 · 插件体积 %s"
                         % (plugin_ver, built_for, payload_size))
            sub.setStyleSheet("color:#7a7a7a;")
            col.addWidget(sub)
            head.addLayout(col)
            head.addStretch(1)
            root.addLayout(head)

            # --- verdict banner ---
            self.banner = QLabel("正在检测…")
            self.banner.setWordWrap(True)
            self.banner.setMinimumHeight(52)
            self.banner.setStyleSheet(self._banner_css("info"))
            root.addWidget(self.banner)

            # --- details ---
            box = QGroupBox("OBS Studio")
            form = QVBoxLayout(box)
            form.setSpacing(8)

            row1 = QHBoxLayout()
            row1.addWidget(QLabel("安装位置"))
            self.path_edit = QLineEdit()
            self.path_edit.setPlaceholderText("未找到 OBS，请手动选择 OBS 安装目录（含 bin\\64bit\\obs64.exe）")
            row1.addWidget(self.path_edit, 1)
            browse = QPushButton("浏览…")
            browse.clicked.connect(self.on_browse)
            row1.addWidget(browse)
            form.addLayout(row1)

            row2 = QHBoxLayout()
            row2.addWidget(QLabel("检测到的安装"))
            self.combo = QComboBox()
            self.combo.setMinimumWidth(320)
            self.combo.currentIndexChanged.connect(self.on_combo)
            row2.addWidget(self.combo, 1)
            rescan = QPushButton("重新检测")
            rescan.clicked.connect(self.on_rescan)
            row2.addWidget(rescan)
            form.addLayout(row2)

            self.detail = QLabel("—")
            self.detail.setWordWrap(True)
            self.detail.setTextFormat(Qt.RichText)
            form.addWidget(self.detail)
            root.addWidget(box)

            # --- options ---
            self.chk_close = QCheckBox("安装前自动关闭正在运行的 OBS Studio")
            self.chk_close.setChecked(True)
            root.addWidget(self.chk_close)
            self.chk_remove_old = QCheckBox("覆盖安装时，先自动干净卸载旧版本（推荐：不留残留）")
            self.chk_remove_old.setChecked(True)
            self.chk_remove_old.setToolTip(
                "勾选：先删除旧的 DLL / 语言文件 / 旧版残留，再全新安装。\n"
                "不勾选：直接在原文件上覆盖写入。")
            root.addWidget(self.chk_remove_old)
            self.chk_purge = QCheckBox("卸载时一并清理场景集合中的「区域捕捉」源与热键（自动备份）")
            self.chk_purge.setToolTip(
                "插件文件卸载后，场景集合里仍然保存着你添加过的「区域捕捉」源。\n"
                "勾选后会把这些源一并移除，并在原文件旁生成 .bak 备份。")
            root.addWidget(self.chk_purge)
            self.chk_force = QCheckBox("强制安装（跳过版本兼容检查，自负风险）")
            self.chk_force.stateChanged.connect(lambda _: self.refresh())
            root.addWidget(self.chk_force)

            # --- actions ---
            btns = QHBoxLayout()
            self.btn_uninstall = QPushButton("卸载插件")
            self.btn_uninstall.clicked.connect(self.on_uninstall)
            btns.addWidget(self.btn_uninstall)
            btns.addStretch(1)
            self.btn_install = QPushButton("安装插件")
            self.btn_install.setMinimumWidth(140)
            self.btn_install.setMinimumHeight(34)
            self.btn_install.setDefault(True)
            self.btn_install.setStyleSheet(
                "QPushButton{background:#0a84ff;color:white;border:none;border-radius:6px;"
                "font-weight:bold;}QPushButton:hover{background:#2f95ff;}"
                "QPushButton:disabled{background:#b9c6d4;color:#f0f0f0;}")
            self.btn_install.clicked.connect(self.on_install)
            btns.addWidget(self.btn_install)
            root.addLayout(btns)

            # --- log ---
            lab = QLabel("日志")
            root.addWidget(lab)
            self.log = QPlainTextEdit()
            self.log.setReadOnly(True)
            self.log.setMaximumBlockCount(2000)
            mono = QFont("Consolas")
            mono.setPointSize(9)
            self.log.setFont(mono)
            self.log.setSizePolicy(QSizePolicy.Expanding, QSizePolicy.Expanding)
            root.addWidget(self.log, 1)

            self.installations = []
            QTimer.singleShot(80, self.on_rescan)

        # ---- painting helpers ----
        def _make_logo(self, size: int) -> QPixmap:
            pm = QPixmap(size, size)
            pm.fill(Qt.transparent)
            p = QPainter(pm)
            p.setRenderHint(QPainter.Antialiasing)
            p.setBrush(QColor("#1e2228"))
            p.setPen(Qt.NoPen)
            p.drawRoundedRect(0, 0, size, size, size * 0.22, size * 0.22)
            pen = QPen(QColor("#2ee66b"))
            pen.setWidthF(size * 0.09)
            p.setPen(pen)
            p.setBrush(Qt.NoBrush)
            m = size * 0.22
            p.drawRect(int(m), int(m), int(size - 2 * m), int(size - 2 * m))
            p.setPen(Qt.NoPen)
            p.setBrush(QColor("#ff4d4f"))
            r = size * 0.11
            p.drawEllipse(int(size - m - r * 3), int(m + r), int(r), int(r))
            p.end()
            return pm

        def _banner_css(self, kind: str) -> str:
            colors = {
                "info": ("#eef3f8", "#2b4a6b", "#c7d6e6"),
                "ok": ("#e9f9ef", "#12653a", "#b6e6c9"),
                "warn": ("#fff6e5", "#7a5300", "#f0d9a8"),
                "bad": ("#fdecec", "#8c1f21", "#f2c2c2"),
            }[kind]
            bg, fg, br = colors
            return ("QLabel{background:%s;color:%s;border:1px solid %s;border-radius:8px;"
                    "padding:10px 12px;}" % (bg, fg, br))

        def say(self, msg: str):
            self.log.appendPlainText(msg)
            self.log.verticalScrollBar().setValue(self.log.verticalScrollBar().maximum())

        # ---- discovery ----
        def on_rescan(self):
            self.log.clear()
            self.say("正在查找 OBS Studio…")
            self.installations = discover_obs(self.path_edit.text().strip())
            self.combo.blockSignals(True)
            self.combo.clear()
            for inst in self.installations:
                self.combo.addItem("%s  (%s)" % (inst["path"], inst["version"] or "版本未知"))
            self.combo.blockSignals(False)
            if self.installations:
                self.combo.setCurrentIndex(0)
                self.path_edit.setText(str(self.installations[0]["path"]))
                for inst in self.installations:
                    self.say("找到 OBS：%s  版本=%s  来源=%s"
                             % (inst["path"], inst["version"] or "未知", inst["source"]))
            else:
                self.path_edit.clear()
                self.say("没有找到 OBS Studio。请用「浏览…」手动指定安装目录。")
            self.refresh()

        def on_combo(self, idx: int):
            if 0 <= idx < len(self.installations):
                self.path_edit.setText(str(self.installations[idx]["path"]))
                self.refresh()

        def on_browse(self):
            start = self.path_edit.text().strip() or os.environ.get("ProgramFiles", "C:\\")
            chosen = QFileDialog.getExistingDirectory(self, "选择 OBS Studio 安装目录（含 bin\\64bit\\obs64.exe）", start)
            if not chosen:
                return
            self.path_edit.setText(chosen)
            found = discover_obs(chosen)
            if found:
                self.installations = found
                self.combo.blockSignals(True)
                self.combo.clear()
                for inst in found:
                    self.combo.addItem("%s  (%s)" % (inst["path"], inst["version"] or "版本未知"))
                self.combo.blockSignals(False)
                self.say("手动指定：%s  版本=%s" % (found[0]["path"], found[0]["version"] or "未知"))
            else:
                self.say("该目录不是有效的 OBS 安装目录（缺少 bin\\64bit\\obs64.exe）：%s" % chosen)
            self.refresh()

        # ---- state ----
        def current_obs(self):
            raw = self.path_edit.text().strip()
            if not raw:
                return None
            p = Path(raw)
            return p if is_obs_dir(p) else None

        def refresh(self):
            obs = self.current_obs()
            if obs is None:
                self.banner.setText("未找到 OBS Studio。请手动选择安装目录，或先安装 OBS Studio 再运行本程序。")
                self.banner.setStyleSheet(self._banner_css("bad"))
                self.detail.setText("—")
                self.btn_install.setEnabled(False)
                self.btn_uninstall.setEnabled(False)
                return

            info = probe_obs(obs)
            v = verdict(info, manifest, self.chk_force.isChecked())
            self.banner.setText(v["headline"] + "\n" + v["detail"])
            kind = {"ok": "ok", "warn": "warn", "bad": "bad"}[v["level"]]
            self.banner.setStyleSheet(self._banner_css(kind))

            st = plugin_state(obs, manifest)
            pids = running_obs_pids()
            lines = []
            lines.append("<b>OBS 版本：</b>%s" % (info["version"] or "未知"))
            if st["installed"]:
                if st["same_as_payload"]:
                    lines.append("<b>插件状态：</b>已安装，且与本次的安装包<b>完全一致</b>")
                else:
                    lines.append("<b>插件状态：</b>已安装（不同构建，将被覆盖）<br>"
                                 "&nbsp;&nbsp;&nbsp;&nbsp;现有 %s / md5 %s"
                                 % (human_size(st["dll_size"]), st["dll_md5"][:12]))
            else:
                lines.append("<b>插件状态：</b>未安装")
            if st["locale_dir"].exists():
                lines.append("<b>语言文件：</b>%s" % (", ".join(st["locales"]) or "目录为空"))
            else:
                lines.append("<b>语言文件：</b>未安装")
            if st["legacy"]:
                lines.append("<b>旧版残留：</b>%s（安装时自动清理）"
                             % ", ".join(Path(x).name for x in st["legacy"]))
            if st["scratch"]:
                lines.append("<b>临时残留：</b>%s（安装时自动清理）"
                             % ", ".join(Path(x).name for x in st["scratch"]))
            if self.chk_remove_old.isChecked() and (st["installed"] or st["legacy"] or st["scratch"]):
                lines.append("<b>安装方式：</b>先自动<b>干净卸载</b>旧版本，再全新安装（不留残留）")
            elif st["installed"]:
                lines.append("<b>安装方式：</b>保留原文件，直接覆盖写入")
            lines.append("<b>写入权限：</b>%s" % ("已具备（无需提权）" if st["writable"] or is_admin()
                                                  else "需要管理员权限，点击安装时会弹出 UAC"))
            lines.append("<b>OBS 进程：</b>%s" % ("正在运行（pid %s）"
                                                  % ", ".join(map(str, pids)) if pids else "未运行"))
            self.detail.setText("<br>".join(lines))

            self.btn_install.setEnabled(v["level"] != STATUS_BAD)
            self.btn_uninstall.setEnabled(st["installed"] or bool(st["locale_dir"].exists())
                                          or bool(st["legacy"]) or bool(st["scratch"]))

        # ---- actions ----
        def _busy(self, on: bool):
            self.btn_install.setEnabled(not on)
            self.btn_uninstall.setEnabled(not on)
            self.combo.setEnabled(not on)
            self.setCursor(Qt.WaitCursor if on else Qt.ArrowCursor)

        def on_install(self):
            obs = self.current_obs()
            if obs is None:
                return
            if not self.chk_force.isChecked():
                info = probe_obs(obs)
                v = verdict(info, manifest)
                if v["level"] == STATUS_BAD:
                    QMessageBox.critical(self, APP_TITLE, v["headline"] + "\n\n" + v["detail"])
                    return
            need_admin = (not is_admin()) and (not plugin_state(obs, manifest)["writable"])
            self._busy(True)
            if need_admin:
                self.say("目标位于受保护目录，需要管理员权限，正在请求提权…")
                self._run_elevated(uninstall=False)
            else:
                self._run_local(uninstall=False)

        def on_uninstall(self):
            obs = self.current_obs()
            if obs is None:
                return
            extra = ("\n\n同时会清理场景集合里的「区域捕捉」源与热键（会先自动备份）。"
                     if self.chk_purge.isChecked() else
                     "\n\n场景集合里你添加过的「区域捕捉」源会被保留（只是插件文件被移除）。")
            if QMessageBox.question(self, APP_TITLE,
                                    "确定要从下面这个 OBS 中「干净卸载」区域捕捉插件吗？\n\n%s%s"
                                    % (obs, extra),
                                    QMessageBox.Yes | QMessageBox.No) != QMessageBox.Yes:
                return
            need_admin = (not is_admin()) and (not plugin_state(obs, manifest)["writable"])
            self._busy(True)
            if need_admin:
                self.say("需要管理员权限，正在请求提权…")
                self._run_elevated(uninstall=True)
            else:
                self._run_local(uninstall=True)

        def _run_local(self, uninstall: bool):
            obs = self.current_obs()
            force = self.chk_force.isChecked()
            close_obs = self.chk_close.isChecked()
            remove_old = self.chk_remove_old.isChecked()
            purge = self.chk_purge.isChecked()
            man = manifest
            try:
                payload = payload_files()
            except Exception as e:
                self._busy(False)
                QMessageBox.critical(self, APP_TITLE, str(e))
                return

            def job(emit):
                inst = Installer(Path(obs), man, payload, force=force)
                orig = inst._step
                inst._step = lambda m: (orig(m), emit(m))
                if uninstall:
                    inst.uninstall(close_obs, purge_config=purge)
                else:
                    inst.install(close_obs, remove_old=remove_old)

            self.worker = Worker(job)
            self.worker.progress.connect(self.say)
            self.worker.done.connect(lambda ok, err: self._finished(ok, err, uninstall))
            self.worker.start()

        def _run_elevated(self, uninstall: bool):
            import tempfile
            obs = self.current_obs()
            res = Path(tempfile.gettempdir()) / ("region-capture-elevated-%d.json" % os.getpid())
            try:
                res.unlink()
            except OSError:
                pass
            args = ["--silent", "--obs", str(obs), "--result", str(res)]
            if uninstall:
                args.append("--uninstall")
            if self.chk_close.isChecked():
                args.append("--close-obs")
            if self.chk_force.isChecked():
                args.append("--force")
            if not uninstall and not self.chk_remove_old.isChecked():
                args.append("--keep-old")
            if uninstall and self.chk_purge.isChecked():
                args.append("--purge-config")
            launched, _, err = elevate_and_wait(args)
            if not launched:
                self._busy(False)
                if err == 1223:
                    self.say("已取消 UAC 提权，未做任何修改。")
                else:
                    QMessageBox.critical(self, APP_TITLE, "无法启动提权进程（错误码 %s）" % err)
                return
            try:
                data = json.loads(res.read_text(encoding="utf-8"))
            except Exception:
                self._busy(False)
                QMessageBox.critical(self, APP_TITLE, "提权进程没有返回结果，安装可能未完成。")
                return
            for line in data.get("log", []):
                self.say(line)
            self._finished(bool(data.get("ok")), data.get("error", ""), uninstall)

        def _finished(self, ok: bool, err: str, uninstall: bool):
            self._busy(False)
            self.refresh()
            if ok:
                if uninstall:
                    QMessageBox.information(self, APP_TITLE,
                                            "已干净卸载。\n\n"
                                            "插件 DLL、语言文件、旧版残留与模块配置目录均已清空，"
                                            "磁盘上无本插件相关文件。")
                else:
                    QMessageBox.information(self, APP_TITLE,
                                            "安装完成。\n\n重新启动 OBS Studio，"
                                            "在「来源」面板点 + 添加「区域捕捉」即可。")
            else:
                QMessageBox.critical(self, APP_TITLE, err or "操作失败，请查看日志。")

    app = QApplication(sys.argv)
    app.setApplicationName(APP_TITLE)
    ico = resource_root() / "assets" / "icon.ico"
    if ico.is_file():
        app.setWindowIcon(QIcon(str(ico)))
    win = Window()
    win.show()
    return app.exec()


# --------------------------------------------------------------------------
# entry point
# --------------------------------------------------------------------------

def install_crash_logger():
    """A windowed exe dies silently on an unhandled exception - keep a log."""
    import tempfile

    log_path = Path(tempfile.gettempdir()) / "obs-region-capture-setup.log"

    def hook(exc_type, exc, tb):
        try:
            with open(log_path, "a", encoding="utf-8") as f:
                f.write("\n=== %s ===\n" % time.strftime("%Y-%m-%d %H:%M:%S"))
                traceback.print_exception(exc_type, exc, tb, file=f)
        except Exception:
            pass
        try:
            ctypes.windll.user32.MessageBoxW(
                None,
                "安装程序遇到未处理的错误：\n\n%s\n\n详细信息已写入：\n%s" % (exc, log_path),
                APP_TITLE, 0x10)
        except Exception:
            pass

    sys.excepthook = hook
    return log_path


def main(argv: list) -> int:
    install_crash_logger()
    args = argv[1:]
    if "--silent" in args or "--check" in args or "--verify-payload" in args:
        def opt(name, default=""):
            if name in args:
                i = args.index(name)
                if i + 1 < len(args):
                    return args[i + 1]
            return default

        return run_silent(
            obs=opt("--obs"),
            uninstall="--uninstall" in args,
            close_obs="--close-obs" in args,
            force="--force" in args,
            result_path=opt("--result"),
            check_only="--check" in args,
            verify_only="--verify-payload" in args,
            remove_old="--keep-old" not in args,
            purge_config="--purge-config" in args,
        )

    if "--help" in args or "-h" in args:
        print(__doc__)
        print("GUI: 直接双击运行。\n"
              "CLI: --silent --obs <目录> [--uninstall] [--close-obs] [--force]\n"
              "                [--keep-old] [--purge-config] [--result <json>]\n"
              "      安装默认先自动干净卸载旧版本（--keep-old 则原地覆盖）。\n"
              "      --uninstall --purge-config 会同时清理场景集合里的源与热键（自动备份）。\n"
              "     --check --obs <目录> --result <json>\n"
              "     --verify-payload --result <json>")
        return 0

    return run_gui()


if __name__ == "__main__":
    sys.exit(main(sys.argv))
