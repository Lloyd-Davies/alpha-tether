import json
import subprocess
from pathlib import Path
from queue import Empty, Queue
from threading import Thread
from typing import Any


class CameraError(RuntimeError):
    """The native host reported a camera operation failure."""


class HostError(CameraError):
    """The native host failed to start or complete a protocol exchange."""


class Host:
    def __init__(self, executable: Path):
        self.executable = executable
        self.process: subprocess.Popen[str] | None = None
        self.responses: Queue[str | None] = Queue()

    @staticmethod
    def _read(stream, responses: Queue[str | None]) -> None:
        try:
            for line in stream:
                responses.put(line)
        finally:
            responses.put(None)

    def _start(self) -> None:
        self.close()
        try:
            process = subprocess.Popen(
                [str(self.executable)],
                cwd=self.executable.parent,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                encoding="utf-8",
                errors="replace",
            )
        except OSError as exc:
            raise HostError(f"Could not start camera host: {self.executable}") from exc
        self.process = process
        self.responses = Queue()
        Thread(target=self._read, args=(process.stdout, self.responses), daemon=True).start()

    def request(self, command: str, *args: object, timeout: float) -> dict[str, Any]:
        if self.process is None:
            self._start()
        try:
            self.process.stdin.write("\t".join((command, *(str(arg) for arg in args))) + "\n")
            self.process.stdin.flush()
            line = self.responses.get(timeout=timeout)
            if line is None:
                raise HostError("Camera host exited during " + command)
            response = json.loads(line)
            if not isinstance(response, dict) or not isinstance(response.get("ok"), bool):
                raise HostError("Invalid camera host response")
            if response.get("command") == "init" and not response["ok"]:
                raise HostError(response.get("error") or "Camera SDK initialization failed")
            if response.get("command") != command:
                raise HostError("Unexpected camera host response to " + command)
        except (Empty, OSError, ValueError, HostError) as exc:
            self.close(force=True)
            if isinstance(exc, HostError):
                raise
            if isinstance(exc, Empty):
                raise HostError("Camera host timed out during " + command) from exc
            raise HostError("Camera host communication failed during " + command) from exc
        if not response["ok"]:
            raise CameraError(response.get("error") or f"Camera host failed during {command}")
        return response

    def close(self, *, force: bool = False) -> None:
        process, self.process = self.process, None
        if process is None:
            return
        try:
            if not force and process.poll() is None:
                try:
                    process.stdin.write("quit\n")
                    process.stdin.flush()
                    process.wait(timeout=5)
                except (OSError, subprocess.TimeoutExpired):
                    pass
            if process.poll() is None:
                process.kill()
                process.wait()
        finally:
            process.stdin.close()
            process.stdout.close()
