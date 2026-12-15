import os
import subprocess
import tempfile
import textwrap
import unittest
from pathlib import Path


SCRIPT = Path(__file__).with_name("prepare_smoke_immersive_confirmation.sh")


class PrepareSmokeImmersiveConfirmationTest(unittest.TestCase):
    def run_setup(self, boot_ids):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            adb = root / "adb"
            adb.write_text(
                textwrap.dedent(
                    """\
                    #!/usr/bin/env python3
                    import os
                    import sys
                    from pathlib import Path

                    args = sys.argv[1:]
                    if args == ["devices"]:
                        print("List of devices attached\\nemulator-5554\\tdevice")
                    elif args == ["-s", "emulator-5554", "get-state"]:
                        print("device")
                    elif args == ["-s", "emulator-5554", "emu", "avd", "name"]:
                        print("screen-latency-api36-arm64\\nOK")
                    elif args[:3] == ["-s", "emulator-5554", "shell"]:
                        command = args[3:]
                        if command == ["getprop", "ro.boot.qemu.avd_name"]:
                            print("screen-latency-api36-arm64")
                        elif command == ["getprop", "ro.kernel.qemu"]:
                            print("1")
                        elif command == ["getprop", "ro.build.version.sdk"]:
                            print("36")
                        elif command == ["getprop", "ro.product.cpu.abi"]:
                            print("arm64-v8a")
                        elif command == ["getprop", "sys.boot_completed"]:
                            print("1")
                        elif command == ["settings", "put", "secure", "immersive_mode_confirmations", "confirmed"]:
                            pass
                        elif command == ["settings", "get", "secure", "immersive_mode_confirmations"]:
                            print("confirmed")
                        elif command == ["cat", "/proc/sys/kernel/random/boot_id"]:
                            state = Path(os.environ["FAKE_ADB_STATE"])
                            count = int(state.read_text()) if state.exists() else 0
                            values = os.environ["FAKE_BOOT_IDS"].split(",")
                            print(values[min(count, len(values) - 1)])
                            state.write_text(str(count + 1))
                        else:
                            raise SystemExit("unexpected shell command: " + repr(command))
                    elif args == ["-s", "emulator-5554", "reboot"]:
                        pass
                    else:
                        raise SystemExit("unexpected adb command: " + repr(args))
                    """
                ),
                encoding="utf-8",
            )
            adb.chmod(0o755)
            environment = os.environ.copy()
            environment.update(
                {
                    "ANDROID_SERIAL": "emulator-5554",
                    "FAKE_ADB_STATE": str(root / "boot-id-read-count"),
                    "FAKE_BOOT_IDS": ",".join(boot_ids),
                    "PATH": str(root) + os.pathsep + environment["PATH"],
                }
            )
            return subprocess.run(
                ["bash", str(SCRIPT)],
                cwd=SCRIPT.parents[2],
                env=environment,
                capture_output=True,
                text=True,
                timeout=10,
                check=False,
            )

    def test_confirmation_setup_requires_a_new_boot_epoch(self):
        result = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "11111111-1111-4111-8111-111111111111"]
        )

        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("boot ID did not change", result.stderr)

    def test_confirmation_setup_accepts_a_new_boot_epoch(self):
        result = self.run_setup(
            ["11111111-1111-4111-8111-111111111111", "22222222-2222-4222-8222-222222222222"]
        )

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("smoke_boot_epoch_changed=true", result.stdout)


if __name__ == "__main__":
    unittest.main()
