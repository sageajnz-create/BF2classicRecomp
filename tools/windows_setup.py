"""Dark Star Wars tactical launcher, hardware auto-tuner, and Xbox disc importer."""

import argparse
import ctypes
from ctypes import wintypes
from hashlib import file_digest, sha256
import json
import ntpath
import os
from pathlib import Path
from queue import Empty, SimpleQueue
import re
import shutil
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Thread
import tkinter as tk
from tkinter import filedialog, messagebox, ttk
import urllib.error
import urllib.parse
import urllib.request
import zipfile

from tools.xboxrecomp.tools.xiso.xdvdfs import Xiso, XisoError


XBE_SHA256 = "3d02643d58131613ff280ce243db0e40280d9ff5b635824b8aeb7f418dc14734"
XBE_MAGIC = b"XBEH"
XBE_TITLE_ID = 0x4C41001A
DISC_FILES = ("default.xbe", "dashupdate.xbe", "downloader.xbe", "update.xbe")
DISC_DIRECTORIES = ("Data", "media")
RUNTIME = "swbf2_recomp.exe"
XBE_SIZE = 5132288
APP_VERSION = "v0.1.6"
GITHUB_REPO = "sageajnz-create/BF2classicRecomp"
RELEASES_API_URL = f"https://api.github.com/repos/{GITHUB_REPO}/releases/latest"
ALLOWED_UPDATE_HOSTS = (
    "api.github.com",
    "github.com",
    "objects.githubusercontent.com",
    "release-assets.githubusercontent.com",
)
UPDATE_TIMEOUT_SEC = 8
DOWNLOAD_TIMEOUT_SEC = 30
UPDATE_STAGING_DIR = ".update-staging"
UPDATE_SCRIPT_NAME = ".update-apply.cmd"
PROTECTED_USER_PATHS = (
    "bf2_recomp.ini",
    "game_files",
    "saves",
    "bf2_shader_cache.bin",
    "auto-tune.txt",
)

# Matching Star Wars Tactical Holo-HUD Palette
BG_ROOT = "#070B12"
BG_HEADER = "#0C1526"
BG_CARD = "#0F172A"
BG_CTRL = "#1E293B"
BG_CTRL_HOV = "#334155"
ACCENT_CYAN = "#38BDF8"
ACCENT_CYAN_HI = "#7DD3FC"
ACCENT_CYAN_DK = "#0284C7"
ACCENT_EMERALD = "#10B981"
ACCENT_AMBER = "#F59E0B"
ACCENT_CRIMSON = "#EF4444"
FG_HI = "#F1F5F9"
FG_MID = "#CBD5E1"
FG_DIM = "#94A3B8"
BORDER = "#334155"

WINDOW_SIZE_PRESETS = [
    (640, 480),
    (800, 450),
    (960, 540),
    (1024, 576),
    (1280, 720),
    (1366, 768),
    (1600, 900),
    (1920, 1080),
]

DISPLAY_MODE_LABELS = {
    0: "Windowed",
    1: "Borderless Fullscreen",
    2: "Maximized",
}

ASPECT_CHOICES = ["16:9", "4:3", "16:10", "21:9", "32:9", "stretch"]
FPS_CAP_CHOICES = [0, 30, 60, 90, 120, 144, 240]
AUDIO_BUF_CHOICES = [4, 8, 12, 16]

DEFAULT_INI_VALUES = {
    "aspect": "16:9",
    "res_scale": 2,
    "fullscreen": 0,
    "window_width": 1280,
    "window_height": 720,
    "anisotropy": 16,
    "cas": 1,
    "occlusion_mode": "exact",
    "pipelined_query": 0,
    "vsync": 0,
    "fps_limit": 0,
    "show_fps": 1,
    "audio_buffer_count": 8,
    "audio_hrtf": 1,
}

LOW_BANDWIDTH_TOKENS = (
    "940m", "940mx", "930m", "930mx", "920m", "920mx", "910m",
    "840m", "830m", "820m", "740m", "730m", "720m", "710m",
    "mx110", "mx130", "mx150", "mx230", "mx250",
    "gt 710", "gt 720", "gt 730", "gt 740", "gt 1030",
    "r5 m", "r7 m", "radeon 520", "radeon 530",
)

KEY_SECTIONS = {
    "aspect": "Graphics",
    "res_scale": "Graphics",
    "window_scale": "Graphics",
    "window_width": "Graphics",
    "window_height": "Graphics",
    "fullscreen": "Graphics",
    "anisotropy": "Graphics",
    "cas": "Graphics",
    "occlusion_mode": "Graphics",
    "pipelined_query": "Graphics",
    "vsync": "Graphics",
    "fps_limit": "Graphics",
    "show_fps": "Graphics",
    "audio_buffer_count": "Audio",
    "audio_hrtf": "Audio",
}


class SetupError(Exception):
    pass


def verify_xbe_bytes(data):
    """Validate that data is an original Xbox Battlefront II (2005) XBE (any region/revision)."""
    if not data or len(data) < 0x184 or data[:4] != XBE_MAGIC:
        raise SetupError(
            "The selected default.xbe is not a valid original Xbox executable (missing XBEH header)."
        )
    base_addr = struct.unpack_from("<I", data, 0x104)[0]
    cert_addr = struct.unpack_from("<I", data, 0x118)[0]
    cert_off = cert_addr - base_addr
    if cert_off < 0 or cert_off + 0xB0 > len(data):
        raise SetupError(
            "The selected default.xbe has a malformed Xbox certificate header."
        )
    title_id = struct.unpack_from("<I", data, cert_off + 0x08)[0]
    if title_id != XBE_TITLE_ID:
        raise SetupError(
            f"This Xbox executable is not Star Wars: Battlefront II (2005) "
            f"(expected Title ID {XBE_TITLE_ID:08X}, got {title_id:08X}). "
            "Select an original Xbox Battlefront II (2005) ISO/XISO or extracted disc folder."
        )
    return title_id


def verify_xbe_file(path):
    """Read and validate an Xbox default.xbe file from disk."""
    with Path(path).open("rb") as xbe:
        data = xbe.read()
    return verify_xbe_bytes(data)


def verify_xbe(digest):
    """Legacy Rev 1 SHA-256 check kept for backwards compatibility."""
    if digest != XBE_SHA256:
        raise SetupError(
            "This copy uses a different Xbox executable. Select an original Xbox "
            "Battlefront II (2005) disc dump supported by this release."
        )


def read_ini_game_dir(ini_path):
    """Return [Game] game_dir from bf2_recomp.ini if configured, else None."""
    ini_path = Path(ini_path)
    if not ini_path.is_file():
        return None
    try:
        text = ini_path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    section = ""
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith((";", "#")):
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1].strip().lower()
            continue
        if section == "game" and "=" in line:
            k, v = line.split("=", 1)
            if k.strip().lower() == "game_dir":
                val = v.strip().strip('"')
                if val:
                    return Path(val)
    return None


def find_existing_game_dir(install):
    """Locate an already-available Xbox disc directory (game_files, install, or [Game] game_dir)."""
    install = Path(install)
    imported = install / "game_files"
    if has_game_files(imported):
        return imported
    if has_game_files(install):
        return install
    linked = read_ini_game_dir(install / "bf2_recomp.ini")
    if linked is not None and has_game_files(linked):
        return linked
    return None


def has_game_files(directory):
    return (
        (directory / "default.xbe").is_file()
        and all((directory / name).is_dir() for name in DISC_DIRECTORIES)
    )


def checked_path(parts):
    if any(not part or part in (".", "..") or ntpath.isreserved(part)
           or any(separator in part for separator in ("/", "\\")) for part in parts):
        raise SetupError("The disc contains a file name Windows cannot safely import.")
    return Path(*parts)


def folder_files(source):
    if not has_game_files(source):
        raise SetupError("Choose the folder containing default.xbe, Data, and media.")

    def visit(path):
        if path.is_symlink() or path.is_junction():
            raise SetupError("Choose a disc extraction without links or junctions.")
        if path.is_dir():
            for child in path.iterdir():
                yield from visit(child)
        elif path.is_file():
            yield checked_path(path.relative_to(source).parts), path, path.stat().st_size

    for name in (*DISC_FILES, *DISC_DIRECTORIES):
        path = source / name
        if path.exists() or path.is_symlink():
            yield from visit(path)


def iso_files(image):
    for folder, entry in image.walk():
        parts = (*folder.split("/"), entry.name) if folder else (entry.name,)
        yield checked_path(parts), entry, entry.size


def copy_files(files, staging, copy_one, report):
    total = sum(size for _, _, size in files)
    if shutil.disk_usage(staging).free < total:
        raise SetupError(f"Free at least {total / (1024 ** 3):.1f} GiB on the install drive and try again.")

    seen = set()
    copied = 0
    for relative, entry, size in files:
        key = str(relative).casefold()
        if key in seen:
            raise SetupError("The disc contains two files with the same Windows path.")
        seen.add(key)
        target = staging / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        copy_one(entry, target)
        copied += size
        report(copied / total if total else 1.0)
    if not has_game_files(staging):
        raise SetupError("The import is missing game data. Choose a complete disc dump.")


def _is_recomplauncher():
    return os.environ.get("RECOMPLAUNCHER") == "1"


