#!/usr/bin/env python3
"""Assemble the MikanTap release zip from a built tree.

    python tools/package.py --build-dir build

On Windows it writes dist/MikanTap_<version>_Win64.zip, and on macOS
dist/MikanTap_<version>_MacArm64.zip. <version> is the VERSION of the project()
call in CMakeLists.txt.

The Windows zip is flat: MikanTap.exe and everything it needs at run time sit at
the zip root, so the extracted folder runs as it is on a machine with nothing
installed.

The contents are an allowlist, not a copy of the build folders, which also hold
import libraries and the other tools.

  from the build folder   MikanTap.exe, the libdatachannel DLL its post-build
                          step copied beside it, and spoutpattern.exe
  from Visual Studio      the VC++ runtime DLLs the two programs and the
                          libdatachannel DLL import, so no redistributable
                          install is needed on the target machine
  from the repo root      LICENSE and NOTICE.md
  from tools/             release_readme.txt, as README.txt
  into licenses/          the license text of everything the zip carries from
                          others

The macOS zip holds MikanTap.app and syphonpattern at its root, as the build
left them: a release signs them and has Apple's notary service check them
before this script runs. Both link only frameworks of the system, so there is
no library to carry.

  from the build folder   MikanTap.app and syphonpattern, and the license
                          texts of libdatachannel and what it holds, whose
                          source the build fetched
  from deps/              the license texts of OpenSSL and Syphon
  from the repo root      LICENSE and NOTICE.md
  from tools/             release_readme_macos.txt, as README.txt

The release workflow runs this script, and so does a release cut by hand.
"""

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

CONFIGURATION = "Release"

# Relative to the build folder, and the name each has at the zip root
BINARIES = {
    f"app/{CONFIGURATION}/MikanTap.exe": "MikanTap.exe",
    f"app/{CONFIGURATION}/datachannel.dll": "datachannel.dll",
    f"tools/spoutpattern/{CONFIGURATION}/spoutpattern.exe": "spoutpattern.exe",
}

# The VC++ runtime DLLs the binaries above import. A new import shows up as a
# program that will not start from the extracted zip, which the release workflow
# checks.
VC_RUNTIME_DLLS = ["msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll"]

# Relative to the repo root, and the name each has in the zip
ROOT_FILES = {
    "LICENSE": "LICENSE",
    "NOTICE.md": "NOTICE.md",
    "tools/release_readme.txt": "README.txt",
}

MAC_ROOT_FILES = {
    "LICENSE": "LICENSE",
    "NOTICE.md": "NOTICE.md",
    "tools/release_readme_macos.txt": "README.txt",
}

# macOS: relative to the build folder, and the name each has at the zip root.
# MikanTap.app is a folder and goes in whole.
MAC_BINARIES = {
    "app/MikanTap.app": "MikanTap.app",
    "tools/syphonpattern/syphonpattern": "syphonpattern",
}

MAC_APP_EXECUTABLE = "MikanTap.app/Contents/MacOS/MikanTap"

LIBDATACHANNEL_DIR = "deps/libdatachannel/libdatachannel-v0.25.0-windows-x64"

# License texts, relative to the repo root, and where each goes under licenses/
LICENSES = {
    f"{LIBDATACHANNEL_DIR}/LICENSE": "libdatachannel/LICENSE",
    f"{LIBDATACHANNEL_DIR}/share/licenses/OpenSSL.txt": "libdatachannel/OpenSSL.txt",
    f"{LIBDATACHANNEL_DIR}/share/licenses/libjuice.txt": "libdatachannel/libjuice.txt",
    f"{LIBDATACHANNEL_DIR}/share/licenses/libsrtp.txt": "libdatachannel/libsrtp.txt",
    f"{LIBDATACHANNEL_DIR}/share/licenses/usrsctp.txt": "libdatachannel/usrsctp.txt",
    "deps/Spout2-2.007h/LICENSE": "Spout2/LICENSE",
}

# The same for the macOS zip
MAC_LICENSES = {
    "deps/openssl/LICENSE.txt": "libdatachannel/OpenSSL.txt",
    "deps/syphon/LICENSE.txt": "Syphon/LICENSE.txt",
}

