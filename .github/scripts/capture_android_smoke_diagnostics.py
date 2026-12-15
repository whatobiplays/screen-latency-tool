#!/usr/bin/env python3
"""Capture bounded evidence for the hosted API 36 GameActivity smoke.

The collector copies only the connected test XML, logcat, and HTML report files,
then queries the emulator serial selected by the boot step. It does not read
runner environment files or GitHub credentials. Retained text is scrubbed for
common credential formats before the artifact is uploaded.
"""

from __future__ import annotations

import os
import re
import selectors
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path


EXPECTED_AVD = "screen-latency-api36"
EXPECTED_PROCESSES = {"io.screenlatency.tool.smoke", "io.screenlatency.tool.smoke.test"}
RESULTS_SOURCE = Path("android/app/build/outputs/androidTest-results/connected/softwareSmoke")
REPORT_SOURCE = Path("android/app/build/reports/androidTests/connected/softwareSmoke")
MAX_RESULTS_BYTES = 8 * 1024 * 1024
MAX_REPORT_BYTES = 8 * 1024 * 1024
MAX_LOGCAT_BYTES = 2 * 1024 * 1024
MAX_PROCESS_LOG_BYTES = 512 * 1024
MAX_STARTUP_LOG_BYTES = 4 * 1024 * 1024
MAX_TREE_DISCOVERY_ENTRIES = 20_000
TEXT_SUFFIXES = {".txt", ".log", ".xml", ".html", ".css", ".js", ".svg"}


class CollectionFailure(RuntimeError):
    """Raised when the diagnostic artifact cannot be completed safely."""


def masked(value: str) -> str:
    return "[REDACTED]" if len(value) >= len("[REDACTED]") else "*" * len(value)


def redact_auth(match: re.Match[str]) -> str:
    return match.group(1) + masked(match.group(2))


def redact_key_value(match: re.Match[str]) -> str:
    return match.group(1) + match.group(2) + match.group(3) + masked(match.group(4))


def redact_url_credentials(match: re.Match[str]) -> str:
    return match.group(1) + "*" * len(match.group(2)) + ":" + "*" * len(match.group(3)) + match.group(4)


SECRET_PATTERNS = (
    (re.compile(r"(?i)\b(?:gh[pousr]_[A-Za-z0-9_]{20,}|github_pat_[A-Za-z0-9_]{20,})\b"), lambda match: masked(match.group(0))),
    (re.compile(r"(?i)\b(bearer\s+|basic\s+)([A-Za-z0-9._~+/=-]{8,})"), redact_auth),
    (
        re.compile(
            r"(?i)\b(password|passwd|token|secret|api[_-]?key|client[_-]?secret|access[_-]?token|refresh[_-]?token)\b(\s*[:=]\s*)([\"']?)([^\"'\s,;<>]{6,})"
        ),
        redact_key_value,
    ),
    (re.compile(r"(?i)(https?://)([^/@:\s]+):([^/@\s]+)(@)"), redact_url_credentials),
    (re.compile(r"\bAKIA[0-9A-Z]{16}\b"), "[REDACTED_AWS_KEY]"),
    (re.compile(r"\bAIza[0-9A-Za-z_-]{30,}\b"), "[REDACTED_API_KEY]"),
    (re.compile(r"\beyJ[A-Za-z0-9_-]{10,}\.[A-Za-z0-9_-]{10,}\.[A-Za-z0-9_-]{10,}\b"), "[REDACTED_JWT]"),
    (
        re.compile(r"-----BEGIN [^-]*PRIVATE KEY-----.*?-----END [^-]*PRIVATE KEY-----", re.DOTALL),
        "[REDACTED_PRIVATE_KEY]",
    ),
)


def bounded_bytes(contents: bytes, maximum: int, label: str) -> bytes:
    """Keep both ends of long logs while staying within the requested byte cap."""
    if len(contents) <= maximum:
        return contents
    marker = f"\n[{label} bounded; original bytes={len(contents)}]\n".encode()
    if maximum <= len(marker):
        return contents[:maximum]
    payload = maximum - len(marker)
    first = payload // 2
    last = payload - first
    return contents[:first] + marker + contents[-last:]


