import json
import os
import shutil
import subprocess
import tempfile
import textwrap
import time
import unittest
from pathlib import Path
from unittest.mock import patch


SCRIPT = Path(__file__).with_name("prepare_smoke_immersive_confirmation.sh")
WORKFLOW = SCRIPT.parents[1] / "workflows" / "validate.yml"


class PrepareSmokeImmersiveConfirmationTest(unittest.TestCase):
    def test_keyguard_dismissal_uses_the_verified_smoke_serial(self):
        workflow = WORKFLOW.read_text(encoding="utf-8")
        boot_start = workflow.index("      - name: Boot the API 36 emulator")
        confirmation_start = workflow.index(
            "      - name: Confirm immersive mode on the verified smoke AVD",
            boot_start,
        )
        smoke_start = workflow.index(
            "      - name: Run the bounded GameActivity and Vulkan integration smoke",
            confirmation_start,
        )
        boot_step = workflow[boot_start:confirmation_start]
        confirmation_step = workflow[confirmation_start:smoke_start]
        dismissal = 'timeout 30 adb -s "${ANDROID_SERIAL}" shell wm dismiss-keyguard'

        self.assertEqual(workflow.count(dismissal), 1)
        self.assertNotIn("adb shell wm dismiss-keyguard", workflow)
        self.assertNotIn(dismissal, boot_step)
        self.assertIn('if [ "${avd_name}" = "screen-latency-api36" ]; then', boot_step)
        self.assertIn('if [ "${#matching_serials[@]}" -ne 1 ]; then', boot_step)
        self.assertIn("Expected exactly one ready screen-latency-api36 emulator", boot_step)
        self.assertIn(
            'echo "serial=${matching_serials[0]}" >> "${GITHUB_OUTPUT}"',
            boot_step,
        )
        selection_start = boot_step.index("mapfile -t matching_serials")
        ready_device_check = boot_step.index(
            'if [[ "${candidate}" =~ ^emulator-[0-9]+$ && "${state}" == "device" ]]; then',
        )
        serial_scoped_avd_query = boot_step.index(
            'avd_name="$(timeout 10 adb -s "${candidate}" emu avd name',
        )
        matching_avd_check = boot_step.index(
            'if [ "${avd_name}" = "screen-latency-api36" ]; then',
        )
        unique_avd_guard = boot_step.index('if [ "${#matching_serials[@]}" -ne 1 ]; then')
        serial_output = boot_step.index(
            'echo "serial=${matching_serials[0]}" >> "${GITHUB_OUTPUT}"',
        )
        self.assertLess(selection_start, ready_device_check)
        self.assertLess(ready_device_check, serial_scoped_avd_query)
        self.assertLess(serial_scoped_avd_query, matching_avd_check)
        self.assertLess(matching_avd_check, unique_avd_guard)
        self.assertLess(unique_avd_guard, serial_output)
        self.assertIn(
            "ANDROID_SERIAL: ${{ steps.boot-emulator.outputs.serial }}",
            confirmation_step,
        )
        self.assertLess(
            confirmation_step.index("bash .github/scripts/prepare_smoke_immersive_confirmation.sh"),
            confirmation_step.index(dismissal),
        )
        self.assertIn("id: confirm-immersive", confirmation_step)
        self.assertIn(
            "API 36 emulator keyguard dismissal failed with exit code",
            confirmation_step,
        )
        self.assertIn(
            'tail -n 120 "${RUNNER_TEMP}/screen-latency-tool-emulator.log" || true',
            confirmation_step,
        )

    def run_setup(
        self,
        boot_ids,
        *,
        current_users=("0", "0"),
        initial_setting="null",
        setting_after_write="confirmed",
        unset_setting_after_reboot=False,
        device_inventory=("emulator-5554\tdevice",),
        avd_name="screen-latency-api36-arm64",
        boot_state_failures=0,
        boot_property_failures=0,
        boot_completed_values=("1",),
        boot_state_delay_seconds=0,
        boot_property_delay_seconds=0,
        boot_wait_test_timeout_seconds=None,
        command_delay_category=None,
        command_delay_seconds=0,
        command_timeout_test_seconds=None,
        boot_property_failure_value=None,
        force_late_boot_property=False,
        boot_poll_interval_test_seconds=None,
        boot_poll_attempt_test_limit=None,
        expire_before_boot_property_test=False,
        expire_before_boot_property_test_value=None,
        expire_flag_without_test_mode=None,
        capture_sleep_requests=False,
    ):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        adb = root / "adb"
        adb.write_text(
            textwrap.dedent(
                """\
                #!/usr/bin/env python3
                import json
                import os
                import sys
                import time
                from pathlib import Path

                args = sys.argv[1:]
                Path(os.environ["FAKE_ADB_COMMANDS"]).open("a", encoding="utf-8").write(json.dumps(args) + "\\n")
                state_path = Path(os.environ["FAKE_ADB_STATE"])
                state = json.loads(state_path.read_text(encoding="utf-8"))
                exit_status = 0
                if args == ["version"]:
                    category = "version"
                elif args == ["devices"]:
                    category = "inventory"
                elif args[:2] == ["-s", "emulator-5554"]:
                    command = args[2:]
                    if command == ["reboot"]:
                        category = "reboot"
                    elif command == ["emu", "avd", "name"]:
                        category = "avd_name"
                    elif (
                        command[:3] == ["shell", "settings", "--user"]
                        and len(command) == 8
                        and command[3].isdigit()
                        and command[4:] == ["put", "secure", "immersive_mode_confirmations", "confirmed"]
                    ):
                        category = "setting_write"
                    else:
                        category = "targeted"
                else:
                    category = "other"
                if category == os.environ["FAKE_ADB_DELAY_CATEGORY"]:
                    time.sleep(float(os.environ["FAKE_ADB_DELAY_SECONDS"]))
                if args == ["version"]:
                    print("Android Debug Bridge version 1.0.41\\nVersion 36.0.0-13206524")
                elif args == ["devices"]:
                    print("List of devices attached")
                    for entry in os.environ["FAKE_DEVICE_INVENTORY"].split("|"):
                        print(entry)
                elif args[:2] == ["-s", "emulator-5554"]:
                    command = args[2:]
                    if command == ["get-state"]:
                        state["boot_state_reads"] += 1
                        if state["boot_state_reads"] <= int(os.environ["FAKE_BOOT_STATE_FAILURES"]):
                            exit_status = 1
                        else:
                            time.sleep(float(os.environ["FAKE_BOOT_STATE_DELAY_SECONDS"]))
                            print("device")
                    elif command == ["emu", "avd", "name"]:
                        print(os.environ["FAKE_AVD_NAME"] + "\\nOK")
                    elif command[:1] == ["shell"]:
                        shell = command[1:]
                        if shell == ["am", "get-current-user"]:
                            users = os.environ["FAKE_CURRENT_USERS"].split(",")
                            index = state["user_reads"]
                            print(users[min(index, len(users) - 1)])
                            state["user_reads"] = index + 1
                        elif shell == ["getprop", "ro.boot.qemu.avd_name"]:
                            print(os.environ["FAKE_AVD_NAME"])
                        elif shell == ["getprop", "ro.kernel.qemu"]:
                            print("1")
                        elif shell == ["getprop", "ro.build.version.sdk"]:
                            print("36")
                        elif shell == ["getprop", "ro.product.cpu.abi"]:
                            print("arm64-v8a")
                        elif shell == ["getprop", "ro.build.fingerprint"]:
                            print("google/sdk_gphone64_arm64/emu64a:16/TEST.1/123:user/release-keys")
                        elif shell == ["getprop", "sys.boot_completed"]:
                            state["boot_property_reads"] += 1
                            if state["boot_property_reads"] <= int(os.environ["FAKE_BOOT_PROPERTY_FAILURES"]):
                                exit_status = 1
                            failure_value = os.environ["FAKE_BOOT_PROPERTY_FAILURE_VALUE"]
                            if failure_value:
                                print(failure_value)
                            else:
                                time.sleep(float(os.environ["FAKE_BOOT_PROPERTY_DELAY_SECONDS"]))
                                values = os.environ["FAKE_BOOT_COMPLETED_VALUES"].split(",")
                                index = state["boot_property_reads"] - 1
                                print(values[min(index, len(values) - 1)])
                        elif (
                            shell[:2] == ["settings", "--user"]
                            and len(shell) == 6
                            and shell[2].isdigit()
                            and shell[3:] == ["get", "secure", "immersive_mode_confirmations"]
                        ):
                            user_settings = state.setdefault("settings_by_user", {})
                            print(user_settings.get(shell[2], os.environ["FAKE_INITIAL_SETTING"]))
                        elif (
                            shell[:2] == ["settings", "--user"]
                            and len(shell) == 7
                            and shell[2].isdigit()
                            and shell[3:] == ["put", "secure", "immersive_mode_confirmations", "confirmed"]
                        ):
                            user_settings = state.setdefault("settings_by_user", {})
                            user_settings[shell[2]] = os.environ["FAKE_SETTING_AFTER_WRITE"]
                        elif shell == ["cat", "/proc/sys/kernel/random/boot_id"]:
                            index = state["boot_reads"]
                            values = os.environ["FAKE_BOOT_IDS"].split(",")
                            print(values[min(index, len(values) - 1)])
                            state["boot_reads"] = index + 1
                        else:
                            raise SystemExit("unexpected shell command: " + repr(shell))
                    elif command == ["reboot"]:
                        if os.environ["FAKE_UNSET_SETTING_AFTER_REBOOT"] == "true":
                            state.setdefault("settings_by_user", {}).clear()
                    else:
                        raise SystemExit("unexpected adb command: " + repr(command))
                else:
                    raise SystemExit("unexpected adb command: " + repr(args))
                state_path.write_text(json.dumps(state), encoding="utf-8")
                raise SystemExit(exit_status)
                """
            ),
            encoding="utf-8",
        )
        adb.chmod(0o755)
        transcript = root / "screen-latency-tool-setup-transcript.txt"
        commands = root / "adb-commands.jsonl"
        state = root / "adb-state.json"
        state.write_text(
            json.dumps(
                {
                    "boot_reads": 0,
                    "boot_state_reads": 0,
                    "boot_property_reads": 0,
                    "user_reads": 0,
                    "settings_by_user": {},
                }
            ),
            encoding="utf-8",
        )
        environment = os.environ.copy()
        # Keep each child process limited to the test controls selected by this case.
        for name in tuple(environment):
            if name.startswith("SMOKE_SETUP_TEST_"):
                environment.pop(name)
        environment.update(
            {
                "ANDROID_SERIAL": "emulator-5554",
                "RUNNER_TEMP": str(root),
                "SMOKE_SETUP_TRANSCRIPT_PATH": str(transcript),
                "FAKE_ADB_STATE": str(state),
                "FAKE_ADB_COMMANDS": str(commands),
                "FAKE_BOOT_IDS": ",".join(boot_ids),
                "FAKE_CURRENT_USERS": ",".join(current_users),
                "FAKE_SETTING_AFTER_WRITE": setting_after_write,
                "FAKE_INITIAL_SETTING": initial_setting,
                "FAKE_UNSET_SETTING_AFTER_REBOOT": str(unset_setting_after_reboot).lower(),
                "FAKE_DEVICE_INVENTORY": "|".join(device_inventory),
                "FAKE_AVD_NAME": avd_name,
                "FAKE_BOOT_STATE_FAILURES": str(boot_state_failures),
                "FAKE_BOOT_PROPERTY_FAILURES": str(boot_property_failures),
                "FAKE_BOOT_COMPLETED_VALUES": ",".join(boot_completed_values),
                "FAKE_BOOT_STATE_DELAY_SECONDS": str(boot_state_delay_seconds),
                "FAKE_BOOT_PROPERTY_DELAY_SECONDS": str(boot_property_delay_seconds),
                "FAKE_ADB_DELAY_CATEGORY": command_delay_category or "none",
                "FAKE_ADB_DELAY_SECONDS": str(command_delay_seconds),
                "FAKE_BOOT_PROPERTY_FAILURE_VALUE": boot_property_failure_value or "",
                "PATH": str(root) + os.pathsep + environment["PATH"],
            }
        )
        if boot_wait_test_timeout_seconds is not None:
            environment["SMOKE_SETUP_TEST_MODE"] = "1"
            environment["SMOKE_SETUP_TEST_TIMEOUT_SECONDS"] = str(boot_wait_test_timeout_seconds)
        if command_timeout_test_seconds is not None:
            environment["SMOKE_SETUP_TEST_MODE"] = "1"
            environment["SMOKE_SETUP_TEST_COMMAND_TIMEOUT_SECONDS"] = str(command_timeout_test_seconds)
        if force_late_boot_property:
            environment["SMOKE_SETUP_TEST_MODE"] = "1"
            environment["SMOKE_SETUP_TEST_FORCE_LATE_BOOT_PROPERTY"] = "1"
        if boot_poll_interval_test_seconds is not None:
            environment["SMOKE_SETUP_TEST_MODE"] = "1"
            environment["SMOKE_SETUP_TEST_POLL_INTERVAL_SECONDS"] = str(boot_poll_interval_test_seconds)
        if boot_poll_attempt_test_limit is not None:
            environment["SMOKE_SETUP_TEST_MODE"] = "1"
            environment["SMOKE_SETUP_TEST_POLL_ATTEMPT_LIMIT"] = str(boot_poll_attempt_test_limit)
        if expire_before_boot_property_test:
            environment["SMOKE_SETUP_TEST_MODE"] = "1"
            environment["SMOKE_SETUP_TEST_EXPIRE_BEFORE_BOOT_PROPERTY"] = "1"
        if expire_before_boot_property_test_value is not None:
            environment["SMOKE_SETUP_TEST_MODE"] = "1"
            environment["SMOKE_SETUP_TEST_EXPIRE_BEFORE_BOOT_PROPERTY"] = str(
                expire_before_boot_property_test_value
            )
        if expire_flag_without_test_mode is not None:
            environment["SMOKE_SETUP_TEST_EXPIRE_BEFORE_BOOT_PROPERTY"] = str(expire_flag_without_test_mode)
        if capture_sleep_requests:
            sleep_request_log = root / "sleep-requests.txt"
            real_sleep = shutil.which("sleep")
            if real_sleep is None:
                raise AssertionError("A real sleep executable is required for the bounded polling test")
            sleep_wrapper = root / "sleep"
            sleep_wrapper.write_text(
                textwrap.dedent(
                    """\
                    #!/usr/bin/env python3
                    import os
                    import sys
                    import time
                    from pathlib import Path

                    with Path(os.environ["FAKE_SLEEP_REQUESTS"]).open("a", encoding="utf-8") as output:
                        output.write(f"{time.monotonic_ns()} {sys.argv[1]}\\n")
                    os.execv(os.environ["FAKE_REAL_SLEEP"], [os.environ["FAKE_REAL_SLEEP"], *sys.argv[1:]])
                    """
                ),
                encoding="utf-8",
            )
            sleep_wrapper.chmod(0o755)
            environment["FAKE_REAL_SLEEP"] = real_sleep
            environment["FAKE_SLEEP_REQUESTS"] = str(sleep_request_log)
            self.sleep_request_log = sleep_request_log
        result = subprocess.run(
            ["bash", str(SCRIPT)],
            cwd=SCRIPT.parents[2],
            env=environment,
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )
        transcript_text = transcript.read_text(encoding="utf-8") if transcript.exists() else ""
        command_log = (
            [json.loads(line) for line in commands.read_text(encoding="utf-8").splitlines()]
            if commands.exists()
            else []
        )
        return result, transcript_text, command_log

    def test_inherited_harness_controls_do_not_change_explicit_case(self):
        inherited_controls = {
            "SMOKE_SETUP_TEST_MODE": "1",
            "SMOKE_SETUP_TEST_TIMEOUT_SECONDS": "not-an-integer",
            "SMOKE_SETUP_TEST_COMMAND_TIMEOUT_SECONDS": "not-an-integer",
            "SMOKE_SETUP_TEST_FORCE_LATE_BOOT_PROPERTY": "not-a-boolean",
            "SMOKE_SETUP_TEST_POLL_INTERVAL_SECONDS": "not-a-number",
            "SMOKE_SETUP_TEST_POLL_ATTEMPT_LIMIT": "not-an-integer",
            "SMOKE_SETUP_TEST_EXPIRE_BEFORE_BOOT_PROPERTY": "not-a-boolean",
        }
        with patch.dict(os.environ, inherited_controls):
            result, transcript, commands = self.run_setup(
                ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
                boot_wait_test_timeout_seconds=30,
            )

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("boot_wait_timeout_seconds=30", transcript)
        self.assertIn("setting_after_reboot_value_class=confirmed", transcript)
        self.assertTrue(any(command[-1:] == ["reboot"] for command in commands))

    def test_setup_records_same_user_setting_stages_and_monotonic_command_statuses(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"]
        )

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("setting_before_write_value_class=unset", transcript)
        self.assertIn("setting_after_write_value_class=confirmed", transcript)
        self.assertIn("setting_before_reboot_value_class=confirmed", transcript)
        self.assertIn("setting_after_reboot_value_class=confirmed", transcript)
        self.assertIn("current_user_before_reboot_current_user_id=0", transcript)
        self.assertIn("current_user_after_reboot_current_user_id=0", transcript)
        self.assertIn("current_user_unchanged=true", transcript)
        self.assertIn("setting_write_command_status=0", transcript)
        self.assertIn("boot_wait_status=completed", transcript)
        self.assertIn("boot_wait_timeout_seconds=120", transcript)
        self.assertIn("setup_exit_status=0", transcript)
        self.assertLessEqual(
            int(self.record_value(transcript, "boot_wait_finished_monotonic_ns")),
            int(self.record_value(transcript, "boot_wait_deadline_monotonic_ns")),
        )
        self.assertIn("before_reboot_build_fingerprint=google/sdk_gphone64_arm64/emu64a:16/TEST.1/123:user/release-keys", transcript)
        self.assertIn("adb_version=Android Debug Bridge version 1.0.41", transcript)
        self.assertIn("adb_platform_tools_version=36.0.0-13206524", transcript)

        for label in ("setting_before_write", "setting_after_write", "setting_before_reboot", "setting_after_reboot"):
            started = int(self.record_value(transcript, f"{label}_started_monotonic_ns"))
            finished = int(self.record_value(transcript, f"{label}_finished_monotonic_ns"))
            self.assertLessEqual(started, finished)

        self.assertEqual(sum(command[-1:] == ["reboot"] for command in commands), 1)
        self.assertEqual(
            sum("put" in command and "immersive_mode_confirmations" in command for command in commands),
            1,
        )

    def test_unset_current_user_stops_before_settings_write_or_reboot(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            current_users=("",),
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("current_user_before_reboot_current_user_id=invalid", transcript)
        self.assertIn("setup_failure_reason=current_user_invalid", transcript)
        self.assertNotIn("current_user_after_reboot_current_user_id=", transcript)
        targeted_commands = [command for command in commands if command[:1] == ["-s"]]
        self.assertTrue(targeted_commands)
        self.assertTrue(all(command[:2] == ["-s", "emulator-5554"] for command in targeted_commands))
        self.assertEqual(
            sum(command[-2:] == ["am", "get-current-user"] for command in targeted_commands),
            1,
        )
        self.assertFalse(any("settings" in command for command in commands))
        self.assertFalse(any(command[-1:] == ["reboot"] for command in commands))

    def test_setting_unset_after_reboot_fails_closed(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            initial_setting="null",
            setting_after_write="confirmed",
            unset_setting_after_reboot=True,
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("setting_write_command_status=0", transcript)
        self.assertIn("setting_after_write_value_class=confirmed", transcript)
        self.assertIn("setting_before_reboot_value_class=confirmed", transcript)
        self.assertIn("boot_id_after=22222222-2222-4222-8222-222222222222", transcript)
        self.assertIn("setting_after_reboot_value_class=unset", transcript)
        self.assertIn("setup_failure_reason=setting_after_reboot_unconfirmed", transcript)
        self.assertIn("setup_exit_status=1", transcript)
        self.assertEqual(sum(command[-1:] == ["reboot"] for command in commands), 1)

    def test_stable_nonzero_current_user_targets_its_own_confirmation_setting(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            current_users=("10", "10"),
        )

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("current_user_before_reboot_current_user_id=10", transcript)
        self.assertIn("current_user_after_reboot_current_user_id=10", transcript)
        setting_commands = [
            command
            for command in commands
            if "settings" in command and "immersive_mode_confirmations" in command
        ]
        self.assertGreaterEqual(len(setting_commands), 3)
        self.assertEqual(
            {command[command.index("--user") + 1] for command in setting_commands},
            {"10"},
        )

    def test_boot_poll_sleep_is_capped_to_remaining_monotonic_deadline(self):
        result, transcript, _ = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            boot_wait_test_timeout_seconds=1,
            boot_completed_values=("0",),
            capture_sleep_requests=True,
        )

        self.assertNotEqual(result.returncode, 0)
        sleep_started_ns, requested_sleep_seconds = self.sleep_request_log.read_text(encoding="utf-8").split()
        self.assertGreater(int(sleep_started_ns), 0)
        self.assertLess(float(requested_sleep_seconds), 1.0)
        property_fields = dict(
            field.split("=", 1)
            for field in self.record_value(transcript, "boot_poll_001_sys_boot_completed").split(";")
        )
        deadline_ns = int(self.record_value(transcript, "boot_wait_deadline_monotonic_ns"))
        remaining_after_property = (deadline_ns - int(property_fields["finish_ns"])) / 1_000_000_000
        self.assertGreater(remaining_after_property, 0.0)
        self.assertLessEqual(float(requested_sleep_seconds), remaining_after_property)

    def test_boot_expiry_flag_is_rejected_outside_test_mode(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            expire_flag_without_test_mode="1",
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("setup_failure_reason=test_expiry_flag_outside_test_mode", transcript)
        self.assertEqual(commands, [])

    def test_boot_expiry_flag_requires_a_boolean_value_in_test_mode(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            expire_before_boot_property_test_value="unexpected",
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("setup_failure_reason=invalid_test_expiry_flag", transcript)
        self.assertEqual(commands, [])

    def test_boot_poll_records_transport_and_property_failures_before_ready(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            boot_state_failures=1,
            boot_property_failures=1,
        )

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("status=1", self.record_value(transcript, "boot_poll_001_get_state"))
        self.assertIn("class=unavailable", self.record_value(transcript, "boot_poll_001_get_state"))
        self.assertIn(
            "status=not_run;class=not_run",
            self.record_value(transcript, "boot_poll_001_sys_boot_completed"),
        )
        self.assertIn("status=1", self.record_value(transcript, "boot_poll_002_sys_boot_completed"))
        self.assertIn("class=unavailable", self.record_value(transcript, "boot_poll_002_sys_boot_completed"))
        self.assertIn("class=complete", self.record_value(transcript, "boot_poll_003_sys_boot_completed"))
        self.assertIn("boot_poll_get_state_failure_count=1", transcript)
        self.assertIn("boot_poll_property_failure_count=1", transcript)
        self.assertIn("boot_wait_failure_class=none", transcript)
        state_fields = dict(
            field.split("=", 1)
            for field in self.record_value(transcript, "boot_poll_001_get_state").split(";")
        )
        property_fields = dict(
            field.split("=", 1)
            for field in self.record_value(transcript, "boot_poll_002_sys_boot_completed").split(";")
        )
        self.assertLessEqual(int(state_fields["start_ns"]), int(state_fields["finish_ns"]))
        self.assertLessEqual(int(property_fields["start_ns"]), int(property_fields["finish_ns"]))
        self.assertEqual(sum(command[-1:] == ["get-state"] for command in commands), 3)
        self.assertEqual(
            sum(command[-2:] == ["getprop", "sys.boot_completed"] for command in commands),
            2,
        )
        self.assertEqual(sum(command[-1:] == ["reboot"] for command in commands), 1)
        self.assertEqual(
            sum("put" in command and "immersive_mode_confirmations" in command for command in commands),
            1,
        )

    def test_boot_poll_command_timeout_is_classified_and_bounded_by_deadline(self):
        started = time.monotonic()
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            boot_state_delay_seconds=3,
            boot_wait_test_timeout_seconds=1,
        )
        elapsed = time.monotonic() - started

        self.assertNotEqual(result.returncode, 0)
        self.assertLess(elapsed, 3)
        self.assertIn("status=124", self.record_value(transcript, "boot_poll_001_get_state"))
        self.assertIn("class=timeout", self.record_value(transcript, "boot_poll_001_get_state"))
        self.assertIn(
            "status=not_run;class=not_run",
            self.record_value(transcript, "boot_poll_001_sys_boot_completed"),
        )
        self.assertIn("boot_poll_get_state_timeout_count=1", transcript)
        self.assertIn("boot_wait_timeout_seconds=1", transcript)
        self.assertIn("boot_wait_deadline_monotonic_ns=", transcript)
        self.assertIn("boot_wait_status=timed_out", transcript)
        self.assertIn("boot_wait_failure_class=get_state_command_timeout", transcript)
        self.assertEqual(sum(command[-1:] == ["get-state"] for command in commands), 1)
        self.assertEqual(sum(command[-2:] == ["getprop", "sys.boot_completed"] for command in commands), 0)
        get_state_fields = dict(
            field.split("=", 1)
            for field in self.record_value(transcript, "boot_poll_001_get_state").split(";")
        )
        deadline_ns = int(self.record_value(transcript, "boot_wait_deadline_monotonic_ns"))
        self.assertLessEqual(int(get_state_fields["finish_ns"]), deadline_ns + 250_000_000)

    def test_boot_property_poll_command_timeout_is_classified_and_bounded_by_deadline(self):
        started = time.monotonic()
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            boot_property_delay_seconds=3,
            boot_wait_test_timeout_seconds=1,
        )
        elapsed = time.monotonic() - started

        self.assertNotEqual(result.returncode, 0)
        self.assertLess(elapsed, 3)
        self.assertIn("boot_wait_status=timed_out", transcript)
        self.assertIn("boot_wait_failure_class=boot_property_command_timeout", transcript)
        self.assertIn("boot_poll_property_timeout_count=1", transcript)
        self.assertEqual(sum(command[-1:] == ["get-state"] for command in commands), 1)
        self.assertEqual(sum(command[-2:] == ["getprop", "sys.boot_completed"] for command in commands), 1)
        self.assertEqual(sum(command[-1:] == ["reboot"] for command in commands), 1)
        self.assertEqual(
            sum("put" in command and "immersive_mode_confirmations" in command for command in commands),
            1,
        )
        property_fields = dict(
            field.split("=", 1)
            for field in self.record_value(transcript, "boot_poll_001_sys_boot_completed").split(";")
        )
        deadline_ns = int(self.record_value(transcript, "boot_wait_deadline_monotonic_ns"))
        self.assertLessEqual(int(property_fields["start_ns"]), deadline_ns)
        self.assertLessEqual(int(property_fields["finish_ns"]), deadline_ns + 250_000_000)
        self.assertEqual(property_fields["status"], "124")
        self.assertEqual(property_fields["class"], "timeout")

    def test_boot_state_poll_has_its_own_command_limit_inside_readiness_deadline(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            boot_state_delay_seconds=3,
            boot_wait_test_timeout_seconds=2,
            command_timeout_test_seconds=1,
        )

        self.assertNotEqual(result.returncode, 0)
        poll = dict(
            field.split("=", 1)
            for field in self.record_value(transcript, "boot_poll_001_get_state").split(";")
        )
        self.assertEqual(poll["status"], "124")
        self.assertEqual(poll["class"], "timeout")
        self.assertLessEqual(int(poll["finish_ns"]) - int(poll["start_ns"]), 1_500_000_000)
        self.assertLess(int(poll["command_deadline_ns"]), int(poll["readiness_deadline_ns"]))
        self.assertLessEqual(int(poll["finish_ns"]), int(poll["command_deadline_ns"]) + 250_000_000)
        self.assertEqual(self.record_value(transcript, "boot_poll_get_state_timeout_count"), "1")
        self.assertFalse(any(command[-2:] == ["getprop", "sys.boot_completed"] for command in commands))

    def test_boot_property_poll_has_its_own_command_limit_inside_readiness_deadline(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            boot_property_delay_seconds=3,
            boot_wait_test_timeout_seconds=2,
            command_timeout_test_seconds=1,
        )

        self.assertNotEqual(result.returncode, 0)
        poll = dict(
            field.split("=", 1)
            for field in self.record_value(transcript, "boot_poll_001_sys_boot_completed").split(";")
        )
        self.assertEqual(poll["status"], "124")
        self.assertEqual(poll["class"], "timeout")
        self.assertLessEqual(int(poll["finish_ns"]) - int(poll["start_ns"]), 1_500_000_000)
        self.assertLess(int(poll["command_deadline_ns"]), int(poll["readiness_deadline_ns"]))
        self.assertLessEqual(int(poll["finish_ns"]), int(poll["command_deadline_ns"]) + 250_000_000)
        self.assertEqual(self.record_value(transcript, "boot_poll_property_timeout_count"), "1")
        self.assertEqual(sum(command[-2:] == ["getprop", "sys.boot_completed"] for command in commands), 1)

    def test_boot_incomplete_timeout_records_latest_property_classification(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            boot_completed_values=("0",),
            boot_wait_test_timeout_seconds=1,
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("status=0", self.record_value(transcript, "boot_poll_001_sys_boot_completed"))
        self.assertIn("class=not_complete", self.record_value(transcript, "boot_poll_001_sys_boot_completed"))
        self.assertIn("boot_poll_not_completed_count=1", transcript)
        self.assertIn("boot_wait_timeout_seconds=1", transcript)
        self.assertIn("boot_wait_status=timed_out", transcript)
        self.assertIn("boot_wait_failure_class=boot_not_completed", transcript)
        self.assertEqual(sum(command[-1:] == ["get-state"] for command in commands), 1)
        self.assertEqual(sum(command[-2:] == ["getprop", "sys.boot_completed"] for command in commands), 1)

    def test_failed_setup_keeps_transcript_and_records_post_write_observation(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            setting_after_write="unconfirmed",
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("setting_after_write_value_class=unconfirmed", transcript)
        self.assertIn("setup_failure_reason=setting_after_write_unconfirmed", transcript)
        self.assertIn("setting_after_reboot_observation_status=not_observed_setting_after_write_unconfirmed", transcript)
        self.assertIn("setup_exit_status=1", transcript)
        self.assertFalse(any(command[-1:] == ["reboot"] for command in commands))

    def test_user_change_is_reported_after_same_user_post_reboot_read(self):
        result, transcript, _ = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            current_users=("0", "1"),
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("current_user_before_reboot_current_user_id=0", transcript)
        self.assertIn("current_user_after_reboot_current_user_id=1", transcript)
        self.assertIn("current_user_unchanged=false", transcript)
        self.assertIn("setting_after_reboot_value_class=confirmed", transcript)
        self.assertIn("setup_failure_reason=current_user_changed", transcript)

    def test_setup_requires_a_new_boot_epoch_and_keeps_post_reboot_setting_observation(self):
        result, transcript, _ = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "11111111-1111-4111-8111-111111111111"]
        )

        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("boot ID did not change", result.stderr)
        self.assertIn("setting_after_reboot_value_class=confirmed", transcript)
        self.assertIn("setup_failure_reason=boot_id_unchanged", transcript)

    def test_additional_device_is_rejected_before_any_targeted_query(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            device_inventory=("emulator-5554\tdevice", "usb-device-1\tunauthorized"),
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("device_inventory_rejected", transcript)
        self.assertFalse(any(command[:2] == ["-s", "emulator-5554"] for command in commands))

    def test_failed_boot_property_output_cannot_satisfy_readiness_after_deadline(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            boot_property_failures=1,
            boot_property_failure_value="1",
            boot_wait_test_timeout_seconds=1,
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("boot_wait_status=timed_out", transcript)
        self.assertIn("boot_completed_value=unavailable", transcript)
        self.assertIn("boot_poll_property_failure_count=1", transcript)
        self.assertIn("class=unavailable", self.record_value(transcript, "boot_poll_001_sys_boot_completed"))
        self.assertEqual(sum(command[-2:] == ["getprop", "sys.boot_completed"] for command in commands), 1)

    def test_successful_boot_property_result_completed_after_deadline_is_rejected(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            force_late_boot_property=True,
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("boot_wait_status=timed_out", transcript)
        self.assertIn("boot_completed_value=unavailable", transcript)
        property_record = self.record_value(transcript, "boot_poll_001_sys_boot_completed")
        self.assertIn("status=124", property_record)
        self.assertIn("class=timeout", property_record)
        self.assertEqual(sum(command[-2:] == ["getprop", "sys.boot_completed"] for command in commands), 1)

    def test_deadline_expiring_before_boot_property_records_one_not_run_observation(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            expire_before_boot_property_test=True,
            boot_poll_attempt_test_limit=1,
        )

        self.assertNotEqual(result.returncode, 0)
        observations = [
            line
            for line in transcript.splitlines()
            if line.startswith("boot_poll_001_sys_boot_completed=")
        ]
        self.assertEqual(len(observations), 1)
        self.assertIn("status=not_run;class=deadline_expired", observations[0])
        self.assertEqual(self.record_value(transcript, "boot_poll_observation_omitted_count"), "0")
        self.assertEqual(
            sum(command[-2:] == ["getprop", "sys.boot_completed"] for command in commands),
            0,
        )

    def test_boot_poll_transcript_stays_bounded_and_keeps_terminal_failure(self):
        result, transcript, _ = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            boot_completed_values=("0",),
            boot_poll_attempt_test_limit=8,
            boot_poll_interval_test_seconds=0,
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertLessEqual(len(transcript.encode("utf-8")), 32 * 1024)
        self.assertIn("boot_wait_status=timed_out", transcript)
        self.assertIn("boot_wait_failure_class=boot_not_completed", transcript)
        self.assertIn("boot_poll_test_attempt_limit_reached=8", transcript)
        self.assertEqual(self.record_value(transcript, "boot_poll_observation_omitted_count"), "8")
        self.assertEqual(self.record_value(transcript, "boot_poll_terminal_attempt_count"), "8")
        self.assertIn("boot_poll_terminal_sys_boot_completed=", transcript)
        terminal_property = self.record_value(transcript, "boot_poll_terminal_sys_boot_completed")
        self.assertIn("class=not_complete", terminal_property)

    def test_version_command_timeout_is_recorded_and_stops_setup(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            command_delay_category="version",
            command_delay_seconds=3,
            command_timeout_test_seconds=1,
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("adb_version_command_status=124", transcript)
        self.assertIn("adb_version_failure_class=timeout", transcript)
        self.assertIn("setup_failure_reason=adb_version_unavailable", transcript)
        self.assertEqual(commands, [["version"]])

    def test_device_inventory_timeout_is_recorded_before_targeted_queries(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            command_delay_category="inventory",
            command_delay_seconds=3,
            command_timeout_test_seconds=1,
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("device_inventory_command_status=124", transcript)
        self.assertIn("device_inventory_failure_class=timeout", transcript)
        self.assertIn("setup_failure_reason=device_inventory_command_failed", transcript)
        self.assertEqual(commands, [["version"], ["devices"]])

    def test_required_identity_command_timeout_stops_before_mutation(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            command_delay_category="avd_name",
            command_delay_seconds=3,
            command_timeout_test_seconds=1,
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("before_reboot_avd_name_command_status=124", transcript)
        self.assertIn("before_reboot_avd_name_failure_class=timeout", transcript)
        self.assertIn("setup_failure_reason=avd_query_failed", transcript)
        self.assertFalse(any(command[-1:] == ["reboot"] for command in commands))
        self.assertFalse(any("immersive_mode_confirmations" in command and "put" in command for command in commands))

    def test_setting_write_timeout_is_indeterminate_and_never_retried(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            command_delay_category="setting_write",
            command_delay_seconds=3,
            command_timeout_test_seconds=1,
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("setting_write_command_status=124", transcript)
        self.assertIn("setting_write_failure_class=timeout", transcript)
        self.assertIn("setup_failure_reason=setting_write_failed", transcript)
        self.assertEqual(sum("put" in command and "immersive_mode_confirmations" in command for command in commands), 1)
        self.assertFalse(any("get" in command and "immersive_mode_confirmations" in command for command in commands[commands.index(next(command for command in commands if "put" in command and "immersive_mode_confirmations" in command)) + 1:]))
        self.assertFalse(any(command[-1:] == ["reboot"] for command in commands))

    def test_reboot_timeout_is_indeterminate_and_never_retried(self):
        result, transcript, commands = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"],
            command_delay_category="reboot",
            command_delay_seconds=3,
            command_timeout_test_seconds=1,
        )

        self.assertNotEqual(result.returncode, 0)
        self.assertIn("confirmation_reboot_command_status=124", transcript)
        self.assertIn("confirmation_reboot_failure_class=timeout", transcript)
        self.assertIn("setup_failure_reason=confirmation_reboot_failed", transcript)
        self.assertEqual(sum(command[-1:] == ["reboot"] for command in commands), 1)
        self.assertFalse(any(command[-1:] == ["get-state"] for command in commands))

    @staticmethod
    def record_value(transcript, key):
        for line in reversed(transcript.splitlines()):
            name, separator, value = line.partition("=")
            if separator and name == key:
                return value
        raise AssertionError(f"missing transcript field: {key}")


if __name__ == "__main__":
    unittest.main()