# Where the macOS build fetched libdatachannel's source, relative to the build
# folder, with the license texts taken from it and where each goes under
# licenses/
MAC_LIBDATACHANNEL_DIR = "_deps/libdatachannel-src"
MAC_LIBDATACHANNEL_LICENSES = {
    "LICENSE": "libdatachannel/LICENSE",
    "deps/libjuice/LICENSE": "libdatachannel/libjuice.txt",
    "deps/libsrtp/LICENSE": "libdatachannel/libsrtp.txt",
    "deps/usrsctp/LICENSE.md": "libdatachannel/usrsctp.txt",
    "deps/plog/LICENSE": "libdatachannel/plog.txt",
}

# What both zips carry
COMMON_LICENSES = {
    "thirdparty/imgui/LICENSE.txt": "imgui/LICENSE.txt",
    "thirdparty/nlohmann_json/LICENSE.MIT": "nlohmann_json/LICENSE.MIT",
    "thirdparty/cpp-httplib/LICENSE": "cpp-httplib/LICENSE",
    "thirdparty/fonts/MochiyPopOne/OFL.txt": "MochiyPopOne/OFL.txt",
}

# NVIDIA's encoder API header carries its license as its opening comment, and
# has no license file of its own
NVENC_HEADER = "deps/nvenc/nvEncodeAPI.h"
NVENC_LICENSE = "nvenc/LICENSE.txt"


def fail(message):
    print(f"package.py: {message}", file=sys.stderr)
    sys.exit(1)


def read_version():
    text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    match = re.search(r"project\(\s*MikanTap\s+VERSION\s+([0-9]+(?:\.[0-9]+)*)", text)
    if not match:
        fail("no project(MikanTap VERSION ...) in CMakeLists.txt")
    return match.group(1)


def find_vc_runtime_dir():
    """The newest x64 Microsoft.VC*.CRT folder of the installed Visual Studio."""
    candidates = []
    redist = os.environ.get("VCToolsRedistDir")
    if redist:
        candidates += glob.glob(os.path.join(redist, "x64", "Microsoft.VC*.CRT"))
    if not candidates:
        vswhere = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) \
            / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
        if vswhere.is_file():
            result = subprocess.run(
                [str(vswhere), "-latest", "-products", "*", "-property", "installationPath"],
                capture_output=True, text=True, check=False)
            install = result.stdout.strip().splitlines()
            if install:
                candidates += glob.glob(os.path.join(
                    install[0], "VC", "Redist", "MSVC", "[0-9]*", "x64", "Microsoft.VC*.CRT"))
    if not candidates:
        return None

    def version_key(path):
        version = Path(path).parent.parent.name
        return tuple(int(part) for part in version.split(".") if part.isdigit())

    return Path(max(candidates, key=version_key))


def copy_into(stage, source, relative):
    if not source.is_file():
        fail(f"missing {source}")
    target = stage / relative
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, target)


def write_nvenc_license(stage):
    """The header's opening comment, with the comment marks taken off."""
    header = ROOT / NVENC_HEADER
    if not header.is_file():
        fail(f"missing {header}")
    text = header.read_text(encoding="utf-8", errors="replace")
    match = re.match(r"\s*/\*(.*?)\*/", text, re.S)
    if not match or "Permission is hereby granted" not in match.group(1):
        fail(f"{header} does not open with the license comment this script takes from it")
    lines = [re.sub(r"^\s*\* ?", "", line).rstrip() for line in match.group(1).strip("\n").splitlines()]
    target = stage / "licenses" / NVENC_LICENSE
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text("\n".join(lines).strip() + "\n", encoding="utf-8")


def new_stage(path):
    if path.exists():
        shutil.rmtree(path)
    path.mkdir(parents=True)
    return path


