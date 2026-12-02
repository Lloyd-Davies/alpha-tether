import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from alpha_tether import Camera, CameraError, CaptureResult, HostError, discover
from alpha_tether._host import Host


FAKE_HOST = """
import json
import sys
from pathlib import Path

cameras = [
    dict(sdk_index=index, serial=serial, model="Synthetic", interface="USB")
    for index, serial in enumerate(("demo-a", "demo-b"))
]
for line in sys.stdin:
    command, *args = line.rstrip("\\r\\n").split("\\t")
    with Path("requests.log").open("a", encoding="utf-8") as log:
        log.write(line)
    result = dict(ok=True, command=command)
    if command == "quit":
        break
    if command == "enumerate":
        inventory = Path("inventory.json")
        result.update(cameras=json.loads(inventory.read_text()) if inventory.exists() else cameras)
    if command == "connect":
        index, output = int(args[0]), Path(args[1])
        result.update(ready=not Path("not_ready").exists())
    if command == "capture":
        if args[1] == "1":
            print("invalid response", flush=True)
            continue
        if args[1] == "2":
            continue
        if args[1] == "4":
            sys.exit(0)
        if args[1] == "5":
            result["command"] = "enumerate"
        elif args[1] == "6":
            result.update(raw_filename="missing.ARW")
        elif args[1] == "7":
            result.update(raw_filename="../outside.ARW")
        elif args[1] == "8":
            result.update()
        elif args[1] in ("9", "10"):
            (output / "preview.jpg").write_bytes(b"preview path fixture")
            result.update(preview_filename="preview.jpg", preview_format="jpeg")
            if args[1] == "10":
                (output / "capture.ARW").write_bytes(b"raw path fixture")
                result.update(raw_filename="capture.ARW")
        elif args[1] == "3":
            result.update(ok=False, error="Camera unavailable")
        else:
            filename = cameras[index]["serial"] + ".ARW"
            (output / filename).write_bytes(b"synthetic")
            result.update(raw_filename=filename)
    print(json.dumps(result), flush=True)
"""


class CameraTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.host = self.root / "fake_host.py"
        self.host.write_text(FAKE_HOST, encoding="utf-8")

        def launch(command, **kwargs):
            return subprocess_runner([sys.executable, "-u", *command], **kwargs)

        subprocess_runner = subprocess.Popen
        patcher = patch("alpha_tether._host.subprocess.Popen", side_effect=launch)
        self.launcher = patcher.start()
        self.addCleanup(patcher.stop)

    def test_discover_and_capture_with_isolated_camera_sessions(self):
        devices = discover(self.host)
        self.assertEqual([item.serial for item in devices], ["demo-a", "demo-b"])
        first_dir = self.root / "first output"
        second_dir = self.root / "second output"
        with Camera(self.host, devices[0].serial, first_dir) as first:
            with Camera(self.host, devices[1].serial, second_dir) as second:
                self.assertEqual(first.capture().raw_path, first_dir / "demo-a.ARW")
                self.assertEqual(second.capture().raw_path, second_dir / "demo-b.ARW")
                self.assertIsNone(first.capture().preview_path)

    def test_reconnect_after_protocol_and_camera_errors(self):
        with Camera(self.host, "demo-a", self.root / "capture") as camera:
            with self.assertRaises(HostError):
                camera.capture(timeout_ms=1)
            with self.assertRaisesRegex(CameraError, "Camera unavailable"):
                camera.capture(timeout_ms=3)
            self.assertTrue(camera.capture().raw_path.is_file())

    def test_host_timeout_discards_process(self):
        host = Host(self.host)
        self.addCleanup(host.close)
        with self.assertRaisesRegex(HostError, "timed out"):
            host.request("capture", 0, 2, timeout=0.1)
        self.assertIsNone(host.process)
        self.assertEqual(len(host.request("enumerate", timeout=5)["cameras"]), 2)


    def requests(self):
        log = self.root / "requests.log"
        return [line.split("\t") for line in log.read_text().splitlines()] if log.exists() else []

    def test_discover_without_cameras(self):
        (self.root / "inventory.json").write_text("[]")
        self.assertEqual(discover(self.host), [])
        self.assertEqual(self.requests(), [["enumerate"], ["quit"]])

    def test_connect_requires_a_unique_serial(self):
        inventory = self.root / "inventory.json"
        inventory.write_text('[{"serial":"demo-a"},{"serial":"demo-a"}]')
        for serial in ("absent", "demo-a"):
            with self.subTest(serial=serial):
                camera = Camera(self.host, serial, self.root / "capture")
                self.addCleanup(camera.disconnect)
                with self.assertRaisesRegex(CameraError, "missing or ambiguous"):
                    camera.connect()
        self.assertEqual(self.requests(), [["enumerate"], ["quit"]] * 2)

    def test_connect_rejects_an_invalid_index(self):
        (self.root / "inventory.json").write_text('[{"serial":"demo-a","sdk_index":8}]')
        camera = Camera(self.host, "demo-a", self.root / "capture")
        self.addCleanup(camera.disconnect)
        with self.assertRaisesRegex(HostError, "unsupported camera index"):
            camera.connect()
        self.assertEqual(self.requests(), [["enumerate"], ["quit"]])

    def test_rejected_connection_releases_host(self):
        (self.root / "not_ready").touch()
        camera = Camera(self.host, "demo-a", self.root / "capture")
        self.addCleanup(camera.disconnect)
        with self.assertRaisesRegex(CameraError, "ready connection"):
            camera.connect()
        self.assertEqual([entry[0] for entry in self.requests()], ["enumerate", "connect", "quit"])

    def test_invalid_inputs_do_not_launch_a_host(self):
        with self.assertRaises(ValueError):
            Camera(self.host, "", self.root)
        with self.assertRaises(ValueError):
            Camera(self.host, "demo-a", self.root / "bad\tpath")
        camera = Camera(self.host, "demo-a", self.root)
        for timeout in (0, -1, True, 1.5, "1", 2**31):
            with self.subTest(timeout=timeout), self.assertRaises(ValueError):
                camera.capture(timeout_ms=timeout)
        self.launcher.assert_not_called()

    def test_context_releases_host_on_caller_error(self):
        camera = Camera(self.host, "demo-a", self.root / "capture")
        self.addCleanup(camera.disconnect)
        with self.assertRaisesRegex(RuntimeError, "caller failure"):
            with camera:
                camera.connect()
                raise RuntimeError("caller failure")
        camera.disconnect()
        self.assertEqual([entry[0] for entry in self.requests()], ["enumerate", "connect", "quit"])

    def test_launch_failure_is_reported(self):
        self.launcher.side_effect = FileNotFoundError("missing host")
        with self.assertRaisesRegex(HostError, "Could not start camera host"):
            discover(self.host)

    def test_lost_host_does_not_retry_capture_until_next_explicit_call(self):
        camera = Camera(self.host, "demo-a", self.root / "capture")
        self.addCleanup(camera.disconnect)
        with self.assertRaisesRegex(HostError, "exited during capture"):
            camera.capture(timeout_ms=4)
        self.assertEqual([entry[0] for entry in self.requests()], ["enumerate", "connect", "capture"])

        (self.root / "inventory.json").write_text(
            '[{"serial":"demo-a","sdk_index":1},{"serial":"demo-b","sdk_index":0}]'
        )
        self.assertTrue(camera.capture().raw_path.is_file())
        requests = self.requests()
        self.assertEqual([entry[0] for entry in requests], ["enumerate", "connect", "capture"] * 2)
        self.assertEqual([entry[1] for entry in requests if entry[0] == "capture"], ["0", "1"])

    def test_mismatched_reply_is_rejected(self):
        with Camera(self.host, "demo-a", self.root / "capture") as camera:
            with self.assertRaisesRegex(HostError, "Unexpected camera host response"):
                camera.capture(timeout_ms=5)

    def test_invalid_capture_outputs_are_rejected(self):
        camera = Camera(self.host, "demo-a", self.root / "capture")
        self.addCleanup(camera.disconnect)
        for timeout, message in (
            (6, "missing from the requested directory"),
            (7, "invalid filename"),
            (8, "no output files"),
        ):
            with self.subTest(timeout=timeout), self.assertRaisesRegex(HostError, message):
                camera.capture(timeout_ms=timeout)

    def test_preview_only_and_combined_capture_results(self):
        output = self.root / "capture"
        with Camera(self.host, "demo-a", output) as camera:
            self.assertEqual(
                camera.capture(timeout_ms=9), CaptureResult(None, output / "preview.jpg", "jpeg")
            )
            self.assertEqual(
                camera.capture(timeout_ms=10),
                CaptureResult(output / "capture.ARW", output / "preview.jpg", "jpeg"),
            )


if __name__ == "__main__":
    unittest.main()