def _emit_line(stream, text):
    """Write a single UTF-8 line to stdout/stderr, attaching Windows pipe handles if windowed."""
    line = f"{text}\n"
    if stream is None and sys.platform == "win32":
        try:
            std_id = -11  # STD_OUTPUT_HANDLE
            handle = ctypes.windll.kernel32.GetStdHandle(std_id)
            if handle and handle != -1:
                data = line.encode("utf-8", errors="replace")
                written = wintypes.DWORD(0)
                ctypes.windll.kernel32.WriteFile(handle, data, len(data), ctypes.byref(written), None)
        except Exception:
            pass
        return
    if stream is None:
        return
    try:
        stream.write(line)
        stream.flush()
    except (OSError, ValueError):
        pass


def _cleanup_stale_imports(install):
    """Remove leftover .disc-import-* folders from a previously cancelled import."""
    install = Path(install)
    try:
        for child in install.iterdir():
            if child.is_dir() and child.name.startswith(".disc-import-"):
                shutil.rmtree(child, ignore_errors=True)
    except OSError:
        pass


def import_disc(source, install, report=lambda _: None):
    _cleanup_stale_imports(install)
    dest = install / "game_files"
    if dest.exists() or dest.is_symlink() or dest.is_junction():
        if has_game_files(dest):
            verify_xbe_file(dest / "default.xbe")
            report(1.0)
            return
        raise SetupError(
            "A game_files folder already exists and is incomplete. Move it aside "
            "before importing a fresh copy."
        )

    with TemporaryDirectory(prefix=".disc-import-", dir=install) as scratch:
        staging = Path(scratch) / "game_files"
        staging.mkdir()
        if source.is_dir():
            files = list(folder_files(source))
            verify_xbe_file(source / "default.xbe")
            copy_files(files, staging, shutil.copyfile, report)
        else:
            suffix = source.suffix.lower()
            if suffix in (".zip", ".7z", ".rar", ".gz", ".tar"):
                raise SetupError(
                    f"'{source.name}' is a compressed archive. Extract it first, then "
                    "select the uncompressed original Xbox .iso/.xiso image or disc folder."
                )
            try:
                image_ctx = Xiso(source)
            except XisoError as exc:
                raise SetupError(
                    f"Could not read '{source.name}' as an original Xbox disc image (XDVDFS). "
                    "Make sure it is an uncompressed original Xbox Battlefront II (2005) .iso/.xiso "
                    f"(not a PC/PS2 ISO or compressed archive). Details: {exc}"
                ) from exc
            with image_ctx as image:
                entry = image.find("default.xbe")
                if entry is None or entry.is_dir or entry.size < 0x200:
                    raise SetupError(
                        "This disc image does not contain a valid original Xbox default.xbe."
                    )
                verify_xbe_bytes(image.read(entry))
                copy_files(list(iso_files(image)), staging, image.extract, report)
        staging.rename(dest)


# ---------------------------------------------------------------------------
# Hardware Detection & 4-Tier Auto-Tune Engine (pure Python stdlib)
# ---------------------------------------------------------------------------

def _classify_gpu_vendor(name):
    low = name.lower()
    if "nvidia" in low or "geforce" in low or "quadro" in low or "rtx" in low or "gtx" in low:
        return "nvidia"
    if "amd" in low or "radeon" in low or "ati " in low:
        return "amd"
    if "intel" in low or "iris" in low or "arc " in low:
        return "intel"
    return "other"


def _is_discrete_gpu(name, vendor, vram_mb):
    low = name.lower()
    if "microsoft basic" in low or "virtual" in low or "remote" in low:
        return False
    if vendor == "intel":
        return "arc " in low and vram_mb >= 3072
    if vendor == "nvidia":
        return True
    if vendor == "amd":
        if any(tok in low for tok in ("vega 3", "vega 6", "vega 7", "vega 8", "vega 11", "radeon(tm) graphics", "680m", "780m", "890m")):
            return False
        return True
    return vram_mb >= 2048


def _parse_vram_mb(raw_val):
    if raw_val is None:
        return 0
    if isinstance(raw_val, bytes):
        if len(raw_val) >= 8:
            raw_val = struct.unpack("<Q", raw_val[:8])[0]
        elif len(raw_val) >= 4:
            raw_val = struct.unpack("<I", raw_val[:4])[0]
        else:
            return 0
    try:
        ival = int(raw_val)
    except (TypeError, ValueError):
        return 0
    if ival < 0:
        ival &= 0xFFFFFFFF
    return int(ival // (1024 * 1024))


def _detect_cpu_name():
    if sys.platform != "win32":
        return os.environ.get("PROCESSOR_IDENTIFIER", "x64 Processor")
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                            r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as key:
            val, _ = winreg.QueryValueEx(key, "ProcessorNameString")
            return " ".join(str(val).split())
    except OSError:
        return "x64 Processor"


def _detect_physical_cores(logical_threads):
    if sys.platform == "win32":
        try:
            k32 = ctypes.windll.kernel32
            RelationProcessorCore = 0
            length = wintypes.DWORD(0)
            k32.GetLogicalProcessorInformationEx(RelationProcessorCore, None, ctypes.byref(length))
            if length.value > 0:
                buf = ctypes.create_string_buffer(length.value)
                if k32.GetLogicalProcessorInformationEx(RelationProcessorCore, buf, ctypes.byref(length)):
                    offset = 0
                    cores = 0
                    while offset + 8 <= length.value:
                        rel, size = struct.unpack_from("<II", buf.raw, offset)
                        if size == 0:
                            break
                        if rel == RelationProcessorCore:
                            cores += 1
                        offset += size
                    if cores > 0:
                        return cores
        except Exception:
            pass
    return max(1, logical_threads // 2)


def _detect_gpus():
    gpus = []
    if sys.platform == "win32":
        try:
            import winreg
            class_path = r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}"
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, class_path) as root:
                for idx in range(32):
                    sub = f"{idx:04d}"
                    try:
                        with winreg.OpenKey(root, sub) as dev:
                            try:
                                name, _ = winreg.QueryValueEx(dev, "DriverDesc")
                            except OSError:
                                continue
                            name = str(name).strip()
                            if not name:
                                continue
                            vram_mb = 0
                            for vkey in ("HardwareInformation.qwMemorySize", "HardwareInformation.MemorySize"):
                                try:
                                    raw, _ = winreg.QueryValueEx(dev, vkey)
                                    parsed = _parse_vram_mb(raw)
                                    if parsed > vram_mb:
                                        vram_mb = parsed
                                except OSError:
                                    continue
                            vendor = _classify_gpu_vendor(name)
                            is_disc = _is_discrete_gpu(name, vendor, vram_mb)
                            gpus.append({
                                "name": name,
                                "vendor": vendor,
                                "vram_mb": vram_mb,
                                "is_discrete": is_disc,
                            })
                    except OSError:
                        continue
        except OSError:
            pass

    # Deduplicate while keeping highest VRAM entry per adapter name
    dedup = {}
    for gpu in gpus:
        key = gpu["name"].casefold()
        if key not in dedup or gpu["vram_mb"] > dedup[key]["vram_mb"]:
            dedup[key] = gpu
    result = list(dedup.values())
    if not result:
        result = [{"name": "Standard Display Adapter", "vendor": "other", "vram_mb": 0, "is_discrete": False}]
    return result


def _detect_ram_gb():
    if sys.platform == "win32":
        try:
            class MEMORYSTATUSEX(ctypes.Structure):
                _fields_ = [
                    ("dwLength", wintypes.DWORD),
                    ("dwMemoryLoad", wintypes.DWORD),
                    ("ullTotalPhys", ctypes.c_uint64),
                    ("ullAvailPhys", ctypes.c_uint64),
                    ("ullTotalPageFile", ctypes.c_uint64),
                    ("ullAvailPageFile", ctypes.c_uint64),
                    ("ullTotalVirtual", ctypes.c_uint64),
                    ("ullAvailVirtual", ctypes.c_uint64),
                    ("ullAvailExtendedVirtual", ctypes.c_uint64),
                ]
            stat = MEMORYSTATUSEX()
            stat.dwLength = ctypes.sizeof(MEMORYSTATUSEX)
            if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(stat)):
                return round(stat.ullTotalPhys / (1024 ** 3), 1)
        except Exception:
            pass
    return 8.0


