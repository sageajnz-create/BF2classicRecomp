"""Import the player's original Xbox disc files and start the installed runtime."""

import argparse
import ctypes
from hashlib import file_digest, sha256
import ntpath
import os
from pathlib import Path
from queue import Empty, SimpleQueue
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Thread
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

from tools.xboxrecomp.tools.xiso.xdvdfs import Xiso, XisoError


XBE_SHA256 = "3d02643d58131613ff280ce243db0e40280d9ff5b635824b8aeb7f418dc14734"
DISC_FILES = ("default.xbe", "dashupdate.xbe", "downloader.xbe", "update.xbe")
DISC_DIRECTORIES = ("Data", "media")
RUNTIME = "swbf2_recomp.exe"
XBE_SIZE = 5132288


class SetupError(Exception):
    pass


def verify_xbe(digest):
    if digest != XBE_SHA256:
        raise SetupError(
            "This copy uses a different Xbox executable. Select an original Xbox "
            "Battlefront II (2005) disc dump supported by this release."
        )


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


def import_disc(source, install, report=lambda _: None):
    dest = install / "game_files"
    if dest.exists() or dest.is_symlink() or dest.is_junction():
        if has_game_files(dest):
            with (dest / "default.xbe").open("rb") as xbe:
                verify_xbe(file_digest(xbe, "sha256").hexdigest())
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
            with (source / "default.xbe").open("rb") as xbe:
                verify_xbe(file_digest(xbe, "sha256").hexdigest())
            copy_files(files, staging, shutil.copyfile, report)
        else:
            with Xiso(source) as image:
                entry = image.find("default.xbe")
                if entry is None or entry.is_dir or entry.size != XBE_SIZE:
                    raise SetupError("This image does not contain the supported Xbox executable.")
                verify_xbe(sha256(image.read(entry)).hexdigest())
                copy_files(list(iso_files(image)), staging, image.extract, report)
        staging.rename(dest)


def run_game(install):
    executable = install / RUNTIME
    if not executable.is_file():
        raise SetupError("The game executable is missing. Extract the complete release ZIP.")
    ctypes.windll.kernel32.SetDllDirectoryW(None)
    template = install / "bf2_recomp.default.ini"
    if template.is_file():
        try:
            with (install / "bf2_recomp.ini").open("xb") as config:
                config.write(template.read_bytes())
        except FileExistsError:
            pass
    with (install / "stdout.txt").open("wb") as stdout, (install / "stderr.txt").open("wb") as stderr:
        return subprocess.Popen(
            [str(executable)], cwd=install, stdin=subprocess.DEVNULL,
            stdout=stdout, stderr=stderr, creationflags=subprocess.CREATE_NO_WINDOW,
        )


def player_setup(install):
    root = tk.Tk()
    root.title("Battlefront II Setup")
    root.resizable(False, False)

    if not (install / RUNTIME).is_file():
        root.withdraw()
        messagebox.showerror("Battlefront II Setup", "Extract the complete release ZIP, then open Play Battlefront II.", parent=root)
        root.destroy()
        return 1
    if has_game_files(install / "game_files") or has_game_files(install):
        root.withdraw()
        try:
            imported = install / "game_files"
            existing = imported if has_game_files(imported) else install
            with (existing / "default.xbe").open("rb") as xbe:
                verify_xbe(file_digest(xbe, "sha256").hexdigest())
            process = run_game(install)
        except (OSError, SetupError) as error:
            messagebox.showerror("Could not start Battlefront II", str(error), parent=root)
            root.destroy()
            return 1
        root.destroy()
        return process.wait()

    panel = ttk.Frame(root, padding=24)
    panel.pack(fill="both", expand=True)
    ttk.Label(panel, text="Choose your Xbox disc", font=("Segoe UI", 15, "bold")).pack(anchor="w")
    ttk.Label(
        panel,
        text="Select your Battlefront II (2005) ISO or extracted disc folder.\n"
             "Setup copies the game files and then starts the game.",
        padding=(0, 8, 0, 16),
    ).pack(anchor="w")
    controls = ttk.Frame(panel)
    controls.pack(fill="x")
    status = tk.StringVar(value="")
    ttk.Label(panel, textvariable=status, wraplength=410, padding=(0, 12, 0, 4)).pack(anchor="w")
    progress = ttk.Progressbar(panel, maximum=1.0)
    progress.pack(fill="x")
    updates = SimpleQueue()
    busy = False
    process = None

    def poll():
        nonlocal busy, process
        try:
            while True:
                event, value = updates.get_nowait()
                if event == "progress":
                    progress.configure(value=value)
                    continue
                busy = False
                iso_button.state(["!disabled"])
                folder_button.state(["!disabled"])
                if event == "error":
                    status.set("Import failed.")
                    messagebox.showerror("Could not set up Battlefront II", value, parent=root)
                else:
                    process = value
                    root.destroy()
                return
        except Empty:
            root.after(60, poll)

    def choose(folder):
        nonlocal busy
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
        iso_button.state(["disabled"])
        folder_button.state(["disabled"])
        progress.configure(value=0)
        status.set("Importing game files...")

        def work():
            try:
                import_disc(Path(selected), install, lambda value: updates.put(("progress", value)))
                started = run_game(install)
            except (OSError, SetupError, XisoError, RecursionError) as error:
                updates.put(("error", str(error)))
            else:
                updates.put(("done", started))

        Thread(target=work, daemon=True).start()
        root.after(60, poll)

    def close():
        if not busy:
            root.destroy()

    iso_button = ttk.Button(controls, text="Choose ISO...", command=lambda: choose(False))
    iso_button.pack(side="left", padx=(0, 8))
    folder_button = ttk.Button(controls, text="Choose extracted folder...", command=lambda: choose(True))
    folder_button.pack(side="left")
    root.protocol("WM_DELETE_WINDOW", close)
    root.mainloop()
    return process.wait() if process is not None else 0


def main():
    install = Path(sys.executable if getattr(sys, "frozen", False) else __file__).resolve().parent
    parser = argparse.ArgumentParser()
    parser.add_argument("--import-only", type=Path)
    parser.add_argument("--install-dir", type=Path, default=install)
    args = parser.parse_args()
    install = args.install_dir.resolve()
    if args.import_only:
        try:
            import_disc(args.import_only, install)
        except (OSError, SetupError, XisoError, RecursionError) as error:
            (install / "setup-error.txt").write_text(str(error) + "\n", encoding="utf-8")
            return 1
        return 0
    return player_setup(install)


if __name__ == "__main__":
    sys.exit(main())
