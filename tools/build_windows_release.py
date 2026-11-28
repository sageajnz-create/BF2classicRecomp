"""Build a Windows x64 ZIP from a previously built runtime."""

import argparse
from importlib.metadata import distribution
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
from zipfile import ZIP_DEFLATED, ZipFile

import pefile


ROOT = Path(__file__).resolve().parents[1]
STARTER = "Play Battlefront II"


def verify_amd64(path):
    with pefile.PE(str(path), fast_load=True) as image:
        if image.FILE_HEADER.Machine != pefile.MACHINE_TYPE["IMAGE_FILE_MACHINE_AMD64"]:
            raise ValueError(f"Expected an x64 Windows binary: {path}")


def make_release(runtime, vc_runtime, version, output):
    if not re.fullmatch(r"v?[0-9]+\.[0-9]+\.[0-9]+(?:[-.][a-zA-Z0-9.-]+)?", version):
        raise ValueError("Use a version such as v0.1.0-preview.1.")
    if vc_runtime.name.lower() != "vcruntime140.dll":
        raise ValueError("Pass the x64 vcruntime140.dll from the Visual Studio REDIST directory.")
    verify_amd64(runtime)
    verify_amd64(vc_runtime)
    xboxrecomp = ROOT / "tools/xboxrecomp"
    python_path = Path(sys.base_prefix)
    pyinstaller = distribution("pyinstaller")
    pyinstaller_license = next(item for item in pyinstaller.files if item.name == "COPYING.txt")

    output.mkdir(parents=True, exist_ok=True)
    package = output / f"BF2classicRecomp-{version}-Windows-x64.zip"
    with TemporaryDirectory(prefix=".pack-", dir=output) as temp:
        work = Path(temp)
        subprocess.run([
            sys.executable, "-m", "PyInstaller", "--onefile", "--windowed",
            "--noupx", "--noconfirm", "--name", STARTER,
            "--specpath", str(work), "--workpath", str(work / "build"),
            "--distpath", str(work / "bin"), "--paths", str(ROOT),
            str(ROOT / "tools/windows_setup.py"),
        ], cwd=ROOT, check=True)
        starter = work / "bin" / f"{STARTER}.exe"
        verify_amd64(starter)
        contents = {
            starter.name: starter,
            "swbf2_recomp.exe": runtime,
            "vcruntime140.dll": vc_runtime,
            "bf2_recomp.default.ini": ROOT / "bf2_recomp.ini",
            "recomplauncher.json": ROOT / "recomplauncher.json",
            "Start Here.txt": ROOT / "docs/WINDOWS_QUICKSTART.md",
            "licenses/xboxrecomp-MIT.txt": xboxrecomp / "LICENSE",
            "licenses/xboxrecomp-NOTICE.txt": xboxrecomp / "NOTICE",
            "licenses/LGPL-2.1.txt": xboxrecomp / "LICENSES/LGPL-2.1.txt",
            "licenses/Python.txt": python_path / "LICENSE.txt",
            "licenses/Tcl-Tk.txt": next((python_path / "tcl").glob("tk*/demos/license.terms")),
            "licenses/PyInstaller.txt": pyinstaller.locate_file(pyinstaller_license),
        }
        staged = work / "release.zip"
        with ZipFile(staged, "w", compression=ZIP_DEFLATED, compresslevel=6) as archive:
            for name, source in contents.items():
                archive.write(source, name)
        with ZipFile(staged) as archive:
            if archive.testzip() is not None:
                raise ValueError("The ZIP failed its integrity check.")
        staged.replace(package)
    return package


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--vc-runtime", type=Path, required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--output", type=Path, default=ROOT / "out/windows-release")
    args = parser.parse_args()
    package = make_release(args.runtime.resolve(), args.vc_runtime.resolve(), args.version, args.output.resolve())
    print(package)


if __name__ == "__main__":
    main()
