"""Package Bistro Release x64. With --study, Build/BistroPrivate/Karakeep.ini
is included verbatim. Share that ZIP only with the closed study group.
"""
import argparse
from pathlib import Path
import re
import subprocess
from zipfile import ZipFile, ZIP_DEFLATED

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "Build/bin/x64/Release/App"
PRIVATE = ROOT / "Build/BistroPrivate"
LAUNCHER = b'@echo off\r\nsetlocal DisableDelayedExpansion\r\nstart "" /D "%~dp0Bistro" "%~dp0Bistro\\App.exe"\r\n'


def files(app):
    yield app / "App.exe", "App.exe"
    yield ROOT / "LICENSE", "LICENSE"
    yield ROOT / "Apps/App/Config/Engine.ini", "Config/Engine.ini"
    yield ROOT / "tools/Bistro-participant.txt", "README.txt"
    for pattern in ("msvcp140*.dll", "vcruntime140*.dll", "concrt140.dll", "vccorlib140.dll"):
        for path in app.glob(pattern):
            yield path, path.name
    for name in ("D3D12Core.dll", "D3D12StateObjectCompiler.dll", "LICENSE.txt"):
        yield app / "D3D12" / name, "D3D12/" + name

    # Use tracked inputs. Never walk the runtime output tree, which can contain
    # personal settings, old DLLs, logs, captures, cached assets and run history.
    paths = subprocess.check_output([
        "git", "ls-files", "-z", "--",
        "Assets/Scenes/Amazon Lumberyard Bistro", "Assets/Models/GeorgeousLinden",
        "Assets/Models/MightyOak", "Assets/Models/KhronosFox/glTF",
        "Assets/Models/KhronosFox/LICENSE.md", "Assets/Models/MGPUSoldier",
        "Assets/Textures/Environment/grasscube1024.dds", "Assets/Textures/UI/BistroDemoHUD.png",
        "Assets/Textures/Particles/mgpu-fountain-atlas.png", "External/Runtime",
        "Apps/App/Shaders", "Engine/Engine.RendererDX12/Shaders"
    ], cwd=ROOT).decode().split("\0")
    for name in filter(None, paths):
        path = ROOT / name
        if name.startswith("External/Runtime/"):
            name = name.removeprefix("External/Runtime/")
            if not name.startswith("Licenses/") and path.suffix != ".dll":
                continue
            if name.startswith(("Ak", "Wwise", "Auro", "iZotope", "MasteringSuite", "McDSP")) or name.endswith("-mtd.dll"):
                continue
        elif "/Shaders/" in name:
            if path.suffix not in (".hlsl", ".hlsli"):
                continue
            name = ("Shaders/App/" if name.startswith("Apps/") else "Shaders/RendererDX12/") + name.split("/Shaders/")[1]
        elif path.suffix.lower() not in (".obj", ".mtl", ".png", ".dds", ".gltf", ".bin", ".fbx") and path.name != "LICENSE.md":
            continue
        yield path, name
    for name in ("NIS/NIS_Main.hlsl", "NIS/NIS_Scaler.h", "XeGTAO/XeGTAO.h",
                 "XeGTAO/XeGTAO.hlsli", "ParallelSort/ffx_parallelsort.h"):
        yield app / "Shaders" / name, "Shaders/" + name


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--study", action="store_true", help="Include the private shared experiment key")
    parser.add_argument("--app-dir", type=Path, default=APP, help="Release folder containing App.exe")
    parser.add_argument("--label", help="Optional build label for the archive filename")
    args = parser.parse_args()
    if args.label and not re.fullmatch(r"[a-zA-Z0-9._-]+", args.label):
        parser.error("Use letters, digits, dots, underscores or hyphens in the label")
    PRIVATE.mkdir(parents=True, exist_ok=True)
    ini = b"[Karakeep]\r\nEnabled=0\r\nApiToken=\r\n"
    if args.study:
        ini = (PRIVATE / "Karakeep.ini").read_bytes()
        if not re.fullmatch(rb"\[Karakeep\]\r?\nEnabled=1\r?\nApiToken=ak2_[a-f0-9]{20}_[a-f0-9]{32}\s*", ini):
            raise SystemExit("Invalid experiment INI")
    base = "Bistro-Study-x64" if args.study else "Bistro-Local-x64"
    archive = PRIVATE / (base + ("-" + args.label if args.label else "") + ".zip")
    inputs = list(files(args.app_dir))
    names = {name for _, name in inputs}
    for required in ("dxcompiler.dll", "assimp-vc143-mt.dll", "msvcp140.dll", "vcruntime140.dll",
                     "Assets/Scenes/Amazon Lumberyard Bistro/Interior/interior.obj"):
        if required not in names:
            raise SystemExit("Missing runtime dependency: " + required)
    with ZipFile(archive, "x", ZIP_DEFLATED, compresslevel=2) as out:
        out.writestr("Запустить Bistro.cmd", LAUNCHER)
        out.writestr("Bistro/Config/Karakeep.ini", ini)
        for path, name in inputs:
            with path.open("rb") as source:
                if source.read(42).startswith(b"version https://git-lfs.github.com/spec/"):
                    raise SystemExit("Unresolved LFS file: " + name)
            out.write(path, "Bistro/" + name)
    print(archive, archive.stat().st_size)


if __name__ == "__main__":
    main()