def _detect_display():
    w, h, hz = 1280, 720, 60
    if sys.platform == "win32":
        try:
            u32 = ctypes.windll.user32
            sw = u32.GetSystemMetrics(0)
            sh = u32.GetSystemMetrics(1)
            if sw > 0 and sh > 0:
                w, h = int(sw), int(sh)

            class DEVMODEW(ctypes.Structure):
                _fields_ = [
                    ("dmDeviceName", wintypes.WCHAR * 32),
                    ("dmSpecVersion", wintypes.WORD),
                    ("dmDriverVersion", wintypes.WORD),
                    ("dmSize", wintypes.WORD),
                    ("dmDriverExtra", wintypes.WORD),
                    ("dmFields", wintypes.DWORD),
                    ("dmPositionX", wintypes.LONG),
                    ("dmPositionY", wintypes.LONG),
                    ("dmDisplayOrientation", wintypes.DWORD),
                    ("dmDisplayFixedOutput", wintypes.DWORD),
                    ("dmColor", ctypes.c_short),
                    ("dmDuplex", ctypes.c_short),
                    ("dmYResolution", ctypes.c_short),
                    ("dmTTOption", ctypes.c_short),
                    ("dmCollate", ctypes.c_short),
                    ("dmFormName", wintypes.WCHAR * 32),
                    ("dmLogPixels", wintypes.WORD),
                    ("dmBitsPerPel", wintypes.DWORD),
                    ("dmPelsWidth", wintypes.DWORD),
                    ("dmPelsHeight", wintypes.DWORD),
                    ("dmDisplayFlags", wintypes.DWORD),
                    ("dmDisplayFrequency", wintypes.DWORD),
                ]
            dm = DEVMODEW()
            dm.dmSize = ctypes.sizeof(DEVMODEW)
            if u32.EnumDisplaySettingsW(None, -1, ctypes.byref(dm)):
                if dm.dmPelsWidth > 0 and dm.dmPelsHeight > 0:
                    w, h = int(dm.dmPelsWidth), int(dm.dmPelsHeight)
                if dm.dmDisplayFrequency > 1:
                    hz = int(dm.dmDisplayFrequency)
        except Exception:
            pass
    return w, h, hz


def detect_hardware():
    threads = max(1, os.cpu_count() or 2)
    cores = _detect_physical_cores(threads)
    avx2 = False
    if sys.platform == "win32":
        try:
            avx2 = bool(ctypes.windll.kernel32.IsProcessorFeaturePresent(40))
        except Exception:
            avx2 = False
    gpus = _detect_gpus()
    has_discrete = any(g["is_discrete"] for g in gpus)
    has_integrated = any(not g["is_discrete"] and "microsoft basic" not in g["name"].lower() for g in gpus)
    primary = max(gpus, key=lambda g: (1 if g["is_discrete"] else 0, g["vram_mb"]))
    screen_w, screen_h, refresh_hz = _detect_display()
    return {
        "cpu_name": _detect_cpu_name(),
        "cpu_cores": cores,
        "cpu_threads": threads,
        "cpu_avx2": avx2,
        "gpus": gpus,
        "primary_gpu": primary["name"],
        "primary_vendor": primary["vendor"],
        "primary_vram_mb": primary["vram_mb"],
        "primary_is_discrete": primary["is_discrete"],
        "has_hybrid_gpu": bool(has_discrete and has_integrated),
        "ram_gb": _detect_ram_gb(),
        "screen_w": screen_w,
        "screen_h": screen_h,
        "refresh_hz": refresh_hz,
    }


def _pick_window_size(target_w, target_h, screen_w, screen_h):
    if screen_w <= 0 or screen_h <= 0:
        return target_w, target_h
    fitting = [(w, h) for (w, h) in WINDOW_SIZE_PRESETS if w <= screen_w and h <= screen_h]
    if not fitting:
        return WINDOW_SIZE_PRESETS[0]
    best = [p for p in fitting if p[0] <= target_w and p[1] <= target_h]
    return best[-1] if best else fitting[0]


def recommend_settings(hw):
    name_low = str(hw.get("primary_gpu", "")).lower()
    vram = int(hw.get("primary_vram_mb", 0) or 0)
    is_disc = bool(hw.get("primary_is_discrete", False))
    cores = int(hw.get("cpu_cores", 2) or 2)
    threads = int(hw.get("cpu_threads", 4) or 4)
    screen_w = int(hw.get("screen_w", 1280) or 1280)
    screen_h = int(hw.get("screen_h", 720) or 720)

    is_low_bw_mobile = any(tok in name_low for tok in LOW_BANDWIDTH_TOKENS)

    if not is_disc:
        tier = "PERFORMANCE"
        label = "Performance (60 FPS)"
        reason = "Optimized for smooth 60 FPS on integrated graphics with exact GPU occlusion."
        win_w, win_h = _pick_window_size(1280, 720, screen_w, screen_h)
        settings = {
            "res_scale": 1,
            "fullscreen": 1,
            "window_width": win_w,
            "window_height": win_h,
            "aspect": "16:9",
            "anisotropy": 8,
            "cas": 1,
            "occlusion_mode": "exact",
            "pipelined_query": 1,
            "vsync": 0,
            "fps_limit": 0,
            "show_fps": 1,
            "audio_buffer_count": 12,
            "audio_hrtf": 1,
        }
    elif is_low_bw_mobile or vram <= 2048 or (cores <= 2 and threads <= 4 and vram <= 2048):
        tier = "PERFORMANCE"
        label = "Performance HD (60 FPS)"
        reason = "Sharp 1280x720 HD (16:9), 16x AF, and exact occlusion tuned for smooth 60 FPS on 2 GB / mobile dGPUs. True 1920x1080 FHD (3x) is selectable above."
        win_w, win_h = _pick_window_size(1280, 720, screen_w, screen_h)
        settings = {
            "res_scale": 2,
            "fullscreen": 1,
            "window_width": win_w,
            "window_height": win_h,
            "aspect": "16:9",
            "anisotropy": 16,
            "cas": 1,
            "occlusion_mode": "exact",
            "pipelined_query": 1,
            "vsync": 0,
            "fps_limit": 0,
            "show_fps": 1,
            "audio_buffer_count": 12,
            "audio_hrtf": 1,
        }
    elif vram < 6144:
        tier = "BALANCED"
        label = "Balanced (HD 2x)"
        reason = "Sharp 1280x720 HD (16:9) internal rendering with 16x AF and exact GPU occlusion."
        win_w, win_h = _pick_window_size(1280, 720, screen_w, screen_h)
        settings = {
            "res_scale": 2,
            "fullscreen": 1,
            "window_width": win_w,
            "window_height": win_h,
            "aspect": "16:9",
            "anisotropy": 16,
            "cas": 1,
            "occlusion_mode": "exact",
            "pipelined_query": 1,
            "vsync": 0,
            "fps_limit": 0,
            "show_fps": 1,
            "audio_buffer_count": 8,
            "audio_hrtf": 1,
        }
    elif vram < 10240:
        tier = "HIGH"
        label = "High (1080p FHD / 3x)"
        reason = "Crisp 1920x1080 FHD (16:9) / 1920x1440 (4:3) rendering with full 16x anisotropic filtering."
        win_w, win_h = _pick_window_size(1600, 900, screen_w, screen_h)
        settings = {
            "res_scale": 3,
            "fullscreen": 1,
            "window_width": win_w,
            "window_height": win_h,
            "aspect": "16:9",
            "anisotropy": 16,
            "cas": 1,
            "occlusion_mode": "exact",
            "pipelined_query": 0,
            "vsync": 0,
            "fps_limit": 0,
            "show_fps": 1,
            "audio_buffer_count": 8,
            "audio_hrtf": 1,
        }
    else:
        tier = "ULTRA"
        label = "Ultra (1440p QHD / 4x)"
        reason = "Maximum 2560x1440 QHD (16:9) / 2560x1920 (4:3) fidelity for flagship GPUs."
        win_w, win_h = _pick_window_size(1920, 1080, screen_w, screen_h)
        settings = {
            "res_scale": 4,
            "fullscreen": 1,
            "window_width": win_w,
            "window_height": win_h,
            "aspect": "16:9",
            "anisotropy": 16,
            "cas": 1,
            "occlusion_mode": "exact",
            "pipelined_query": 0,
            "vsync": 0,
            "fps_limit": 0,
            "show_fps": 1,
            "audio_buffer_count": 8,
            "audio_hrtf": 1,
        }

    return {
        "tier": tier,
        "label": label,
        "reason": reason,
        "settings": settings,
    }


def ensure_high_perf_gpu_preference(install, hw=None):
    """Assign High Performance discrete GPU preference for swbf2_recomp.exe on hybrid systems."""
    if sys.platform != "win32" or _is_recomplauncher():
        return False
    if hw is not None and not hw.get("has_hybrid_gpu"):
        return False
    try:
        import winreg
        exe_path = str((install / RUNTIME).resolve())
        key_path = r"Software\Microsoft\DirectX\UserGpuPreferences"
        with winreg.CreateKeyEx(winreg.HKEY_CURRENT_USER, key_path, 0, winreg.KEY_SET_VALUE) as key:
            winreg.SetValueEx(key, exe_path, 0, winreg.REG_SZ, "GpuPreference=2;")
        return True
    except OSError:
        return False


# ---------------------------------------------------------------------------
# Comment-Preserving INI Config I/O
# ---------------------------------------------------------------------------

def load_ini_settings(ini_path):
    values = dict(DEFAULT_INI_VALUES)
    if not ini_path.is_file():
        return values
    try:
        text = ini_path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return values
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith((";", "#", "[")) or "=" not in line:
            continue
        k, v = line.split("=", 1)
        key = k.strip().lower()
        val = v.strip()
        if key in ("aspect", "occlusion_mode"):
            values[key] = val.lower() if key == "occlusion_mode" else val
        elif key in DEFAULT_INI_VALUES:
            try:
                values[key] = int(val)
            except ValueError:
                pass
    return values


