"""Verify the source-only distribution contract for Alpha Tether."""

import sys
import tarfile
import zipfile
from email.parser import BytesParser
from pathlib import Path, PurePosixPath


BLOCKED_SUFFIXES = {".arw", ".cab", ".dll", ".exe", ".lib", ".msi", ".sys", ".zip"}
BLOCKED_DIRECTORIES = {"build", "cradapter", "crsdk", "remotecli", "simplecli",
                       "sourcecodeofopensourcesoftware"}
BLOCKED_FILES = {"cameraremote_sdk.h", "crcommanddata.h", "crerror.h",
                 "idevicecallback.h", "mit-license-draft.txt"}


def one_distribution(directory: Path, pattern: str) -> Path:
    matches = list(directory.glob(pattern))
    if len(matches) != 1:
        raise SystemExit(f"Expected one {pattern} in {directory}, found {len(matches)}.")
    return matches[0]


def check_contents(label: str, names: set[str], required: set[str]) -> None:
    unexpected = []
    for name in sorted(names):
        path = PurePosixPath(name.lower())
        if (
            path.suffix in BLOCKED_SUFFIXES
            or path.name in BLOCKED_FILES
            or any(part in BLOCKED_DIRECTORIES or part.startswith("crsdk_")
                   for part in path.parts[:-1])
        ):
            unexpected.append(name)
    missing = required - names
    if unexpected or missing:
        raise SystemExit(f"{label}: missing {sorted(missing)}, excluded files {unexpected}")


def main(directory: Path) -> None:
    wheel_path = one_distribution(directory, "*.whl")
    archive_path = one_distribution(directory, "*.tar.gz")
    with zipfile.ZipFile(wheel_path) as wheel:
        names = set(wheel.namelist())
        metadata_name = next(name for name in names if name.endswith(".dist-info/METADATA"))
        metadata_dir = PurePosixPath(metadata_name).parent
        check_contents("Wheel", names, {
            "alpha_tether/__init__.py",
            "alpha_tether/_host.py",
            str(metadata_dir / "licenses/LICENSE"),
        })
        metadata = BytesParser().parsebytes(wheel.read(metadata_name))
        if metadata["License-Expression"] != "MIT":
            raise SystemExit("Wheel must declare MIT as its license expression.")

    with tarfile.open(archive_path) as archive:
        names = {name.partition("/")[2] for name in archive.getnames() if "/" in name}
        check_contents("Source distribution", names, {
            "LICENSE",
            "README.md",
            "pyproject.toml",
            "native/CMakeLists.txt",
            "native/build-windows.ps1",
            "native/sony_host.cpp",
            "src/alpha_tether/__init__.py",
            "src/alpha_tether/_host.py",
        })
    print("Verified MIT metadata and source-only wheel and source distribution.")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