def instrumentation_logcat_artifact(
    serial: str, command_status: str, contents: bytes, *, maximum: int = MAX_LOGCAT_BYTES
) -> bytes:
    """Bound the serialized log and its metadata together."""
    prefix = f"selected_serial={serial}\ncommand={command_status}\n".encode()
    if maximum <= len(prefix):
        raise CollectionFailure("instrumentation logcat metadata exceeds its byte cap")
    retained_log = bounded_bytes(contents, maximum - len(prefix), "instrumentation logcat")
    return prefix + retained_log


class BoundedOutputCapture:
    """Retain both ends of a process stream without buffering it in full."""

    def __init__(self, maximum: int, label: str) -> None:
        if maximum <= 0:
            raise ValueError("maximum output size must be positive")
        self.maximum = maximum
        self.label = label
        maximum_marker = self._marker(2**63 - 1)
        payload = maximum - len(maximum_marker)
        if payload <= 0:
            self._prefix_limit = maximum
            self._suffix_limit = 0
        else:
            self._prefix_limit = max(1, payload // 2)
            self._suffix_limit = payload - self._prefix_limit
        self.total_bytes = 0
        self._buffer = bytearray()
        self._prefix: bytearray | None = None
        self._suffix = bytearray()

    @property
    def retained_bytes(self) -> int:
        if self._prefix is None:
            return len(self._buffer)
        return len(self._prefix) + len(self._suffix)

    def append(self, chunk: bytes) -> None:
        if not chunk:
            return
        self.total_bytes += len(chunk)
        if self._prefix is None:
            self._buffer.extend(chunk)
            if len(self._buffer) > self.maximum:
                self._prefix = bytearray(self._buffer[: self._prefix_limit])
                if self._suffix_limit:
                    self._suffix = bytearray(self._buffer[-self._suffix_limit :])
                self._buffer.clear()
            return

        if self._suffix_limit:
            self._suffix.extend(chunk)
            del self._suffix[: max(0, len(self._suffix) - self._suffix_limit)]

    def finish(self) -> bytes:
        if self._prefix is None:
            return bytes(self._buffer)
        marker = self._marker(self.total_bytes)
        if self.maximum <= len(marker):
            return bytes(self._prefix[: self.maximum])
        return bytes(self._prefix) + marker + bytes(self._suffix)

    def _marker(self, original_bytes: int) -> bytes:
        return f"\n[{self.label} bounded; original bytes={original_bytes}]\n".encode()


def read_bounded_file(path: Path, maximum: int, label: str) -> bytes:
    size = path.stat().st_size
    if size <= maximum:
        return path.read_bytes()
    marker = f"\n[{label} bounded; original bytes={size}]\n".encode()
    if maximum <= len(marker):
        with path.open("rb") as source:
            return source.read(maximum)
    payload = maximum - len(marker)
    first = payload // 2
    last = payload - first
    with path.open("rb") as source:
        beginning = source.read(first)
        source.seek(-last, os.SEEK_END)
        ending = source.read(last)
    return beginning + marker + ending


def copy_selected_tree(
    source: Path,
    destination: Path,
    *,
    category: str,
    total_limit: int,
    file_limit: int,
) -> list[str]:
    """Copy selected files under traversal, per-tree, and per-file caps."""
    if source.is_symlink() or not source.is_dir():
        raise CollectionFailure(f"{category} source is unavailable")

    if category == "connected_test_results":
        selected = lambda path: path.suffix.lower() == ".xml" or (
            path.name.startswith("logcat-") and path.suffix.lower() == ".txt"
        )
        priority = lambda path: (path.suffix.lower() != ".xml", str(path))
    else:
        selected = lambda path: path.suffix.lower() in {".html", ".css", ".js", ".svg"}
        priority = lambda path: (path.name != "index.html", path.suffix.lower(), str(path))

    paths = []
    discovered_entries = 0
    for path in source.rglob("*"):
        if discovered_entries >= MAX_TREE_DISCOVERY_ENTRIES:
            raise CollectionFailure(f"{category} exceeds its discovery limit")
        discovered_entries += 1
        if path.is_symlink() or not path.is_file() or not selected(path):
            continue
        paths.append(path)
    paths.sort(key=priority)
    if not paths:
        raise CollectionFailure(f"{category} contains no selected files")

    destination.mkdir(parents=True, exist_ok=True)
    copied_bytes = 0
    copied_files = 0
    omitted_files = 0
    retained_suffixes = set()
    for path in paths:
        if copied_files >= file_limit or copied_bytes >= total_limit:
            omitted_files += 1
            continue

        budget = total_limit - copied_bytes
        file_limit_bytes = min(total_limit, budget)
        if path.name.startswith("logcat-"):
            file_limit_bytes = min(MAX_LOGCAT_BYTES, budget)
        if file_limit_bytes <= 0:
            if path.suffix.lower() in {".xml", ".html"}:
                raise CollectionFailure(f"{category} did not retain a complete {path.suffix.lower()} file")
            omitted_files += 1
            continue
        target = destination / path.relative_to(source)
        target.parent.mkdir(parents=True, exist_ok=True)
        if path.suffix.lower() in {".xml", ".html"}:
            with path.open("rb") as source_file:
                copied = source_file.read(file_limit_bytes + 1)
            if len(copied) > file_limit_bytes:
                raise CollectionFailure(f"{category} {path.suffix.lower()} exceeds its retention limit")
        else:
            copied = read_bounded_file(
                path,
                file_limit_bytes,
                "logcat" if path.name.startswith("logcat-") else category,
            )
        if len(copied) > budget:
            if path.suffix.lower() in {".xml", ".html"}:
                raise CollectionFailure(f"{category} did not retain a complete {path.suffix.lower()} file")
            omitted_files += 1
            continue
        target.write_bytes(copied)
        copied_bytes += len(copied)
        copied_files += 1
        retained_suffixes.add(path.suffix.lower())

    if copied_files == 0:
        raise CollectionFailure(f"{category} did not fit within its retention limits")
    if category == "connected_test_results" and ".xml" not in retained_suffixes:
        raise CollectionFailure("connected Android test XML was not retained")
    if category == "connected_test_report" and ".html" not in retained_suffixes:
        raise CollectionFailure("connected Android HTML report was not retained")

    return [
        f"{category}=present",
        f"{category}_files={copied_files}",
        f"{category}_bytes={copied_bytes}",
        f"{category}_discovered_entries={discovered_entries}",
        f"{category}_omitted_files={omitted_files}",
    ]


def run_adb(serial: str, arguments: list[str], *, timeout: int, maximum: int) -> tuple[bytes, str]:
    """Run a bounded-time command against the one selected emulator serial."""
    command = ["adb", "-s", serial, *arguments]
    try:
        process = subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
    except OSError as error:
        raise CollectionFailure("an emulator diagnostic command could not start") from error

    if process.stdout is None:
        process.kill()
        process.wait(timeout=5)
        raise CollectionFailure("an emulator diagnostic command has no output stream")

    capture = BoundedOutputCapture(maximum, "ADB output")
    selector = selectors.DefaultSelector()
    read_size = min(64 * 1024, maximum + 1)
    deadline = time.monotonic() + timeout
    try:
        selector.register(process.stdout, selectors.EVENT_READ)
        while selector.get_map():
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise subprocess.TimeoutExpired(command, timeout)
            for key, _ in selector.select(remaining):
                chunk = os.read(key.fileobj.fileno(), read_size)
                if chunk:
                    capture.append(chunk)
                else:
                    selector.unregister(key.fileobj)
                    key.fileobj.close()
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise subprocess.TimeoutExpired(command, timeout)
        return_code = process.wait(timeout=remaining)
    except subprocess.TimeoutExpired as error:
        if process.poll() is None:
            process.kill()
            process.wait(timeout=5)
        raise CollectionFailure("an emulator diagnostic command timed out") from error
    finally:
        selector.close()
        if process.poll() is None:
            process.kill()
            process.wait(timeout=5)
        if not process.stdout.closed:
            process.stdout.close()

    if return_code != 0:
        raise CollectionFailure("an emulator diagnostic command failed")
    return capture.finish(), "exit_0"


def append_metadata(path: Path, entries: list[str]) -> None:
    with path.open("a", encoding="utf-8") as output:
        output.write("".join(f"{entry}\n" for entry in entries))


def capture_runtime(serial: str, output_dir: Path, metadata: list[str]) -> None:
    avd_output, avd_status = run_adb(serial, ["emu", "avd", "name"], timeout=10, maximum=1024)
    avd_name = avd_output.decode("utf-8", errors="replace").splitlines()[0].strip() if avd_output else ""
    metadata.extend((f"avd_query={avd_status}", f"selected_serial={serial}"))
    if avd_name != EXPECTED_AVD:
        raise CollectionFailure("the selected Android device is not the API 36 smoke emulator")

    metadata.extend((f"avd_name={avd_name}", "requested_gpu_mode=swiftshader_indirect"))
    properties = (
        "ro.build.version.sdk",
        "ro.build.version.release",
        "ro.product.cpu.abi",
        "ro.product.cpu.abilist",
        "ro.product.manufacturer",
        "ro.product.model",
        "ro.opengles.version",
        "ro.hardware.egl",
        "ro.hardware.vulkan",
        "ro.hardware.gralloc",
        "debug.hwui.renderer",
    )
    property_values: dict[str, str] = {}
    for name in properties:
        value, status = run_adb(serial, ["shell", "getprop", name], timeout=5, maximum=256)
        value_text = value.decode("utf-8", errors="replace").replace("\r", "").strip()
        property_values[name] = value_text
        metadata.append(f"{name}={value_text} ({status})")
    if property_values["ro.build.version.sdk"] != "36":
        raise CollectionFailure("the selected emulator did not report API level 36")
    if not property_values["ro.product.cpu.abi"]:
        raise CollectionFailure("the selected emulator did not report its primary ABI")

    display = bytearray()
    for command in (("shell", "wm", "size"), ("shell", "wm", "density")):
        value, status = run_adb(serial, list(command), timeout=5, maximum=2048)
        display.extend(f"[{status}] ".encode() + value)
    (output_dir / "display-state.txt").write_bytes(bounded_bytes(bytes(display), 4096, "display state"))

    surface_flinger, status = run_adb(
        serial, ["shell", "dumpsys", "SurfaceFlinger"], timeout=10, maximum=2 * 1024 * 1024
    )
    graphics_lines = [
        line[:512]
        for line in surface_flinger.decode("utf-8", errors="replace").splitlines()
        if re.search(r"gles|egl|vulkan|gpu|renderer|driver|display", line, re.IGNORECASE)
    ][:120]
    graphics = "\n".join(graphics_lines) + f"\ncommand={status}\n"
    (output_dir / "graphics-capabilities.txt").write_text(graphics, encoding="utf-8")

    process_list, process_status = run_adb(
        serial, ["shell", "ps", "-A", "-o", "PID,NAME"], timeout=5, maximum=64 * 1024
    )
    processes = []
    for line in process_list.decode("utf-8", errors="replace").splitlines():
        fields = line.split()
        if len(fields) >= 2 and fields[0].isdigit() and fields[1] in EXPECTED_PROCESSES:
            processes.append((fields[0], fields[1]))
            if len(processes) == 2:
                break
    (output_dir / "processes.txt").write_text(
        f"command={process_status}\n" + "".join(f"{pid} {name}\n" for pid, name in processes),
        encoding="utf-8",
    )
    for pid, name in processes:
        log, log_status = run_adb(
            serial,
            ["logcat", "-d", "-v", "threadtime", "-t", "2000", f"--pid={pid}"],
            timeout=10,
            maximum=MAX_PROCESS_LOG_BYTES,
        )
        safe_name = name.replace(".", "_")
        (output_dir / "process-logcat" / f"{safe_name}-{pid}.txt").write_bytes(
            bounded_bytes(f"command={log_status}\n".encode() + log, MAX_PROCESS_LOG_BYTES, "process logcat")
        )

    instrumentation_logcat, logcat_status = run_adb(
        serial,
        ["logcat", "-d", "-v", "threadtime", "-t", "4000"],
        timeout=15,
        maximum=MAX_LOGCAT_BYTES,
    )
    (output_dir / "instrumentation-logcat.txt").write_bytes(
        instrumentation_logcat_artifact(serial, logcat_status, instrumentation_logcat)
    )


def scrub_retained_text(root: Path) -> None:
    for path in root.rglob("*"):
        if not path.is_file() or path.suffix.lower() not in TEXT_SUFFIXES:
            continue
        text = path.read_bytes().decode("utf-8", errors="surrogateescape")
        for pattern, replacement in SECRET_PATTERNS:
            text = pattern.sub(replacement, text)
        path.write_text(text, encoding="utf-8", errors="surrogateescape")


def verify_sanitized_text(root: Path) -> None:
    """Fail if another scrub pass would still change a retained text file."""
    for path in root.rglob("*"):
        if not path.is_file() or path.suffix.lower() not in TEXT_SUFFIXES:
            continue
        text = path.read_bytes().decode("utf-8", errors="surrogateescape")
        sanitized = text
        for pattern, replacement in SECRET_PATTERNS:
            sanitized = pattern.sub(replacement, sanitized)
        if sanitized != text:
            raise CollectionFailure("credential sanitization left a matching value")


def collect_diagnostics(runner_temp: Path, serial: str) -> Path:
    """Build a sanitized artifact in staging, then publish it with one rename."""
    if runner_temp.is_symlink() or not runner_temp.is_dir():
        raise CollectionFailure("runner temporary directory is unavailable")
    if not re.fullmatch(r"emulator-[0-9]+", serial):
        raise CollectionFailure("the selected emulator serial is invalid")

    output_dir = runner_temp / "screen-latency-tool-diagnostics"
    if output_dir.exists() or output_dir.is_symlink():
        raise CollectionFailure("diagnostic output path already exists")
    staging_dir = Path(tempfile.mkdtemp(prefix=".screen-latency-tool-diagnostics-", dir=runner_temp))
    published = False
    try:
        (staging_dir / "process-logcat").mkdir()
        metadata_path = staging_dir / "runtime-metadata.txt"
        metadata = [f"expected_avd={EXPECTED_AVD}", "requested_gpu_mode=swiftshader_indirect"]

        metadata.extend(
            copy_selected_tree(
                RESULTS_SOURCE,
                staging_dir / "connected-test-results",
                category="connected_test_results",
                total_limit=MAX_RESULTS_BYTES,
                file_limit=16,
            )
        )
        metadata.extend(
            copy_selected_tree(
                REPORT_SOURCE,
                staging_dir / "connected-test-report",
                category="connected_test_report",
                total_limit=MAX_REPORT_BYTES,
                file_limit=64,
            )
        )
        startup_log = runner_temp / "screen-latency-tool-emulator.log"
        if startup_log.is_symlink() or not startup_log.is_file():
            raise CollectionFailure("emulator startup log is unavailable")
        startup = read_bounded_file(startup_log, MAX_STARTUP_LOG_BYTES, "emulator startup log")
        (staging_dir / "emulator-startup.log").write_bytes(startup)
        metadata.append(f"emulator_startup_log_bytes={len(startup)}")

        capture_runtime(serial, staging_dir, metadata)
        metadata.append("collection_status=complete")
        metadata.append("credential_sanitization_status=complete")
        append_metadata(metadata_path, metadata)
        scrub_retained_text(staging_dir)
        verify_sanitized_text(staging_dir)
        os.rename(staging_dir, output_dir)
        published = True
        return output_dir
    finally:
        if not published:
            shutil.rmtree(staging_dir, ignore_errors=True)


def main() -> int:
    try:
        runner_temp = Path(os.environ.get("RUNNER_TEMP", "/tmp"))
        serial = os.environ.get("ANDROID_SERIAL", "")
        output_dir = collect_diagnostics(runner_temp, serial)
        github_output = os.environ.get("GITHUB_OUTPUT", "")
        if not github_output:
            raise CollectionFailure("GitHub step output path is unavailable")
        with Path(github_output).open("a", encoding="utf-8") as output:
            output.write(f"diagnostics-ready=true\n")
        print(f"Sanitized Android smoke diagnostics published: {output_dir}")
        return 0
    except Exception as error:
        print(f"Android smoke diagnostic collection failed: {type(error).__name__}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