def save_ini_settings(ini_path, values, template_path=None):
    source_text = None
    if ini_path.is_file():
        source_text = ini_path.read_text(encoding="utf-8", errors="replace")
    elif template_path is not None and template_path.is_file():
        source_text = template_path.read_text(encoding="utf-8", errors="replace")

    updates = {k: str(v) for k, v in values.items() if k in KEY_SECTIONS}
    written = set()
    out_lines = []

    if source_text is not None:
        current_section = ""
        lines = source_text.splitlines()

        def flush_section(sec):
            for k, val in updates.items():
                if k not in written and KEY_SECTIONS.get(k) == sec:
                    out_lines.append(f"{k}={val}")
                    written.add(k)

        for raw in lines:
            stripped = raw.strip()
            if stripped.startswith("[") and stripped.endswith("]"):
                if current_section:
                    flush_section(current_section)
                current_section = stripped[1:-1].strip()
                out_lines.append(raw)
                continue
            if stripped and not stripped.startswith((";", "#")) and "=" in stripped:
                raw_k, _ = stripped.split("=", 1)
                lk = raw_k.strip().lower()
                if lk in updates:
                    out_lines.append(f"{lk}={updates[lk]}")
                    written.add(lk)
                    continue
            out_lines.append(raw)
        if current_section:
            flush_section(current_section)

    missing_by_section = {}
    for k, val in updates.items():
        if k not in written:
            sec = KEY_SECTIONS.get(k, "Graphics")
            missing_by_section.setdefault(sec, []).append((k, val))
    for sec, pairs in missing_by_section.items():
        if out_lines and out_lines[-1].strip():
            out_lines.append("")
        out_lines.append(f"[{sec}]")
        for k, val in pairs:
            out_lines.append(f"{k}={val}")

    ini_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = ini_path.with_suffix(ini_path.suffix + ".tmp")
    tmp.write_text("\n".join(out_lines) + "\n", encoding="utf-8")
    os.replace(tmp, ini_path)


def run_game(install):
    executable = install / RUNTIME
    if not executable.is_file():
        raise SetupError("The game executable is missing. Extract the complete release ZIP.")
    if sys.platform == "win32":
        ctypes.windll.kernel32.SetDllDirectoryW(None)
    template = install / "bf2_recomp.default.ini"
    ini_path = install / "bf2_recomp.ini"
    if not ini_path.is_file():
        hw = detect_hardware()
        rec = recommend_settings(hw)
        ensure_high_perf_gpu_preference(install, hw)
        save_ini_settings(ini_path, rec["settings"], template if template.is_file() else None)
    flags = subprocess.CREATE_NO_WINDOW if sys.platform == "win32" else 0
    with (install / "stdout.txt").open("wb") as stdout, (install / "stderr.txt").open("wb") as stderr:
        return subprocess.Popen(
            [str(executable)], cwd=install, stdin=subprocess.DEVNULL,
            stdout=stdout, stderr=stderr, creationflags=flags,
        )


# ---------------------------------------------------------------------------
# Auto-Update Engine (pure Python stdlib, HTTPS + SHA-256 verified)
# ---------------------------------------------------------------------------

_VERSION_RE = re.compile(r"^[vV]?(\d+)\.(\d+)\.(\d+)(?:[-.]([0-9A-Za-z.-]+))?$")
_SHA256_LINE_RE = re.compile(r"^([0-9a-fA-F]{64})\s+\*?(.+?)\s*$")
_PROTECTED_CASEFOLD = frozenset(name.casefold() for name in PROTECTED_USER_PATHS)


def parse_version(tag):
    """Parse a release tag like 'v0.1.3' or 'v0.1.0-preview.7' for comparison."""
    if not isinstance(tag, str):
        return None
    match = _VERSION_RE.match(tag.strip())
    if not match:
        return None
    major, minor, patch = int(match.group(1)), int(match.group(2)), int(match.group(3))
    prerelease = match.group(4) or ""
    return ((major, minor, patch), 0 if prerelease else 1, prerelease)


def is_newer_version(remote_tag, local_tag=APP_VERSION):
    """Return True if remote_tag represents a strictly newer version than local_tag."""
    remote = parse_version(remote_tag)
    local = parse_version(local_tag)
    if remote is None or local is None:
        return False
    return remote > local


def _validate_update_url(url):
    if not isinstance(url, str):
        raise SetupError("Invalid update URL.")
    parsed = urllib.parse.urlparse(url)
    host = (parsed.hostname or "").lower()
    if parsed.scheme.lower() != "https" or not host:
        raise SetupError(f"Blocked non-HTTPS update URL: {url}")
    if host not in ALLOWED_UPDATE_HOSTS and not (
        host.endswith(".githubusercontent.com") or host.endswith(".github.com")
    ):
        raise SetupError(f"Blocked untrusted update host: {host}")
    return url


