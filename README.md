# Alpha Tether

Direct Python tethered capture for Sony cameras. The initial target is Windows
x64, Python 3.11+, and the ILCE-7RM4. Sony Camera Remote SDK 2.02.00 has
passed a Release build and a discovery smoke test with no cameras connected.
The ILCE-7RM4 capture and reconnect checks are pending.

## Build and install

Install CMake 3.21+, Visual Studio 2022 or later C++ build tools with the Windows SDK,
and obtain the Win64 Camera Remote SDK directly from [Sony](https://support.d-imaging.sony.co.jp/app/sdk/en/index.html).
Extract `SimpleCli.zip` from the Sony download. Use the extracted directory
that contains `app` and `external` as the SDK root. Run from a checkout.

```powershell
& ./native/build-windows.ps1 -SdkRoot C:/sdk/SimpleCli -BuildDir build/native -Discover
python -m pip install .
```

The script uses CMake's default Visual Studio generator. To select an installed
version explicitly, pass `-Generator 'Visual Studio 17 2022'` or the generator
for your version. If CMake is only available through Visual Studio, run from
Developer PowerShell or pass its executable path with `-CMake`.
Keep the locally staged runtime libraries beside the executable. Use a clean
build directory when changing SDK versions.

After the first tag is published, install with
`python -m pip install "alpha-tether @ git+https://github.com/OWNER/alpha-tether.git@TAG"`,
using the public URL and tag. To use a submodule, pin its checkout to that
tag's commit and run `python -m pip install ./path/to/alpha-tether`.
Both install methods use a separately built native host.

## Capture

Set the camera to PC Remote mode and choose the recording format on the camera.
Use a separate output directory for each camera.

```python
from pathlib import Path

from alpha_tether import Camera, discover

host = Path("build/native/Release/alpha_tether_host.exe")
cameras = discover(host)
if not cameras:
    raise SystemExit("No Sony camera found.")

with Camera(host, cameras[0].serial, "captures") as camera:
    image = camera.capture()
    print(image.raw_path, image.preview_path)
```

The result contains any RAW and preview files reported by the host. Each camera
owns a native process. After a camera or communication error, the next capture
reconnects by serial. Each call sends at most one capture command to the host.

## Licensing and Sony SDK

Alpha Tether is an independent project. Sony and its affiliates do not develop,
license, endorse, or support Alpha Tether.

Alpha Tether is licensed under the [MIT License](LICENSE).
The Sony Camera Remote SDK is separately licensed. Obtain it directly from
Sony, review the terms for your version and jurisdiction, and build the native
host locally. Keep Sony SDK headers, libraries, drivers, samples, manuals, and
archives out of the repository and any distribution artifacts. The local
build stages the runtime libraries alongside the executable for local use.

See the [Sony Camera Remote SDK agreement](https://support.d-imaging.sony.co.jp/app/sdk/licenseagreement/en.html).


## Verify

Run `python -m unittest discover -s tests -v` after installing the package.
Before the first public tag, verify real single- and dual-camera RAW capture
and reconnect, confirm the SDK distribution terms, and review the public files and
artifacts for company information and unauthorized SDK material.

## Continuous integration

GitHub Actions tests the installed Python package on Windows and runs a portable
subprocess test on Linux. It also builds and checks the wheel and source archive
and verifies the Windows build diagnostic for a missing Sony SDK.

To check a real native build locally, run the build command above with the SDK
you obtained from Sony. Hardware capture and reconnect remain manual release
checks. CI verifies distributions without publishing them.
