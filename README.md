# Alpha Tether

Alpha Tether is a Python toolkit for tethered Sony still capture on Windows x64.
Use it to discover cameras, connect by serial number, and save RAW files and
previews to a folder you choose.

The initial hardware target is the ILCE-7RM4 over USB. The native host builds
against Sony Camera Remote SDK 2.02.00 and has passed discovery with no camera
connected. Capture and reconnect on real hardware are pending.

## Build and install

You'll need Python 3.11 or later, CMake 3.21 or later, Visual Studio 2022 or
later C++ Build Tools with the Windows SDK, and the Win64 Sony Camera Remote SDK.
Download the SDK from Sony and extract `SimpleCli.zip` outside the repository.
Pass the extracted folder containing `app` and `external` as `-SdkRoot`.
[Sony Camera Remote SDK downloads](https://support.d-imaging.sony.co.jp/app/sdk/en/index.html)

Run from the repository root in PowerShell.

```powershell
& ./native/build-windows.ps1 -SdkRoot 'C:/sdk/SimpleCli' -BuildDir build/native -Discover
python -m pip install .
```

Keep the staged runtime DLLs next to `build/native/Release/alpha_tether_host.exe`.
Use a fresh build directory when changing SDK versions. If CMake is outside
your PATH, pass its executable with `-CMake`. To choose a Visual Studio version,
pass its generator name with `-Generator`.

### Use in another project

Add Alpha Tether as a Git submodule, pin it to a commit, and install it with
`python -m pip install ./path/to/alpha-tether`. Build the native host from
that checkout and pass its executable path to Python. Once a release tag is
available, you can also install the Python package directly from it.

```powershell
python -m pip install "alpha-tether @ git+https://github.com/Lloyd-Davies/alpha-tether.git@<tag>"
```

## Capture an image

Set the camera to PC Remote mode and choose the recording format on the camera.

```python
from pathlib import Path

from alpha_tether import Camera, discover

host = Path("build/native/Release/alpha_tether_host.exe")
cameras = discover(host)
if not cameras:
    raise SystemExit("No Sony camera found.")

with Camera(host, cameras[0].serial, "captures") as camera:
    result = camera.capture()
    print(result.raw_path, result.preview_path)
```

Each camera session owns a native process. Use a separate output folder for
each camera. A capture call sends at most one capture request. After a camera
or communication error, the next explicit call reconnects by serial number.

## Tests

Run `python -m unittest discover -s tests -v` after installing the package.
The tests use a subprocess fixture and run without a camera or the Sony SDK.

[CI](.github/workflows/ci.yml) tests the installed package on Windows and Linux,
checks the wheel and source archive, and verifies the Windows missing-SDK
diagnostic. Real single- and dual-camera RAW capture and reconnect are manual
checks for the first release tag.

## License

Alpha Tether is an independent project released under the MIT License.
Sony's SDK is separately licensed and obtained directly from Sony. The build
stages its runtime libraries for local use. Keep SDK files out of the repository
and distribution archives. [MIT License](LICENSE) · [Sony SDK agreement](https://support.d-imaging.sony.co.jp/app/sdk/licenseagreement/en.html)
