"""Direct Python capture through the Alpha Tether native host."""
from dataclasses import dataclass
from pathlib import Path
from threading import RLock

from ._host import CameraError, Host, HostError

__all__ = ["Camera", "CameraError", "CameraInfo", "CaptureResult", "HostError", "discover"]


@dataclass(frozen=True, slots=True)
class CameraInfo:
    model: str
    serial: str
    interface: str


@dataclass(frozen=True, slots=True)
class CaptureResult:
    raw_path: Path | None
    preview_path: Path | None
    preview_format: str | None


def _inventory(host: Host) -> list[dict]:
    return host.request("enumerate", timeout=20)["cameras"]


def discover(host_path: str | Path) -> list[CameraInfo]:
    """List cameras using a temporary native host."""
    host = Host(Path(host_path).resolve())
    try:
        return [CameraInfo(item["model"], item["serial"], item["interface"])
                for item in _inventory(host)]
    finally:
        host.close()


class Camera:
    """A persistent connection to one camera selected by its Sony SDK ID."""

    def __init__(self, host_path: str | Path, serial: str, output_dir: str | Path):
        if not serial:
            raise ValueError("A camera serial is required.")
        self._output = Path(output_dir).resolve()
        if any(character in str(self._output) for character in "\t\r\n"):
            raise ValueError("The output directory cannot contain tabs or line breaks.")
        self._serial = serial
        self._host = Host(Path(host_path).resolve())
        self._index: int | None = None
        self._lock = RLock()

    def connect(self) -> None:
        """Connect by serial, resolving the SDK index on every new connection."""
        with self._lock:
            if self._index is not None:
                return
            self._output.mkdir(parents=True, exist_ok=True)
            try:
                matches = [item for item in _inventory(self._host)
                           if item["serial"] == self._serial]
                if len(matches) != 1:
                    raise CameraError("Camera serial is missing or ambiguous.")
                index = matches[0]["sdk_index"]
                if type(index) is not int or not 0 <= index < 8:
                    raise HostError("Camera host returned an unsupported camera index.")
                response = self._host.request("connect", index, self._output, timeout=90)
                if response.get("ready") is not True:
                    raise CameraError("Camera host did not report a ready connection.")
                self._index = index
            except Exception:
                self._host.close()
                raise

    def capture(self, *, timeout_ms: int = 30_000) -> CaptureResult:
        """Capture once. After an error, the next explicit capture reconnects."""
        if type(timeout_ms) is not int or not 1 <= timeout_ms <= 2_147_483_647:
            raise ValueError("timeout_ms must be a positive 32-bit integer.")
        with self._lock:
            self.connect()
            try:
                result = self._host.request(
                    "capture", self._index, timeout_ms, timeout=max(30, timeout_ms / 1000 + 15)
                )
                raw = self._result_path(result.get("raw_filename"))
                preview = self._result_path(result.get("preview_filename"))
                if raw is None and preview is None:
                    raise HostError("Capture returned no output files.")
                return CaptureResult(raw, preview, result.get("preview_format") if preview else None)
            except CameraError:
                self.disconnect()
                raise

    def _result_path(self, filename: str | None) -> Path | None:
        if not filename:
            return None
        if not isinstance(filename, str) or filename in {".", ".."} or any(
            character in filename for character in "/\\:"
        ):
            raise HostError("Capture returned an invalid filename.")
        path = self._output / filename
        if not path.is_file() or path.resolve().parent != self._output:
            raise HostError("Capture output is missing from the requested directory.")
        return path

    def disconnect(self) -> None:
        """Close the native process and release its camera connection."""
        with self._lock:
            self._index = None
            self._host.close()

    def __enter__(self) -> "Camera":
        self.connect()
        return self

    def __exit__(self, exc_type, exc_value, traceback) -> None:
        self.disconnect()