class _SafeRedirectHandler(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        _validate_update_url(newurl)
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def _open_update_url(url, headers=None, timeout=UPDATE_TIMEOUT_SEC):
    _validate_update_url(url)
    req_headers = {"User-Agent": f"BF2classicRecomp/{APP_VERSION}"}
    if headers:
        req_headers.update(headers)
    req = urllib.request.Request(url, headers=req_headers)
    opener = urllib.request.build_opener(_SafeRedirectHandler())
    return opener.open(req, timeout=timeout)


def fetch_latest_release(repo=GITHUB_REPO, current_version=APP_VERSION, timeout=UPDATE_TIMEOUT_SEC):
    """Check GitHub Releases for a newer Windows x64 build. Returns metadata dict or None."""
    api_url = f"https://api.github.com/repos/{repo}/releases/latest"
    with _open_update_url(api_url, headers={"Accept": "application/vnd.github+json"}, timeout=timeout) as resp:
        data = json.loads(resp.read().decode("utf-8"))

    if not isinstance(data, dict) or data.get("draft") or data.get("prerelease"):
        return None

    tag = data.get("tag_name") or ""
    if not is_newer_version(tag, current_version):
        return None

    assets = data.get("assets") or []
    zip_asset = None
    sums_asset = None
    for asset in assets:
        if not isinstance(asset, dict):
            continue
        name = str(asset.get("name") or "")
        url = str(asset.get("browser_download_url") or "")
        if not name or not url:
            continue
        if name.lower().endswith("-windows-x64.zip"):
            zip_asset = asset
        elif name.upper() == "SHA256SUMS":
            sums_asset = asset

    if zip_asset is None:
        return None

    asset_url = _validate_update_url(str(zip_asset["browser_download_url"]))
    sums_url = _validate_update_url(str(sums_asset["browser_download_url"])) if sums_asset else None
    return {
        "tag": tag,
        "name": str(data.get("name") or tag),
        "asset_name": str(zip_asset["name"]),
        "asset_url": asset_url,
        "asset_size": int(zip_asset.get("size") or 0),
        "sha256sums_url": sums_url,
        "html_url": str(data.get("html_url") or ""),
    }


def parse_sha256sums(text, asset_name):
    """Extract the expected lowercase SHA-256 hex digest for asset_name from SHA256SUMS text."""
    target = Path(asset_name).name.casefold()
    for line in text.splitlines():
        match = _SHA256_LINE_RE.match(line.strip())
        if not match:
            continue
        digest, fname = match.group(1).lower(), Path(match.group(2).replace("\\", "/")).name.casefold()
        if fname == target:
            return digest
    return None


def cleanup_update_artifacts(install):
    """Best-effort cleanup of leftover staging directory and update applier script."""
    install = Path(install)
    staging = install / UPDATE_STAGING_DIR
    script = install / UPDATE_SCRIPT_NAME
    if staging.exists():
        shutil.rmtree(staging, ignore_errors=True)
    if script.exists():
        try:
            script.unlink()
        except OSError:
            pass


def can_self_update(install):
    """Return True when running on Windows with a writable packaged install directory."""
    if sys.platform != "win32":
        return False
    install = Path(install)
    if not (install / "Play Battlefront II.exe").is_file():
        return False
    probe = install / f".update-write-test-{os.getpid()}"
    try:
        probe.write_bytes(b"")
        probe.unlink()
        return True
    except OSError:
        return False


def _validate_zip_member_parts(member_name):
    normalized = member_name.replace("\\", "/")
    if normalized.startswith("/") or ntpath.splitdrive(member_name)[0]:
        raise SetupError(f"Unsafe path in update archive: {member_name}")
    parts = tuple(p for p in normalized.split("/") if p != "")
    if not parts:
        return ()
    if any(":" in part for part in parts):
        raise SetupError(f"Unsafe path in update archive: {member_name}")
    checked_path(parts)
    return parts


def stage_update(install, release, report=lambda _: None, timeout=DOWNLOAD_TIMEOUT_SEC):
    """Download, verify, and extract a release ZIP into install/.update-staging/payload."""
    install = Path(install)
    asset_name = str(release.get("asset_name") or "")
    checked_path((asset_name,))
    asset_url = _validate_update_url(str(release["asset_url"]))
    sums_url = release.get("sha256sums_url")
    if sums_url:
        sums_url = _validate_update_url(str(sums_url))

    staging = install / UPDATE_STAGING_DIR
    if staging.exists():
        shutil.rmtree(staging, ignore_errors=True)
    staging.mkdir(parents=True, exist_ok=True)
    zip_path = staging / asset_name
    payload = staging / "payload"
    payload.mkdir(parents=True, exist_ok=True)

    hasher = sha256()
    downloaded = 0
    expected_size = int(release.get("asset_size") or 0)

    try:
        with _open_update_url(asset_url, timeout=timeout) as resp:
            if not expected_size:
                header_len = resp.headers.get("Content-Length")
                if header_len and header_len.isdigit():
                    expected_size = int(header_len)
            with zip_path.open("wb") as out:
                while True:
                    chunk = resp.read(65536)
                    if not chunk:
                        break
                    out.write(chunk)
                    hasher.update(chunk)
                    downloaded += len(chunk)
                    if expected_size > 0:
                        report(min(1.0, max(0.0, downloaded / expected_size)))
        report(1.0)

        actual_digest = hasher.hexdigest().lower()
        if sums_url:
            with _open_update_url(sums_url, timeout=timeout) as resp:
                sums_text = resp.read().decode("utf-8", errors="replace")
            expected_digest = parse_sha256sums(sums_text, asset_name)
            if not expected_digest:
                raise SetupError(f"SHA256SUMS does not contain an entry for {asset_name}.")
            if actual_digest != expected_digest:
                raise SetupError(
                    f"Update checksum mismatch for {asset_name} "
                    f"(expected {expected_digest[:12]}..., got {actual_digest[:12]}...)."
                )

        with zipfile.ZipFile(zip_path, "r") as archive:
            bad = archive.testzip()
            if bad is not None:
                raise SetupError(f"Update archive failed integrity check at: {bad}")
            for info in archive.infolist():
                parts = _validate_zip_member_parts(info.filename)
                if not parts:
                    continue
                if parts[0].casefold() in _PROTECTED_CASEFOLD:
                    continue
                if info.is_dir() or info.filename.endswith(("/", "\\")):
                    continue
                target = payload.joinpath(*parts)
                target.parent.mkdir(parents=True, exist_ok=True)
                with archive.open(info, "r") as src, target.open("wb") as dst:
                    shutil.copyfileobj(src, dst, length=65536)

        if not (payload / "Play Battlefront II.exe").is_file() or not (payload / RUNTIME).is_file():
            raise SetupError("Update archive is missing required executable files.")
        return payload
    except Exception:
        shutil.rmtree(staging, ignore_errors=True)
        raise


def _strip_trailing_sep(path):
    return str(Path(path).resolve()).rstrip("\\/")


def build_update_script(install, payload, pid, relaunch_args=None):
    """Build the Windows batch script that waits for exit, applies payload, and relaunches."""
    install_dir = _strip_trailing_sep(install)
    payload_dir = _strip_trailing_sep(payload)
    staging_dir = _strip_trailing_sep(Path(install) / UPDATE_STAGING_DIR)
    exe_path = f"{install_dir}\\Play Battlefront II.exe"

    args = [str(a) for a in (relaunch_args or []) if a]
    if "--no-update" not in args:
        args.append("--no-update")
    quoted_args = " ".join(f'"{a}"' if " " in a else a for a in args)

    return "\r\n".join([
        "@echo off",
        "setlocal",
        f"set \"PID={int(pid)}\"",
        "for /L %%I in (1,1,30) do (",
        "    tasklist /FI \"PID eq %PID%\" /FO CSV /NH 2>nul | findstr /C:\"\\\"%PID%\\\"\" >nul",
        "    if errorlevel 1 goto apply",
        "    ping -n 2 127.0.0.1 >nul",
        ")",
        ":apply",
        f"robocopy \"{payload_dir}\" \"{install_dir}\" /E /R:5 /W:1 /NFL /NDL /NJH /NJS >nul",
        f"rmdir /S /Q \"{staging_dir}\" 2>nul",
        f"start \"\" \"{exe_path}\" {quoted_args}",
        "(goto) 2>nul & del \"%~f0\"",
        "",
    ])


def launch_update_applier(install, payload, relaunch_args=None):
    """Write .update-apply.cmd and spawn it detached so the launcher can exit and be replaced."""
    install = Path(install)
    script_path = install / UPDATE_SCRIPT_NAME
    script_text = build_update_script(install, payload, os.getpid(), relaunch_args=relaunch_args)
    script_path.write_text(script_text, encoding="utf-8", newline="")
    flags = 0
    if sys.platform == "win32":
        flags = getattr(subprocess, "CREATE_NO_WINDOW", 0) | getattr(subprocess, "DETACHED_PROCESS", 0)
    subprocess.Popen(
        ["cmd.exe", "/c", str(script_path)],
        cwd=str(install),
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        creationflags=flags,
        close_fds=True,
    )
    return script_path


def _apply_dark_titlebar(window):
    if sys.platform != "win32":
        return
    try:
        window.update_idletasks()
        hwnd = ctypes.windll.user32.GetParent(window.winfo_id())
        val = ctypes.c_int(1)
        for attr in (20, 19):  # DWMWA_USE_IMMERSIVE_DARK_MODE (Win11 / older Win10)
            ctypes.windll.dwmapi.DwmSetWindowAttribute(hwnd, attr, ctypes.byref(val), ctypes.sizeof(val))
    except Exception:
        pass


def _make_button(parent, text, command, bg=BG_CTRL, fg=FG_HI, hover_bg=BG_CTRL_HOV,
                 font=("Segoe UI", 9, "bold"), padx=12, pady=6, border=BORDER, state="normal"):
    btn = tk.Button(
        parent, text=text, command=command,
        bg=bg, fg=fg, activeforeground=fg, activebackground=hover_bg,
        disabledforeground="#64748B", relief="flat", bd=0,
        highlightthickness=1, highlightbackground=border, highlightcolor=ACCENT_CYAN,
        font=font, padx=padx, pady=pady, cursor="hand2" if state == "normal" else "arrow",
        state=state,
    )

    def _enter(_):
        if str(btn["state"]) != "disabled":
            btn.configure(bg=hover_bg)

    def _leave(_):
        if str(btn["state"]) != "disabled":
            btn.configure(bg=bg)

    btn.bind("<Enter>", _enter)
    btn.bind("<Leave>", _leave)
    return btn


def _resolve_icon_path(install):
    candidates = []
    meipass = getattr(sys, "_MEIPASS", None)
    if meipass:
        candidates.append(Path(meipass) / "bf2_recomp.ico")
    if install:
        candidates.append(Path(install) / "bf2_recomp.ico")
    candidates.append(Path(__file__).resolve().parents[1] / "bf2_recomp" / "assets" / "bf2_recomp.ico")
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


def player_setup(install, quick_launch=False, auto_update=True):
    cleanup_update_artifacts(install)

    if not (install / RUNTIME).is_file():
        root = tk.Tk()
        root.withdraw()
        messagebox.showerror("Battlefront II Launcher",
                             "Extract the complete release ZIP, then open Play Battlefront II.", parent=root)
        root.destroy()
        return 1

    existing_game = find_existing_game_dir(install)
    disc_present = existing_game is not None

    if quick_launch and disc_present:
        if auto_update and can_self_update(install):
            try:
                release = fetch_latest_release(timeout=4)
                if release is not None:
                    payload = stage_update(install, release)
                    launch_update_applier(install, payload, ["--quick-launch", "--no-update"])
                    return 0
            except (OSError, SetupError, urllib.error.URLError, ValueError, zipfile.BadZipFile):
                cleanup_update_artifacts(install)
        try:
            verify_xbe_file(existing_game / "default.xbe")
            process = run_game(install)
            return process.wait()
        except (OSError, SetupError):
            pass

    ini_path = install / "bf2_recomp.ini"
    template_path = install / "bf2_recomp.default.ini"
    hw = detect_hardware()
    rec = recommend_settings(hw)
    auto_tuned_now = False

    if not ini_path.is_file():
        ensure_high_perf_gpu_preference(install, hw)
        save_ini_settings(ini_path, rec["settings"], template_path if template_path.is_file() else None)
        current_vals = dict(DEFAULT_INI_VALUES)
        current_vals.update(rec["settings"])
        auto_tuned_now = True
    else:
        current_vals = load_ini_settings(ini_path)
        if hw.get("has_hybrid_gpu"):
            ensure_high_perf_gpu_preference(install, hw)

    root = tk.Tk()
    ico_path = _resolve_icon_path(install)
    if ico_path is not None:
        try:
            root.iconbitmap(default=str(ico_path))
        except tk.TclError:
            pass
    root.title(f"Star Wars: Battlefront II (Recomp) — Launcher ({APP_VERSION})")
    root.configure(bg=BG_ROOT)
    root.resizable(False, False)

    # Dark ttk styling for Comboboxes and Progressbar
    style = ttk.Style(root)
    try:
        style.theme_use("clam")
    except tk.TclError:
        pass
    style.configure("Holo.TCombobox",
                    fieldbackground=BG_CTRL, background=BG_CTRL, foreground=FG_HI,
                    arrowcolor=ACCENT_CYAN, bordercolor=BORDER, lightcolor=BG_CTRL, darkcolor=BG_CTRL,
                    padding=4)
    style.map("Holo.TCombobox",
              fieldbackground=[("readonly", BG_CTRL)],
              selectbackground=[("readonly", BG_CTRL)],
              selectforeground=[("readonly", FG_HI)],
              bordercolor=[("focus", ACCENT_CYAN)])
    root.option_add("*TCombobox*Listbox.background", BG_CTRL)
    root.option_add("*TCombobox*Listbox.foreground", FG_HI)
    root.option_add("*TCombobox*Listbox.selectBackground", ACCENT_CYAN_DK)
    root.option_add("*TCombobox*Listbox.selectForeground", FG_HI)
    style.configure("Holo.Horizontal.TProgressbar",
                    troughcolor=BG_CTRL, background=ACCENT_CYAN, bordercolor=BORDER, thickness=10)

    # Header Banner
    header = tk.Frame(root, bg=BG_HEADER, height=68)
    header.pack(fill="x")
    tk.Frame(header, bg=ACCENT_CYAN, width=4).pack(side="left", fill="y")
    h_text = tk.Frame(header, bg=BG_HEADER, padx=16, pady=12)
    h_text.pack(side="left", fill="both", expand=True)
    tk.Label(h_text, text="STAR WARS: BATTLEFRONT II", bg=BG_HEADER, fg=FG_HI,
             font=("Segoe UI", 15, "bold")).pack(anchor="w")
    tk.Label(h_text, text=f"NATIVE PC RECOMPILATION  //  {APP_VERSION}  //  TACTICAL LAUNCHER",
             bg=BG_HEADER, fg=ACCENT_CYAN_HI, font=("Segoe UI", 8, "bold")).pack(anchor="w")

    badge_col = ACCENT_EMERALD if disc_present else ACCENT_AMBER
    badge_txt = "DISC READY" if disc_present else "IMPORT NEEDED"
    status_badge = tk.Label(header, text=badge_txt, bg=BG_CTRL, fg=badge_col,
                            font=("Segoe UI", 8, "bold"), padx=10, pady=4,
                            highlightthickness=1, highlightbackground=badge_col)
    status_badge.pack(side="right", padx=18)
    tk.Frame(root, bg=ACCENT_CYAN, height=1).pack(fill="x")

    body = tk.Frame(root, bg=BG_ROOT, padx=18, pady=14)
    body.pack(fill="both", expand=True)

    # Toast / feedback status line
    toast_var = tk.StringVar(
        value="First launch detected: optimal settings auto-applied for your PC." if auto_tuned_now else ""
    )

    # Hidden-by-default Auto-Update Banner (shown only while downloading/applying an update)
    update_card = tk.Frame(body, bg=BG_CARD, highlightthickness=1, highlightbackground=ACCENT_CYAN)
    update_hdr = tk.Frame(update_card, bg="#142033", padx=10, pady=5)
    update_hdr.pack(fill="x")
    tk.Frame(update_hdr, bg=ACCENT_CYAN, width=3, height=14).pack(side="left", padx=(0, 8))
    tk.Label(update_hdr, text="AUTO-UPDATE", bg="#142033", fg=ACCENT_CYAN_HI,
             font=("Segoe UI", 8, "bold")).pack(side="left")
    update_inner = tk.Frame(update_card, bg=BG_CARD, padx=12, pady=8)
    update_inner.pack(fill="x")
    update_status_var = tk.StringVar(value="Checking for updates...")
    tk.Label(update_inner, textvariable=update_status_var, bg=BG_CARD, fg=FG_HI,
             font=("Segoe UI", 8, "bold")).pack(anchor="w", pady=(0, 4))
    update_progress = ttk.Progressbar(update_inner, maximum=1.0, style="Holo.Horizontal.TProgressbar")
    update_progress.pack(fill="x")

    def make_card(parent, title, accent=ACCENT_CYAN):
        card = tk.Frame(parent, bg=BG_CARD, highlightthickness=1, highlightbackground=BORDER)
        card.pack(fill="x", pady=(0, 10))
        hdr = tk.Frame(card, bg="#142033", padx=10, pady=5)
        hdr.pack(fill="x")
        tk.Frame(hdr, bg=accent, width=3, height=14).pack(side="left", padx=(0, 8))
        tk.Label(hdr, text=title, bg="#142033", fg=ACCENT_CYAN_HI,
                 font=("Segoe UI", 8, "bold")).pack(side="left")
        inner = tk.Frame(card, bg=BG_CARD, padx=12, pady=10)
        inner.pack(fill="x")
        return inner, hdr, card

    # Card 1: Hardware Profile & Auto-Tune
    hw_inner, hw_hdr, hw_card = make_card(body, "SYSTEM PROFILE & AUTO-TUNE")
    tier_color = {
        "PERFORMANCE": ACCENT_EMERALD,
        "BALANCED": ACCENT_CYAN,
        "HIGH": ACCENT_CYAN_HI,
        "ULTRA": ACCENT_AMBER,
    }.get(rec["tier"], ACCENT_CYAN)
    tk.Label(hw_hdr, text=f"RECOMMENDED: {rec['label'].upper()}", bg=BG_CTRL, fg=tier_color,
             font=("Segoe UI", 7, "bold"), padx=8, pady=2,
             highlightthickness=1, highlightbackground=tier_color).pack(side="right")

    specs_grid = tk.Frame(hw_inner, bg=BG_CARD)
    specs_grid.pack(fill="x")
    vram_str = f"{hw['primary_vram_mb']} MB" if hw["primary_vram_mb"] > 0 else "Shared"
    gpu_tag = "Discrete" if hw["primary_is_discrete"] else "Integrated"
    spec_rows = [
        ("CPU", f"{hw['cpu_name']}  ({hw['cpu_cores']}C / {hw['cpu_threads']}T{'  AVX2' if hw['cpu_avx2'] else ''})"),
        ("GPU", f"{hw['primary_gpu']}  ({vram_str}, {gpu_tag})"),
        ("RAM / DISPLAY", f"{hw['ram_gb']:.1f} GB RAM  |  {hw['screen_w']}x{hw['screen_h']} @ {hw['refresh_hz']} Hz"),
    ]
    for r_idx, (lbl, val) in enumerate(spec_rows):
        tk.Label(specs_grid, text=lbl, bg=BG_CARD, fg=FG_DIM, width=14, anchor="w",
                 font=("Segoe UI", 8, "bold")).grid(row=r_idx, column=0, sticky="w", pady=1)
        tk.Label(specs_grid, text=val, bg=BG_CARD, fg=FG_HI, anchor="w",
                 font=("Segoe UI", 8)).grid(row=r_idx, column=1, sticky="w", pady=1)

    rec_bar = tk.Frame(hw_inner, bg=BG_CARD)
    rec_bar.pack(fill="x", pady=(8, 0))
    tk.Label(rec_bar, text=rec["reason"], bg=BG_CARD, fg=FG_MID,
             font=("Segoe UI", 8)).pack(side="left")

    # Card 2: Quick Display & Performance Settings
    cfg_inner, _, _ = make_card(body, "DISPLAY, PERFORMANCE & AUDIO")
    grid = tk.Frame(cfg_inner, bg=BG_CARD)
    grid.pack(fill="x")
    grid.columnconfigure(1, weight=1)
    grid.columnconfigure(3, weight=1)

    res_choices = ["1x (640x480)", "2x (1280x720 HD)", "3x (1920x1080 FHD)", "4x (2560x1440 QHD)"]
    mode_choices = [DISPLAY_MODE_LABELS[0], DISPLAY_MODE_LABELS[1], DISPLAY_MODE_LABELS[2]]
    win_choices = [f"{w}x{h}" for (w, h) in WINDOW_SIZE_PRESETS]
    occ_choices = ["Fast (60 FPS)", "Exact (GPU)"]
    fps_choices = ["Uncapped" if v == 0 else f"{v} FPS" for v in FPS_CAP_CHOICES]
    buf_choices = [f"{v} buffers" for v in AUDIO_BUF_CHOICES]

    res_var = tk.StringVar()
    mode_var = tk.StringVar()
    win_var = tk.StringVar()
    aspect_var = tk.StringVar()
    occ_var = tk.StringVar()
    fps_var = tk.StringVar()
    buf_var = tk.StringVar()
    cas_var = tk.BooleanVar()
    vsync_var = tk.BooleanVar()
    hrtf_var = tk.BooleanVar()
    hud_var = tk.BooleanVar()

    def apply_dict_to_vars(vals):
        rs = max(1, min(4, int(vals.get("res_scale", 2))))
        res_var.set(res_choices[rs - 1])
        fm = max(0, min(2, int(vals.get("fullscreen", 0))))
        mode_var.set(DISPLAY_MODE_LABELS[fm])
        ww, wh = int(vals.get("window_width", 1280)), int(vals.get("window_height", 720))
        wstr = f"{ww}x{wh}"
        win_var.set(wstr if wstr in win_choices else "1280x720")
        asp = str(vals.get("aspect", "16:9"))
        aspect_var.set(asp if asp in ASPECT_CHOICES else "16:9")
        occ_var.set("Fast (60 FPS)" if str(vals.get("occlusion_mode", "exact")).lower() in ("conservative", "1") else "Exact (GPU)")
        fl = int(vals.get("fps_limit", 0))
        fps_var.set("Uncapped" if fl == 0 else (f"{fl} FPS" if fl in FPS_CAP_CHOICES else "60 FPS"))
        ab = int(vals.get("audio_buffer_count", 8))
        best_ab = min(AUDIO_BUF_CHOICES, key=lambda x: abs(x - ab))
        buf_var.set(f"{best_ab} buffers")
        cas_var.set(bool(int(vals.get("cas", 1))))
        vsync_var.set(bool(int(vals.get("vsync", 0))))
        hrtf_var.set(bool(int(vals.get("audio_hrtf", 1))))
        hud_var.set(bool(int(vals.get("show_fps", 1))))

    def vars_to_dict():
        rs = res_choices.index(res_var.get()) + 1 if res_var.get() in res_choices else 2
        fm = next((k for k, v in DISPLAY_MODE_LABELS.items() if v == mode_var.get()), 0)
        try:
            ww_s, wh_s = win_var.get().split("x", 1)
            ww, wh = int(ww_s), int(wh_s)
        except ValueError:
            ww, wh = 1280, 720
        occ = "conservative" if occ_var.get().startswith("Fast") else "exact"
        ft = fps_var.get()
        fl = 0 if ft == "Uncapped" else int(ft.split()[0])
        ab = int(buf_var.get().split()[0])
        return {
            "res_scale": rs,
            "fullscreen": fm,
            "window_width": ww,
            "window_height": wh,
            "aspect": aspect_var.get(),
            "occlusion_mode": occ,
            "fps_limit": fl,
            "audio_buffer_count": ab,
            "cas": 1 if cas_var.get() else 0,
            "vsync": 1 if vsync_var.get() else 0,
            "audio_hrtf": 1 if hrtf_var.get() else 0,
            "show_fps": 1 if hud_var.get() else 0,
        }

    def add_combo(r, c, label, var, values):
        tk.Label(grid, text=label, bg=BG_CARD, fg=FG_MID, font=("Segoe UI", 8, "bold"),
                 anchor="w").grid(row=r, column=c * 2, sticky="w", padx=(0 if c == 0 else 16, 8), pady=4)
        cb = ttk.Combobox(grid, textvariable=var, values=values, state="readonly",
                          style="Holo.TCombobox", width=20, font=("Segoe UI", 8))
        cb.grid(row=r, column=c * 2 + 1, sticky="ew", pady=4)
        return cb

    add_combo(0, 0, "Internal 3D Res", res_var, res_choices)
    add_combo(0, 1, "Display Mode", mode_var, mode_choices)
    add_combo(1, 0, "Window Size", win_var, win_choices)
    add_combo(1, 1, "Aspect Ratio", aspect_var, ASPECT_CHOICES)
    add_combo(2, 0, "Occlusion Culling", occ_var, occ_choices)
    add_combo(2, 1, "Target FPS Cap", fps_var, fps_choices)
    add_combo(3, 0, "Audio Buffers", buf_var, buf_choices)

    chk_frame = tk.Frame(cfg_inner, bg=BG_CARD)
    chk_frame.pack(fill="x", pady=(10, 0))
    for text, var in (
        ("FidelityFX CAS", cas_var),
        ("VSync", vsync_var),
        ("3D Audio HRTF", hrtf_var),
        ("FPS HUD", hud_var),
    ):
        tk.Checkbutton(
            chk_frame, text=text, variable=var,
            bg=BG_CARD, fg=FG_HI, selectcolor=BG_CTRL,
            activebackground=BG_CARD, activeforeground=ACCENT_CYAN_HI,
            font=("Segoe UI", 8, "bold"), cursor="hand2",
        ).pack(side="left", padx=(0, 18))

    apply_dict_to_vars(current_vals)

    def do_auto_tune():
        merged = dict(current_vals)
        merged.update(rec["settings"])
        apply_dict_to_vars(merged)
        gpu_ok = ensure_high_perf_gpu_preference(install, hw)
        save_ini_settings(ini_path, merged, template_path if template_path.is_file() else None)
        suffix = " + dGPU preference set." if gpu_ok else "."
        toast_var.set(f"Auto-tuned to {rec['label']}{suffix}")

    _make_button(rec_bar, "AUTO-TUNE FOR THIS PC", do_auto_tune,
                 bg=BG_CTRL, fg=ACCENT_CYAN_HI, hover_bg=BG_CTRL_HOV,
                 border=ACCENT_CYAN, padx=10, pady=4, font=("Segoe UI", 8, "bold")).pack(side="right")

    # Card 3: Xbox Disc Setup
    disc_inner, _, _ = make_card(body, "XBOX DISC DATA", accent=ACCENT_EMERALD if disc_present else ACCENT_AMBER)
    disc_msg_var = tk.StringVar(
        value="Original Xbox Battlefront II (2005) disc files verified — ready to deploy."
        if disc_present else
        "Select your original Xbox Battlefront II (2005) ISO/XISO or extracted folder to import (all regions & revisions supported)."
    )
    tk.Label(disc_inner, textvariable=disc_msg_var, bg=BG_CARD,
             fg=ACCENT_EMERALD if disc_present else FG_MID,
             font=("Segoe UI", 8, "bold" if disc_present else "normal")).pack(anchor="w")

    disc_controls = tk.Frame(disc_inner, bg=BG_CARD)
    progress = ttk.Progressbar(disc_inner, maximum=1.0, style="Holo.Horizontal.TProgressbar")
    if not disc_present:
        disc_controls.pack(fill="x", pady=(8, 4))
        progress.pack(fill="x", pady=(4, 0))

    # Toast Feedback Label
    toast_lbl = tk.Label(body, textvariable=toast_var, bg=BG_ROOT, fg=ACCENT_EMERALD,
                         font=("Segoe UI", 8, "bold"), anchor="w")
    toast_lbl.pack(fill="x", pady=(0, 6))

    # Footer Actions
    footer = tk.Frame(body, bg=BG_ROOT)
    footer.pack(fill="x")

    updates = SimpleQueue()
    update_events = SimpleQueue()
    busy = False
    process = None
    closing = False

    def set_disc_ready():
        nonlocal disc_present
        disc_present = True
        status_badge.configure(text="DISC READY", fg=ACCENT_EMERALD, highlightbackground=ACCENT_EMERALD)
        disc_msg_var.set("Original Xbox Battlefront II (2005) disc files verified — ready to deploy.")
        disc_controls.pack_forget()
        progress.pack_forget()
        play_btn.configure(state="normal", cursor="hand2")

    def poll():
        nonlocal busy, process
        try:
            while True:
                event, value = updates.get_nowait()
                if event == "progress":
                    progress.configure(value=value)
                    continue
                busy = False
                iso_btn.configure(state="normal")
                folder_btn.configure(state="normal")
                if event == "error":
                    toast_lbl.configure(fg=ACCENT_CRIMSON)
                    toast_var.set("Import failed.")
                    messagebox.showerror("Could not import Battlefront II disc", value, parent=root)
                else:
                    set_disc_ready()
                    toast_lbl.configure(fg=ACCENT_EMERALD)
                    toast_var.set("Disc import complete! Ready to play.")
                return
        except Empty:
            root.after(60, poll)

    def choose(folder):
        nonlocal busy
        if busy:
            return
        if folder:
            selected = filedialog.askdirectory(parent=root, title="Choose your extracted Xbox disc")
        else:
            selected = filedialog.askopenfilename(
                parent=root, title="Choose your Xbox disc image",
                filetypes=[("Xbox disc images", "*.iso *.xiso"), ("All files", "*")],
            )
        if not selected:
            return
        busy = True
        iso_btn.configure(state="disabled")
        folder_btn.configure(state="disabled")
        progress.configure(value=0)
        toast_lbl.configure(fg=ACCENT_CYAN_HI)
        toast_var.set("Importing and verifying Xbox disc files...")

        def work():
            try:
                import_disc(Path(selected), install, lambda v: updates.put(("progress", v)))
            except (OSError, SetupError, XisoError, RecursionError) as error:
                updates.put(("error", str(error)))
            else:
                updates.put(("done", None))

        Thread(target=work, daemon=True).start()
        root.after(60, poll)

    iso_btn = _make_button(disc_controls, "CHOOSE ISO IMAGE...", lambda: choose(False),
                           bg=BG_CTRL, fg=FG_HI, border=ACCENT_CYAN)
    iso_btn.pack(side="left", padx=(0, 8))
    folder_btn = _make_button(disc_controls, "CHOOSE EXTRACTED FOLDER...", lambda: choose(True),
                              bg=BG_CTRL, fg=FG_HI, border=BORDER)
    folder_btn.pack(side="left")

    def do_save():
        save_ini_settings(ini_path, vars_to_dict(), template_path if template_path.is_file() else None)
        toast_lbl.configure(fg=ACCENT_EMERALD)
        toast_var.set("Settings saved to bf2_recomp.ini")

    def do_reset():
        apply_dict_to_vars(DEFAULT_INI_VALUES)
        toast_lbl.configure(fg=ACCENT_AMBER)
        toast_var.set("Loaded factory defaults (click Save or Play to write).")

    def do_open_folder():
        if sys.platform == "win32":
            os.startfile(str(install))
        else:
            subprocess.Popen(["xdg-open", str(install)])

    def do_play():
        nonlocal process, closing
        if busy or not disc_present:
            return
        try:
            save_ini_settings(ini_path, vars_to_dict(), template_path if template_path.is_file() else None)
            existing = find_existing_game_dir(install)
            if existing is None:
                raise SetupError("No Xbox disc files found. Import an ISO/XISO or extracted disc folder first.")
            verify_xbe_file(existing / "default.xbe")
            process = run_game(install)
        except (OSError, SetupError) as error:
            messagebox.showerror("Could not start Battlefront II", str(error), parent=root)
            return
        closing = True
        root.destroy()

    play_btn = _make_button(
        footer, "PLAY BATTLEFRONT II", do_play,
        bg=ACCENT_CYAN, fg=BG_ROOT, hover_bg=ACCENT_CYAN_HI,
        border=ACCENT_CYAN_HI, font=("Segoe UI", 10, "bold"),
        padx=22, pady=8, state="normal" if disc_present else "disabled",
    )
    play_btn.pack(side="left", padx=(0, 10))
    _make_button(footer, "Save Settings", do_save, padx=14, pady=8).pack(side="left", padx=(0, 8))
    _make_button(footer, "Open Folder", do_open_folder, padx=14, pady=8).pack(side="left", padx=(0, 8))
    _make_button(footer, "Reset Defaults", do_reset, padx=14, pady=8).pack(side="right")

    def start_update_download(release):
        nonlocal busy
        tag = release["tag"]
        busy = True
        play_btn.configure(state="disabled", cursor="arrow")
        iso_btn.configure(state="disabled")
        folder_btn.configure(state="disabled")
        update_status_var.set(f"Updating to {tag}... Downloading release package")
        update_progress.configure(value=0)
        update_card.pack(fill="x", pady=(0, 10), before=hw_card)
        toast_lbl.configure(fg=ACCENT_CYAN_HI)
        toast_var.set(f"Downloading update {tag}...")

        def download_work():
            try:
                payload = stage_update(
                    install, release,
                    lambda v: update_events.put(("progress", v)),
                )
            except (OSError, SetupError, urllib.error.URLError, ValueError, zipfile.BadZipFile) as error:
                update_events.put(("update_error", str(error)))
            else:
                update_events.put(("staged", (tag, payload)))

        Thread(target=download_work, daemon=True).start()

    def poll_updates():
        nonlocal busy, closing
        if closing:
            return
        keep_polling = True
        try:
            while True:
                event, value = update_events.get_nowait()
                if event == "no_update":
                    keep_polling = False
                elif event == "update_found":
                    if not busy and not closing:
                        start_update_download(value)
                    else:
                        keep_polling = False
                elif event == "progress":
                    update_progress.configure(value=value)
                    pct = int(round(value * 100))
                    update_status_var.set(f"Downloading update... {pct}%")
                elif event == "staged":
                    tag, payload = value
                    update_status_var.set(f"Installing {tag} and restarting...")
                    update_progress.configure(value=1.0)
                    try:
                        launch_update_applier(install, payload, ["--no-update"])
                    except OSError as error:
                        update_card.pack_forget()
                        busy = False
                        iso_btn.configure(state="normal")
                        folder_btn.configure(state="normal")
                        if disc_present:
                            play_btn.configure(state="normal", cursor="hand2")
                        toast_lbl.configure(fg=ACCENT_AMBER)
                        toast_var.set(f"Update check skipped: {error}")
                        keep_polling = False
                    else:
                        closing = True
                        root.destroy()
                        return
                elif event == "update_error":
                    update_card.pack_forget()
                    busy = False
                    iso_btn.configure(state="normal")
                    folder_btn.configure(state="normal")
                    if disc_present:
                        play_btn.configure(state="normal", cursor="hand2")
                    toast_lbl.configure(fg=ACCENT_AMBER)
                    toast_var.set(f"Auto-update skipped: {value}")
                    keep_polling = False
        except Empty:
            pass
        if keep_polling and not closing:
            root.after(100, poll_updates)

    if auto_update and can_self_update(install):
        def check_work():
            try:
                release = fetch_latest_release()
            except (OSError, SetupError, urllib.error.URLError, ValueError):
                update_events.put(("no_update", None))
            else:
                if release is not None:
                    update_events.put(("update_found", release))
                else:
                    update_events.put(("no_update", None))

        Thread(target=check_work, daemon=True).start()
        root.after(100, poll_updates)

    def close():
        nonlocal closing
        if not busy:
            closing = True
            root.destroy()

    root.protocol("WM_DELETE_WINDOW", close)
    _apply_dark_titlebar(root)
    root.mainloop()
    return process.wait() if process is not None else 0


def run_prepare(install, source=None, stream=None):
    """Headless RecompLauncher prepare step emitting progress / wrong-input lines."""
    if stream is None:
        stream = sys.stdout
    install = Path(install)
    dest = install / "game_files"
    _cleanup_stale_imports(install)
    _emit_line(stream, "progress 0.01 Checking your Xbox disc")

    # Already imported and verified (e.g. update re-run or after Free Up Space).
    if dest.exists() and not dest.is_symlink() and not dest.is_junction() and has_game_files(dest):
        try:
            verify_xbe_file(dest / "default.xbe")
        except SetupError as error:
            reason = " ".join(str(error).split())
            _emit_line(stream, f"wrong-input game {reason}")
            return 1
        _emit_line(stream, "progress 1 Already set up")
        return 0

    if source is None:
        _emit_line(
            stream,
            "wrong-input game Game files are missing. Select your original Xbox Battlefront II (2005) disc again.",
        )
        return 1

    last_pct = [-1]

    def report(fraction):
        pct = max(0, min(100, int(round(fraction * 100))))
        if pct == last_pct[0]:
            return
        last_pct[0] = pct
        # Map 0..100% into 0.02..0.99 so 0.01 stays reserved for checking and 1 for completion.
        scaled = 0.02 + 0.97 * (pct / 100.0)
        _emit_line(stream, f"progress {scaled:.2f} Importing Battlefront II disc ({pct}%)")

    try:
        import_disc(Path(source), install, report=report)
    except (SetupError, XisoError) as error:
        reason = " ".join(str(error).split())
        _emit_line(stream, f"wrong-input game {reason}")
        return 1
    except (OSError, RecursionError) as error:
        _emit_line(stream, " ".join(str(error).split()))
        return 1

    _emit_line(stream, "progress 1 Ready to play")
    return 0


def main():
    install = Path(sys.executable if getattr(sys, "frozen", False) else __file__).resolve().parent
    parser = argparse.ArgumentParser()
    parser.add_argument("--import-only", type=Path)
    parser.add_argument("--prepare", action="store_true",
                        help="Run headless RecompLauncher Easy Setup import with progress output.")
    parser.add_argument("--game", type=Path,
                        help="Path to original Xbox ISO/XISO or extracted disc folder (used with --prepare).")
    parser.add_argument("--install-dir", type=Path, default=install)
    parser.add_argument("--auto-tune", action="store_true",
                        help="Detect hardware, write optimal bf2_recomp.ini, and exit.")
    parser.add_argument("--quick-launch", action="store_true",
                        help="Skip the launcher UI and start the game immediately if disc files are ready.")
    parser.add_argument("--no-update", action="store_true",
                        help="Skip the automatic GitHub release update check on launch.")
    parser.add_argument("--check-update", action="store_true",
                        help="Check GitHub Releases for a newer version and exit.")
    args = parser.parse_args()
    install = args.install_dir.resolve()
    auto_update = (not args.no_update) and (not _is_recomplauncher())
    if args.check_update:
        if _is_recomplauncher():
            _emit_line(sys.stdout, f"Updates disabled under RecompLauncher ({APP_VERSION})")
            return 0
        try:
            release = fetch_latest_release()
        except (OSError, SetupError, urllib.error.URLError, ValueError) as error:
            msg = f"Update check failed (current {APP_VERSION}): {error}"
            if sys.stdout is not None:
                print(msg)
            return 1
        if release is not None:
            msg = f"Update available: {APP_VERSION} -> {release['tag']} ({release['asset_name']})"
        else:
            msg = f"Up to date: {APP_VERSION}"
        if sys.stdout is not None:
            print(msg)
        return 0
    if args.prepare:
        return run_prepare(install, source=args.game)
    if args.import_only:
        try:
            import_disc(args.import_only, install)
        except (OSError, SetupError, XisoError, RecursionError) as error:
            (install / "setup-error.txt").write_text(str(error) + "\n", encoding="utf-8")
            return 1
        return 0
    if args.auto_tune:
        hw = detect_hardware()
        rec = recommend_settings(hw)
        gpu_set = ensure_high_perf_gpu_preference(install, hw)
        ini_path = install / "bf2_recomp.ini"
        template = install / "bf2_recomp.default.ini"
        save_ini_settings(ini_path, rec["settings"], template if template.is_file() else None)
        summary = (
            f"Tier: {rec['tier']} ({rec['label']})\n"
            f"CPU: {hw['cpu_name']} ({hw['cpu_cores']}C/{hw['cpu_threads']}T)\n"
            f"GPU: {hw['primary_gpu']} ({hw['primary_vram_mb']} MB VRAM, hybrid={hw['has_hybrid_gpu']}, dGPU_pref={gpu_set})\n"
            f"RAM: {hw['ram_gb']:.1f} GB | Display: {hw['screen_w']}x{hw['screen_h']} @ {hw['refresh_hz']} Hz\n"
            f"Settings: {rec['settings']}\n"
        )
        print(summary, end="")
        try:
            (install / "auto-tune.txt").write_text(summary, encoding="utf-8")
        except OSError:
            pass
        return 0
    return player_setup(install, quick_launch=args.quick_launch, auto_update=auto_update)


if __name__ == "__main__":
    sys.exit(main())
