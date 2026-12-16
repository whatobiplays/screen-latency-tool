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
        (self.runner_temp / "screen-latency-tool-setup-transcript.txt").write_text(
            "setup_stage=completed\nsetting_value_class=confirmed\ntoken=setup-secret-value\n",
            encoding="utf-8",
        )
        self.results = self.root / "results"
        self.results.mkdir()
        (self.results / "TEST-GameActivitySmokeTest.xml").write_text(
            "<testsuite><testcase name='gameActivityInputChangesNativeVulkanStimulus'/></testsuite>\n",
            encoding="utf-8",
        )
        self.report = self.root / "report"
        self.report.mkdir()
        (self.report / "index.html").write_text("<html>smoke report</html>\n", encoding="utf-8")
        self.avd_name = "screen-latency-api36"
        self.device_inventory = ["emulator-5554\tdevice product:sdk_gphone64_x86_64 model:hosted"]
        self.command_history = []
        self.failed_commands = set()
        (self.runner_temp / "screen-latency-tool-emulator.log").write_text(
            "emulator boot complete\ntoken=runner-secret-value\n", encoding="utf-8"
        )

    def adb_process(self, arguments, **kwargs):
        self.assertIs(kwargs.get("stdin"), subprocess.DEVNULL)
        self.assertIs(kwargs.get("stdout"), subprocess.PIPE)
        self.assertIs(kwargs.get("stderr"), subprocess.STDOUT)
        self.command_history.append(arguments[1:])
        if arguments == ["adb", "devices", "-l"]:
            output = ("List of devices attached\n" + "\n".join(self.device_inventory) + "\n").encode()

            class InventoryProcess:
                returncode = 0

                def __init__(self):
                    read_fd, write_fd = os.pipe()
                    os.write(write_fd, output)
                    os.close(write_fd)
                    self.stdout = os.fdopen(read_fd, "rb", buffering=0)

                def poll(self):
                    return self.returncode

                def wait(self, timeout=None):
                    return self.returncode

                def kill(self):
                    self.returncode = -9

            return InventoryProcess()

        self.assertEqual(arguments[:3], ["adb", "-s", "emulator-5554"])
        command = arguments[3:]
        if command == ["emu", "avd", "name"]:
            output = f"{self.avd_name}\nOK\n".encode()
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
                "ro.boot.qemu.avd_name": self.avd_name,
                "ro.kernel.qemu": "1",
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
            def __init__(self):
                self.returncode = 1 if tuple(command) in self_parent.failed_commands else 0
                self.stdout = os.fdopen(read_fd, "rb", buffering=0)

            def poll(self):
                return self.returncode

            def wait(self, timeout=None):
                return self.returncode

            def kill(self):
                self.returncode = -9

        self_parent = self
        return FakeProcess()

    def collect(
        self,
        *,
        setup_outcome="success",
        instrumentation_outcome="success",
        results_source=None,
        report_source=None,
        serial="emulator-5554",
    ):
        with (
            patch.object(
                DIAGNOSTICS,
                "RESULTS_SOURCE",
                self.results if results_source is None else results_source,
            ),
            patch.object(
                DIAGNOSTICS,
                "REPORT_SOURCE",
                self.report if report_source is None else report_source,
            ),
            patch.object(DIAGNOSTICS.subprocess, "Popen", side_effect=self.adb_process),
        ):
            return DIAGNOSTICS.collect_diagnostics(
                self.runner_temp,
                serial,
                setup_outcome=setup_outcome,
                instrumentation_outcome=instrumentation_outcome,
            )

    @staticmethod
    def patch_growth_on_open(path, growth):
        original_open = Path.open
        readers = []

        class GrowingReader:
            def __init__(self, stream):
                self.stream = stream
                self.bytes_read = 0
                self.grown = False

            def __enter__(self):
                return self

            def __exit__(self, *args):
                return self.stream.__exit__(*args)

            def fileno(self):
                return self.stream.fileno()

            def read(self, size=-1):
                if not self.grown:
                    with original_open(path, "ab") as destination:
                        destination.write(growth)
                    self.grown = True
                contents = self.stream.read(size)
                self.bytes_read += len(contents)
                return contents

            def seek(self, *args):
                return self.stream.seek(*args)

            def tell(self):
                return self.stream.tell()

            def __getattr__(self, name):
                return getattr(self.stream, name)

        def open_with_growth(candidate, mode="r", *args, **kwargs):
            stream = original_open(candidate, mode, *args, **kwargs)
            if candidate == path and mode == "rb":
                reader = GrowingReader(stream)
                readers.append(reader)
                return reader
            return stream

        return patch.object(Path, "open", new=open_with_growth), readers

    def test_publishes_bounded_sanitized_runtime_and_test_evidence(self):
        output = self.collect()

        self.assertTrue((output / "connected-test-results/TEST-GameActivitySmokeTest.xml").is_file())
        self.assertTrue((output / "connected-test-report/index.html").is_file())
        self.assertTrue((output / "emulator-startup.log").is_file())
        self.assertTrue((output / "setup-transcript.txt").is_file())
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
        setup_transcript = (output / "setup-transcript.txt").read_text(encoding="utf-8")
        self.assertIn("setting_value_class=confirmed", setup_transcript)
        self.assertIn("token=[REDACTED]", setup_transcript)
        self.assertNotIn("setup-secret-value", setup_transcript)

    def test_failed_collection_does_not_publish_partial_directory(self):
        with (
            patch.object(DIAGNOSTICS, "RESULTS_SOURCE", self.results),
            patch.object(DIAGNOSTICS, "REPORT_SOURCE", self.report),
            patch.object(DIAGNOSTICS, "capture_runtime", side_effect=OSError("collection interrupted")),
            patch.object(DIAGNOSTICS.subprocess, "Popen", side_effect=self.adb_process),
        ):
            with self.assertRaises(OSError):
                DIAGNOSTICS.collect_diagnostics(
                    self.runner_temp,
                    "emulator-5554",
                    setup_outcome="success",
                    instrumentation_outcome="failure",
                )

        self.assertFalse((self.runner_temp / "screen-latency-tool-diagnostics").exists())
        self.assertEqual(list(self.runner_temp.glob(".screen-latency-tool-diagnostics-*")), [])

    def test_interrupted_collection_does_not_publish_partial_directory(self):
        with (
            patch.object(DIAGNOSTICS, "RESULTS_SOURCE", self.results),
            patch.object(DIAGNOSTICS, "REPORT_SOURCE", self.report),
            patch.object(DIAGNOSTICS, "capture_runtime", side_effect=KeyboardInterrupt),
            patch.object(DIAGNOSTICS.subprocess, "Popen", side_effect=self.adb_process),
        ):
            with self.assertRaises(KeyboardInterrupt):
                DIAGNOSTICS.collect_diagnostics(
                    self.runner_temp,
                    "emulator-5554",
                    setup_outcome="success",
                    instrumentation_outcome="failure",
                )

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

    def test_pre_instrumentation_setup_failure_publishes_without_test_reports(self):
        missing_results = self.root / "not-created-results"
        missing_report = self.root / "not-created-report"

        output = self.collect(
            setup_outcome="failure",
            instrumentation_outcome="skipped",
            results_source=missing_results,
            report_source=missing_report,
        )

        metadata = (output / "runtime-metadata.txt").read_text(encoding="utf-8")
        self.assertIn("diagnostic_mode=pre_instrumentation_setup_failure", metadata)
        self.assertIn("smoke_instrumentation_outcome=skipped", metadata)
        self.assertIn("connected_test_results_status=not_run", metadata)
        self.assertIn("connected_test_report_status=not_run", metadata)
        self.assertIn("instrumentation_logcat_status=not_run", metadata)
        self.assertIn("system_logcat_status=present (exit_0)", metadata)
        self.assertTrue((output / "emulator-startup.log").is_file())
        self.assertTrue((output / "emulator-system-logcat.txt").is_file())
        self.assertTrue((output / "graphics-capabilities.txt").is_file())
        self.assertFalse((output / "instrumentation-logcat.txt").exists())
        self.assertFalse((output / "connected-test-results").exists())
        self.assertFalse((output / "connected-test-report").exists())
        system_logcat = (output / "emulator-system-logcat.txt").read_text(encoding="utf-8")
        self.assertIn("token=[REDACTED]", system_logcat)
        self.assertNotIn("logcat-secret-value", system_logcat)
        startup = (output / "emulator-startup.log").read_text(encoding="utf-8")
        self.assertNotIn("runner-secret-value", startup)

    def test_skipped_setup_publishes_host_evidence_when_emulator_setup_never_started(self):
        (self.runner_temp / "screen-latency-tool-setup-transcript.txt").unlink()
        (self.runner_temp / "screen-latency-tool-emulator.log").unlink()

        output = self.collect(
            setup_outcome="skipped",
            instrumentation_outcome="skipped",
            results_source=self.root / "not-created-results",
            report_source=self.root / "not-created-report",
            serial="",
        )

        metadata = (output / "runtime-metadata.txt").read_text(encoding="utf-8")
        self.assertIn("diagnostic_mode=pre_instrumentation_setup_not_started", metadata)
        self.assertIn("setup_transcript_status=not_created_setup_not_started", metadata)
        self.assertIn("emulator_startup_log_status=unavailable (not_created_before_emulator_start)", metadata)
        self.assertIn("smoke_qualification_status=setup_not_started_instrumentation_not_run", metadata)
        self.assertIn("connected_test_results_status=not_run", metadata)
        self.assertIn("runtime_evidence_status=not_collected", metadata)
        self.assertFalse((output / "setup-transcript.txt").exists())
        self.assertFalse((output / "emulator-startup.log").exists())
        self.assertEqual(self.command_history, [])

    def test_skipped_setup_rejects_an_unexpected_transcript(self):
        with self.assertRaisesRegex(
            DIAGNOSTICS.CollectionFailure,
            "transcript exists although its step was skipped",
        ):
            self.collect(
                setup_outcome="skipped",
                instrumentation_outcome="skipped",
                serial="",
            )

        self.assertFalse((self.runner_temp / "screen-latency-tool-diagnostics").exists())
        self.assertEqual(list(self.runner_temp.glob(".screen-latency-tool-diagnostics-*")), [])

    def test_attempted_instrumentation_still_requires_xml_and_html_reports(self):
        with self.assertRaisesRegex(DIAGNOSTICS.CollectionFailure, "source is unavailable"):
            self.collect(
                setup_outcome="success",
                instrumentation_outcome="failure",
                results_source=self.root / "not-created-results",
                report_source=self.root / "not-created-report",
            )

        self.assertFalse((self.runner_temp / "screen-latency-tool-diagnostics").exists())
        self.assertEqual(list(self.runner_temp.glob(".screen-latency-tool-diagnostics-*")), [])

    def test_pre_instrumentation_diagnostics_reject_wrong_avd_identity(self):
        self.avd_name = "personal-api36-avd"

        output = self.collect(
            setup_outcome="failure",
            instrumentation_outcome="skipped",
            results_source=self.root / "not-created-results",
            report_source=self.root / "not-created-report",
        )

        metadata = (output / "runtime-metadata.txt").read_text(encoding="utf-8")
        self.assertIn("runtime_evidence_status=unavailable (avd_mismatch)", metadata)
        self.assertTrue((output / "setup-transcript.txt").is_file())
        self.assertTrue((output / "emulator-startup.log").is_file())
        target_commands = [args[2:] for args in self.command_history if len(args) >= 3 and args[:2] == ["-s", "emulator-5554"]]
        self.assertEqual(target_commands, [["emu", "avd", "name"]])

    def test_pre_instrumentation_additional_device_keeps_host_evidence_without_target_queries(self):
        self.device_inventory.append("physical-device-1\tunauthorized usb:1-1")

        output = self.collect(
            setup_outcome="failure",
            instrumentation_outcome="skipped",
            results_source=self.root / "not-created-results",
            report_source=self.root / "not-created-report",
        )

        metadata = (output / "runtime-metadata.txt").read_text(encoding="utf-8")
        self.assertIn("adb_device_inventory_status=unavailable (device_count_mismatch)", metadata)
        self.assertIn("runtime_evidence_status=not_collected", metadata)
        self.assertTrue((output / "setup-transcript.txt").is_file())
        self.assertTrue((output / "emulator-startup.log").is_file())
        self.assertEqual(self.command_history, [["devices", "-l"]])

    def test_setup_only_missing_serial_keeps_host_evidence_without_adb_queries(self):
        output = self.collect(
            setup_outcome="failure",
            instrumentation_outcome="skipped",
            results_source=self.root / "not-created-results",
            report_source=self.root / "not-created-report",
            serial="",
        )

        metadata = (output / "runtime-metadata.txt").read_text(encoding="utf-8")
        self.assertIn("adb_device_inventory_status=not_run (selected_serial_invalid)", metadata)
        self.assertTrue((output / "setup-transcript.txt").is_file())
        self.assertEqual(self.command_history, [])

    def test_setup_only_optional_runtime_failure_preserves_remaining_safe_evidence(self):
        self.failed_commands.add(("shell", "dumpsys", "SurfaceFlinger"))

        output = self.collect(
            setup_outcome="failure",
            instrumentation_outcome="skipped",
            results_source=self.root / "not-created-results",
            report_source=self.root / "not-created-report",
        )

        metadata = (output / "runtime-metadata.txt").read_text(encoding="utf-8")
        self.assertIn("graphics_capabilities_status=unavailable (command_failed)", metadata)
        self.assertIn("runtime_evidence_status=partial", metadata)
        self.assertIn("system_logcat_status=present (exit_0)", metadata)
        self.assertTrue((output / "setup-transcript.txt").is_file())
        self.assertTrue((output / "emulator-system-logcat.txt").is_file())
        self.assertFalse((output / "graphics-capabilities.txt").exists())

    def test_pre_instrumentation_sanitization_failure_does_not_publish_artifact(self):
        with patch.object(
            DIAGNOSTICS,
            "verify_sanitized_text",
            side_effect=DIAGNOSTICS.CollectionFailure("sanitization failed"),
        ):
            with self.assertRaises(DIAGNOSTICS.CollectionFailure):
                self.collect(
                    setup_outcome="failure",
                    instrumentation_outcome="skipped",
                    results_source=self.root / "not-created-results",
                    report_source=self.root / "not-created-report",
                )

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

    def test_setup_transcript_exact_cap_is_retained(self):
        transcript = self.runner_temp / "screen-latency-tool-setup-transcript.txt"
        with patch.object(DIAGNOSTICS, "MAX_SETUP_TRANSCRIPT_BYTES", 128):
            transcript.write_bytes(b"x" * 128)
            output = self.collect()
            retained = output / "setup-transcript.txt"
            self.assertEqual(len(retained.read_bytes()), 128)

    def test_setup_transcript_over_cap_is_rejected_without_publication(self):
        transcript = self.runner_temp / "screen-latency-tool-setup-transcript.txt"
        with patch.object(DIAGNOSTICS, "MAX_SETUP_TRANSCRIPT_BYTES", 128):
            transcript.write_bytes(b"x" * 129)
            with self.assertRaisesRegex(DIAGNOSTICS.CollectionFailure, "exceeds its byte cap"):
                self.collect()
            self.assertFalse((self.runner_temp / "screen-latency-tool-diagnostics").exists())

    def test_setup_transcript_growth_after_size_observation_fails_closed(self):
        transcript = self.runner_temp / "screen-latency-tool-setup-transcript.txt"
        transcript.write_bytes(b"x" * 32)
        open_patch, readers = self.patch_growth_on_open(transcript, b"g" * 40)

        with patch.object(DIAGNOSTICS, "MAX_SETUP_TRANSCRIPT_BYTES", 64), open_patch:
            with self.assertRaisesRegex(DIAGNOSTICS.CollectionFailure, "exceeds its byte cap"):
                self.collect()

        self.assertLessEqual(readers[0].bytes_read, 65)
        self.assertFalse((self.runner_temp / "screen-latency-tool-diagnostics").exists())
        self.assertEqual(list(self.runner_temp.glob(".screen-latency-tool-diagnostics-*")), [])

    def test_empty_setup_transcript_growth_after_open_fails_closed(self):
        transcript = self.runner_temp / "screen-latency-tool-setup-transcript.txt"
        transcript.write_bytes(b"")
        open_patch, readers = self.patch_growth_on_open(transcript, b"g" * 80)

        with patch.object(DIAGNOSTICS, "MAX_SETUP_TRANSCRIPT_BYTES", 64), open_patch:
            with self.assertRaisesRegex(DIAGNOSTICS.CollectionFailure, "exceeds its byte cap"):
                self.collect()

        self.assertLessEqual(readers[0].bytes_read, 65)
        self.assertFalse((self.runner_temp / "screen-latency-tool-diagnostics").exists())

    def test_growing_startup_log_is_retained_within_read_and_output_budgets(self):
        startup = self.runner_temp / "screen-latency-tool-emulator.log"
        startup.write_bytes(b"initial-start\n")
        open_patch, readers = self.patch_growth_on_open(startup, b"startup-tail\n" + b"g" * 80)

        with patch.object(DIAGNOSTICS, "MAX_STARTUP_LOG_BYTES", 64), open_patch:
            output = self.collect()
        retained = (output / "emulator-startup.log").read_bytes()

        self.assertLessEqual(len(retained), 64)
        self.assertIn(b"emulator startup log bounded; original bytes=", retained)
        self.assertTrue(retained.endswith(b"g" * 5))
        self.assertLessEqual(readers[0].bytes_read, 129)


if __name__ == "__main__":
    unittest.main()
