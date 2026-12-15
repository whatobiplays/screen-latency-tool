import importlib.util
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch


SCRIPT_PATH = Path(__file__).with_name("capture_android_smoke_diagnostics.py")
SPEC = importlib.util.spec_from_file_location("capture_android_smoke_diagnostics", SCRIPT_PATH)
assert SPEC is not None and SPEC.loader is not None
DIAGNOSTICS = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(DIAGNOSTICS)


class CaptureAndroidSmokeDiagnosticsTest(unittest.TestCase):
    def setUp(self):
        self.temporary_directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary_directory.cleanup)
        self.root = Path(self.temporary_directory.name)
        self.runner_temp = self.root / "runner-temp"
        self.runner_temp.mkdir()
        self.results = self.root / "results"
        self.results.mkdir()
        (self.results / "TEST-GameActivitySmokeTest.xml").write_text(
            "<testsuite><testcase name='gameActivityInputChangesNativeVulkanStimulus'/></testsuite>\n",
            encoding="utf-8",
        )
        self.report = self.root / "report"
        self.report.mkdir()
        (self.report / "index.html").write_text("<html>smoke report</html>\n", encoding="utf-8")
        (self.runner_temp / "screen-latency-tool-emulator.log").write_text(
            "emulator boot complete\ntoken=runner-secret-value\n", encoding="utf-8"
        )

    def adb_process(self, arguments, **kwargs):
        self.assertIs(kwargs.get("stdin"), subprocess.DEVNULL)
        self.assertIs(kwargs.get("stdout"), subprocess.PIPE)
        self.assertIs(kwargs.get("stderr"), subprocess.STDOUT)
        self.assertEqual(arguments[:3], ["adb", "-s", "emulator-5554"])
        command = arguments[3:]
        if command == ["emu", "avd", "name"]:
            output = b"screen-latency-api36\nOK\n"
        elif command[:2] == ["shell", "getprop"]:
            values = {
                "ro.build.version.sdk": "36",
                "ro.build.version.release": "16",
                "ro.product.cpu.abi": "x86_64",
                "ro.product.cpu.abilist": "x86_64",
                "ro.product.manufacturer": "Google",
                "ro.product.model": "Android SDK built for x86_64",
                "ro.opengles.version": "196610",
                "ro.hardware.egl": "swiftshader",
                "ro.hardware.vulkan": "swiftshader",
                "ro.hardware.gralloc": "gbm",
                "debug.hwui.renderer": "skiagl",
            }
            output = values[command[2]].encode()
        elif command in (["shell", "wm", "size"], ["shell", "wm", "density"]):
            output = b"Physical size: 1080x2400\n" if command[-1] == "size" else b"Physical density: 420\n"
        elif command[:2] == ["shell", "dumpsys"]:
            output = b"GLES: SwiftShader\nVulkan renderer: SwiftShader Device\n"
        elif command[:2] == ["shell", "ps"]:
            output = (
                b"PID NAME\n101 io.screenlatency.tool.smoke\n"
                b"102 io.screenlatency.tool.smoke.test\n"
            )
        elif command[0] == "logcat":
            output = b"FATAL EXCEPTION: AndroidJUnitRunner\nAssertionError: expected black frame\ntoken=logcat-secret-value\n"
        else:
            self.fail(f"Unexpected emulator command: {command}")
        read_fd, write_fd = os.pipe()
        os.write(write_fd, output)
        os.close(write_fd)

        class FakeProcess:
            returncode = 0

            def __init__(self):
                self.stdout = os.fdopen(read_fd, "rb", buffering=0)

            def poll(self):
                return self.returncode

            def wait(self, timeout=None):
                return self.returncode

            def kill(self):
                self.returncode = -9

        return FakeProcess()

    def collect(self):
        with (
            patch.object(DIAGNOSTICS, "RESULTS_SOURCE", self.results),
            patch.object(DIAGNOSTICS, "REPORT_SOURCE", self.report),
            patch.object(DIAGNOSTICS.subprocess, "Popen", side_effect=self.adb_process),
        ):
            return DIAGNOSTICS.collect_diagnostics(self.runner_temp, "emulator-5554")

    def test_publishes_bounded_sanitized_runtime_and_test_evidence(self):
        output = self.collect()

        self.assertTrue((output / "connected-test-results/TEST-GameActivitySmokeTest.xml").is_file())
        self.assertTrue((output / "connected-test-report/index.html").is_file())
        self.assertTrue((output / "emulator-startup.log").is_file())
        self.assertTrue((output / "instrumentation-logcat.txt").is_file())
        self.assertTrue((output / "graphics-capabilities.txt").is_file())
        metadata = (output / "runtime-metadata.txt").read_text(encoding="utf-8")
        self.assertIn("selected_serial=emulator-5554", metadata)
        self.assertIn("ro.build.version.sdk=36", metadata)
        self.assertIn("ro.product.cpu.abi=x86_64", metadata)
        self.assertIn("ro.hardware.vulkan=swiftshader", metadata)
        logcat = (output / "instrumentation-logcat.txt").read_text(encoding="utf-8")
        self.assertIn("AssertionError: expected black frame", logcat)
        self.assertIn("token=[REDACTED]", logcat)
        self.assertNotIn("logcat-secret-value", logcat)
        startup = (output / "emulator-startup.log").read_text(encoding="utf-8")
        self.assertNotIn("runner-secret-value", startup)

    def test_failed_collection_does_not_publish_partial_directory(self):
        with (
            patch.object(DIAGNOSTICS, "RESULTS_SOURCE", self.results),
            patch.object(DIAGNOSTICS, "REPORT_SOURCE", self.report),
            patch.object(DIAGNOSTICS, "capture_runtime", side_effect=OSError("collection interrupted")),
        ):
            with self.assertRaises(OSError):
                DIAGNOSTICS.collect_diagnostics(self.runner_temp, "emulator-5554")

        self.assertFalse((self.runner_temp / "screen-latency-tool-diagnostics").exists())
        self.assertEqual(list(self.runner_temp.glob(".screen-latency-tool-diagnostics-*")), [])

    def test_interrupted_collection_does_not_publish_partial_directory(self):
        with (
            patch.object(DIAGNOSTICS, "RESULTS_SOURCE", self.results),
            patch.object(DIAGNOSTICS, "REPORT_SOURCE", self.report),
            patch.object(DIAGNOSTICS, "capture_runtime", side_effect=KeyboardInterrupt),
        ):
            with self.assertRaises(KeyboardInterrupt):
                DIAGNOSTICS.collect_diagnostics(self.runner_temp, "emulator-5554")

        self.assertFalse((self.runner_temp / "screen-latency-tool-diagnostics").exists())
        self.assertEqual(list(self.runner_temp.glob(".screen-latency-tool-diagnostics-*")), [])

    def test_sanitization_failure_does_not_publish_artifact(self):
        with patch.object(
            DIAGNOSTICS,
            "verify_sanitized_text",
            side_effect=DIAGNOSTICS.CollectionFailure("sanitization failed"),
        ):
            with self.assertRaises(DIAGNOSTICS.CollectionFailure):
                self.collect()

        self.assertFalse((self.runner_temp / "screen-latency-tool-diagnostics").exists())
        self.assertEqual(list(self.runner_temp.glob(".screen-latency-tool-diagnostics-*")), [])

    def test_adb_stream_capture_stays_within_output_limit(self):
        capture = DIAGNOSTICS.BoundedOutputCapture(256, "ADB output")
        for index in range(64):
            capture.append(bytes([index]) * 4096)

        retained = capture.finish()

        self.assertLessEqual(capture.retained_bytes, 256)
        self.assertLessEqual(len(retained), 256)
        self.assertIn(b"original bytes=262144", retained)
        self.assertTrue(retained.endswith(bytes([63]) * 90))

    def test_instrumentation_logcat_artifact_respects_exact_total_cap(self):
        prefix = b"selected_serial=emulator-5554\ncommand=ok\n"
        content = b"x" * (256 - len(prefix))

        artifact = DIAGNOSTICS.instrumentation_logcat_artifact(
            "emulator-5554", "ok", content, maximum=256
        )

        self.assertEqual(len(artifact), 256)
        self.assertTrue(artifact.startswith(prefix))

    def test_instrumentation_logcat_artifact_marks_content_over_total_cap(self):
        artifact = DIAGNOSTICS.instrumentation_logcat_artifact(
            "emulator-5554", "ok", b"start\n" + b"x" * 4096 + b"\nassertion-tail", maximum=256
        )

        self.assertLessEqual(len(artifact), 256)
        self.assertTrue(artifact.startswith(b"selected_serial=emulator-5554\ncommand=ok\n"))
        self.assertIn(b"instrumentation logcat bounded; original bytes=", artifact)
        self.assertTrue(artifact.endswith(b"assertion-tail"))

    def test_tree_discovery_limit_fails_closed_before_copying(self):
        source = self.root / "oversized-results"
        source.mkdir()
        for index in range(4):
            (source / f"result-{index}.xml").write_text("<testsuite />\n", encoding="utf-8")
        destination = self.root / "retained-results"

        with patch.object(DIAGNOSTICS, "MAX_TREE_DISCOVERY_ENTRIES", 3):
            with self.assertRaisesRegex(DIAGNOSTICS.CollectionFailure, "discovery limit"):
                DIAGNOSTICS.copy_selected_tree(
                    source,
                    destination,
                    category="connected_test_results",
                    total_limit=1024,
                    file_limit=16,
                )

        self.assertFalse(destination.exists())


if __name__ == "__main__":
    unittest.main()