def package_mac(version, build_dir, out_dir):
    name = f"MikanTap_{version}_MacArm64"
    stage = new_stage(out_dir / name)

    # ditto copies a bundle with its signature and the notary's ticket whole
    for source, target in MAC_BINARIES.items():
        if not (build_dir / source).exists():
            fail(f"missing {build_dir / source}")
        subprocess.run(["ditto", str(build_dir / source), str(stage / target)], check=True)
    for source, target in MAC_ROOT_FILES.items():
        copy_into(stage, ROOT / source, target)
    for source, target in {**MAC_LICENSES, **COMMON_LICENSES}.items():
        copy_into(stage, ROOT / source, Path("licenses") / target)
    for source, target in MAC_LIBDATACHANNEL_LICENSES.items():
        copy_into(stage, build_dir / MAC_LIBDATACHANNEL_DIR / source, Path("licenses") / target)

    # Python's zipfile drops the mark that makes a file a program, and ditto keeps it
    zip_path = out_dir / f"{name}.zip"
    if zip_path.exists():
        zip_path.unlink()
    subprocess.run(["ditto", "-c", "-k", str(stage), str(zip_path)], check=True)

    with zipfile.ZipFile(zip_path) as archive:
        names = archive.namelist()
        if MAC_APP_EXECUTABLE not in names:
            fail(f"{MAC_APP_EXECUTABLE} is not in the zip")
        if archive.testzip() is not None:
            fail("the zip failed its CRC check")

    shutil.rmtree(stage)
    size_mb = zip_path.stat().st_size / (1024 * 1024)
    print(f"wrote {zip_path} ({len(names)} entries, {size_mb:.1f} MB)")


def package(args, version, build_dir, out_dir):
    name = f"MikanTap_{version}_Win64"
    stage = new_stage(out_dir / name)

    for source, target in BINARIES.items():
        copy_into(stage, build_dir / source, target)
    for source, target in ROOT_FILES.items():
        copy_into(stage, ROOT / source, target)
    for source, target in {**LICENSES, **COMMON_LICENSES}.items():
        copy_into(stage, ROOT / source, Path("licenses") / target)
    write_nvenc_license(stage)

    if not args.no_vc_runtime:
        runtime_dir = find_vc_runtime_dir()
        if runtime_dir is None:
            fail("no VC++ runtime folder found (VCToolsRedistDir or vswhere). "
                 "Pass --no-vc-runtime to package without it.")
        for dll in VC_RUNTIME_DLLS:
            copy_into(stage, runtime_dir / dll, dll)
        print(f"included {len(VC_RUNTIME_DLLS)} VC++ runtime DLLs from {runtime_dir}")

    zip_path = out_dir / f"{name}.zip"
    if zip_path.exists():
        zip_path.unlink()
    files = sorted(path for path in stage.rglob("*") if path.is_file())
    with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
        for path in files:
            archive.write(path, path.relative_to(stage).as_posix())

    with zipfile.ZipFile(zip_path) as archive:
        names = archive.namelist()
        if "MikanTap.exe" not in names:
            fail("MikanTap.exe is not at the zip root")
        if archive.testzip() is not None:
            fail("the zip failed its CRC check")

    shutil.rmtree(stage)
    size_mb = zip_path.stat().st_size / (1024 * 1024)
    print(f"wrote {zip_path} ({len(names)} files, {size_mb:.1f} MB)")


def main():
    parser = argparse.ArgumentParser(description="Assemble the MikanTap release zip.")
    parser.add_argument("--build-dir", default="build", help="the CMake build folder (default build)")
    parser.add_argument("--out", default="dist", help="output folder (default dist)")
    parser.add_argument("--version", help="override the version read from CMakeLists.txt")
    parser.add_argument("--no-vc-runtime", action="store_true", help="leave the VC++ runtime DLLs out of the Windows zip")
    parser.add_argument("--print-version", action="store_true",
                        help="print the version from CMakeLists.txt and exit")
    args = parser.parse_args()

    if args.print_version:
        print(read_version())
        return

    build_dir = Path(args.build_dir)
    if not build_dir.is_absolute():
        build_dir = ROOT / build_dir
    out_dir = Path(args.out)
    if not out_dir.is_absolute():
        out_dir = ROOT / out_dir

    out_dir.mkdir(parents=True, exist_ok=True)
    if sys.platform == "darwin":
        package_mac(args.version or read_version(), build_dir, out_dir)
    else:
        package(args, args.version or read_version(), build_dir, out_dir)


if __name__ == "__main__":
    main()
