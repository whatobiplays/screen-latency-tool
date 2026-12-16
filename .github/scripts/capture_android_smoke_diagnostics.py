#!/usr/bin/env python3
"""Collect sanitized evidence for full or pre-instrumentation Android smoke runs.

Full runs retain connected-test reports and runtime diagnostics. A setup failure
may retain its bounded setup transcript and safe host-side evidence when the
emulator is unavailable or cannot be verified. Device queries require an exact
single-device inventory and approved API 36 emulator identity.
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
EXPECTED_ABI = "x86_64"
EXPECTED_PROCESSES = {"io.screenlatency.tool.smoke", "io.screenlatency.tool.smoke.test"}
RESULTS_SOURCE = Path("android/app/build/outputs/androidTest-results/connected/softwareSmoke")
REPORT_SOURCE = Path("android/app/build/reports/androidTests/connected/softwareSmoke")
MAX_RESULTS_BYTES = 8 * 1024 * 1024
MAX_REPORT_BYTES = 8 * 1024 * 1024
MAX_LOGCAT_BYTES = 2 * 1024 * 1024
MAX_PROCESS_LOG_BYTES = 512 * 1024
MAX_STARTUP_LOG_BYTES = 4 * 1024 * 1024
MAX_DEVICE_INVENTORY_BYTES = 16 * 1024
MAX_SETUP_TRANSCRIPT_BYTES = 32 * 1024
MAX_TREE_DISCOVERY_ENTRIES = 20_000
SETUP_TRANSCRIPT_NAME = "screen-latency-tool-setup-transcript.txt"
TEXT_SUFFIXES = {".txt", ".log", ".xml", ".html", ".css", ".js", ".svg"}


class CollectionFailure(RuntimeError):
    """Raised when the diagnostic artifact cannot be completed safely."""

    def __init__(self, message: str, *, code: str = "collection_failure") -> None:
        super().__init__(message)
        self.code = code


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
    serial: str,
    command_status: str,
    contents: bytes,
    *,
    maximum: int = MAX_LOGCAT_BYTES,
    label: str = "instrumentation logcat",
) -> bytes:
    """Bound the serialized log and its metadata together."""
    prefix = f"selected_serial={serial}\ncommand={command_status}\n".encode()
    if maximum <= len(prefix):
        raise CollectionFailure(f"{label} metadata exceeds its byte cap")
    retained_log = bounded_bytes(contents, maximum - len(prefix), label)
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


def read_bounded_file(path: Path, maximum: int, label: str, *, strict: bool = False) -> bytes:
    """Read one file within a byte cap, rejecting strict overflow or keeping a bounded log head and tail."""
    if maximum <= 0:
        raise ValueError("maximum file size must be positive")

    with path.open("rb") as source:
        if strict:
            contents = bytearray()
            while True:
                remaining = maximum + 1 - len(contents)
                if remaining <= 0:
                    raise CollectionFailure(f"{label} exceeds its byte cap")
                chunk = source.read(remaining)
                if chunk:
                    contents.extend(chunk)
                    if len(contents) > maximum:
                        raise CollectionFailure(f"{label} exceeds its byte cap")
                    continue
                observed_size = os.fstat(source.fileno()).st_size
                if observed_size > len(contents):
                    continue
                if observed_size < len(contents):
                    raise CollectionFailure(f"{label} changed while it was being read")
                return bytes(contents)

        initial_size = os.fstat(source.fileno()).st_size
        initial_contents: bytes | None = None
        if initial_size <= maximum:
            contents = bytearray()
            while len(contents) <= maximum:
                remaining = maximum + 1 - len(contents)
                chunk = source.read(remaining)
                contents.extend(chunk)
                if len(contents) > maximum:
                    initial_contents = bytes(contents)
                    break
                observed_size = os.fstat(source.fileno()).st_size
                if observed_size <= len(contents):
                    return bytes(contents)
                if not chunk:
                    initial_contents = bytes(contents)
                    break

        source.seek(0, os.SEEK_END)
        observed_size = source.tell()
        if observed_size <= maximum and initial_contents is None:
            source.seek(0)
            contents = source.read(maximum + 1)
            final_size = os.fstat(source.fileno()).st_size
            if len(contents) <= maximum and final_size <= len(contents):
                return contents
            initial_contents = contents
            source.seek(0, os.SEEK_END)
            observed_size = source.tell()

        marker = f"\n[{label} bounded; original bytes={observed_size}]\n".encode()
        if maximum <= len(marker):
            if initial_contents is not None:
                return initial_contents[:maximum]
            source.seek(0)
            return source.read(maximum)

        payload = maximum - len(marker)
        first = payload // 2
        last = payload - first
        if initial_contents is None:
            source.seek(0)
            beginning = source.read(first)
        else:
            beginning = initial_contents[:first]
        source.seek(0, os.SEEK_END)
        end_size = source.tell()
        source.seek(max(0, end_size - last), os.SEEK_SET)
        ending = source.read(last)
        observed_size = max(observed_size, end_size, os.fstat(source.fileno()).st_size)
        marker = f"\n[{label} bounded; original bytes={observed_size}]\n".encode()
        payload = max(0, maximum - len(marker))
        first = payload // 2
        last = payload - first
        beginning = beginning[:first]
        ending = ending[-last:] if last else b""
        return beginning + marker[:maximum - len(beginning) - len(ending)] + ending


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


def run_bounded_command(command: list[str], *, timeout: int, maximum: int) -> tuple[bytes, str]:
    """Run one bounded process and retain a capped view of combined output."""
    try:
        process = subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
    except OSError as error:
        raise CollectionFailure("a diagnostic command could not start", code="command_start_failed") from error

    if process.stdout is None:
        process.kill()
        process.wait(timeout=5)
        raise CollectionFailure("a diagnostic command has no output stream", code="output_stream_missing")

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
        raise CollectionFailure("a diagnostic command timed out", code="command_timeout") from error
    finally:
        selector.close()
        if process.poll() is None:
            process.kill()
            process.wait(timeout=5)
        if not process.stdout.closed:
            process.stdout.close()

    if return_code != 0:
        raise CollectionFailure("a diagnostic command failed", code="command_failed")
    return capture.finish(), "exit_0"


def run_adb(serial: str, arguments: list[str], *, timeout: int, maximum: int) -> tuple[bytes, str]:
    """Run a bounded command against one already verified emulator serial."""
    return run_bounded_command(["adb", "-s", serial, *arguments], timeout=timeout, maximum=maximum)


def verify_device_inventory(serial: str) -> tuple[bool, str]:
    """Require exactly one online ADB device, and require it to be the selected serial."""
    try:
        output, _ = run_bounded_command(
            ["adb", "devices", "-l"], timeout=10, maximum=MAX_DEVICE_INVENTORY_BYTES
        )
    except CollectionFailure as error:
        return False, error.code

    lines = output.decode("utf-8", errors="replace").splitlines()
    header_indexes = [index for index, line in enumerate(lines) if line.strip() == "List of devices attached"]
    if len(header_indexes) != 1:
        return False, "inventory_header_invalid"
    entries = [line.split() for line in lines[header_indexes[0] + 1 :] if line.strip()]
    if len(entries) != 1:
        return False, "device_count_mismatch"
    if len(entries[0]) < 2:
        return False, "inventory_row_invalid"
    if entries[0][0] != serial:
        return False, "selected_serial_mismatch"
    if entries[0][1] != "device":
        return False, "selected_device_not_online"
    if not re.fullmatch(r"emulator-[0-9]+", serial):
        return False, "selected_serial_invalid"
    return True, "verified_one_online_emulator"


def append_metadata(path: Path, entries: list[str]) -> None:
    with path.open("a", encoding="utf-8") as output:
        output.write("".join(f"{entry}\n" for entry in entries))


def verify_runtime_identity(serial: str, metadata: list[str]) -> dict[str, str]:
    """Verify the selected API 36 AVD before collecting runtime diagnostics."""
    avd_output, avd_status = run_adb(serial, ["emu", "avd", "name"], timeout=10, maximum=1024)
    avd_name = avd_output.decode("utf-8", errors="replace").splitlines()[0].strip() if avd_output else ""
    metadata.extend((f"avd_query={avd_status}", f"selected_serial={serial}"))
    if avd_name != EXPECTED_AVD:
        raise CollectionFailure("the selected Android device is not the API 36 smoke emulator", code="avd_mismatch")

    properties = ("ro.boot.qemu.avd_name", "ro.kernel.qemu", "ro.build.version.sdk", "ro.product.cpu.abi")
    property_values: dict[str, str] = {"avd_name": avd_name}
    for name in properties:
        try:
            value, status = run_adb(serial, ["shell", "getprop", name], timeout=5, maximum=256)
        except CollectionFailure as error:
            raise CollectionFailure("the selected Android device identity could not be verified", code="identity_query_failed") from error
        value_text = value.decode("utf-8", errors="replace").replace("\r", "").strip()
        property_values[name] = value_text
        metadata.append(f"{name}={value_text} ({status})")

    if property_values["ro.build.version.sdk"] != "36":
        raise CollectionFailure("the selected emulator did not report API level 36", code="api_mismatch")
    if property_values["ro.boot.qemu.avd_name"] != EXPECTED_AVD or property_values["ro.kernel.qemu"] != "1":
        raise CollectionFailure("the selected Android device did not confirm its emulator identity", code="emulator_identity_mismatch")
    if property_values["ro.product.cpu.abi"] != EXPECTED_ABI:
        raise CollectionFailure("the selected emulator did not report the hosted API 36 ABI", code="abi_mismatch")
    metadata.extend((f"avd_name={avd_name}", "requested_gpu_mode=swiftshader_indirect", "runtime_identity_status=verified"))
    return property_values


def capture_runtime(
    serial: str,
    output_dir: Path,
    metadata: list[str],
    *,
    identity: dict[str, str],
    instrumentation_attempted: bool,
    strict: bool,
) -> bool:
    """Capture runtime components, retaining optional setup-only evidence on failure."""
    if (
        identity.get("ro.build.version.sdk") != "36"
        or identity.get("ro.product.cpu.abi") != EXPECTED_ABI
        or identity.get("ro.boot.qemu.avd_name") != EXPECTED_AVD
        or identity.get("ro.kernel.qemu") != "1"
    ):
        raise CollectionFailure("runtime diagnostics require a verified smoke emulator", code="identity_not_verified")
    complete = True

    def optional(name: str, capture, *, failure_name: str | None = None) -> None:
        nonlocal complete
        try:
            capture()
        except CollectionFailure as error:
            if strict:
                raise
            metadata.append(f"{failure_name or name}_status=unavailable ({error.code})")
            complete = False
        else:
            metadata.append(f"{name}_status=present")

    properties = (
        "ro.build.version.release",
        "ro.product.cpu.abilist",
        "ro.product.manufacturer",
        "ro.product.model",
        "ro.opengles.version",
        "ro.hardware.egl",
        "ro.hardware.vulkan",
        "ro.hardware.gralloc",
        "debug.hwui.renderer",
    )

    def capture_properties() -> None:
        nonlocal complete
        unavailable = False
        for name in properties:
            try:
                value, status = run_adb(serial, ["shell", "getprop", name], timeout=5, maximum=256)
            except CollectionFailure as error:
                if strict:
                    raise
                metadata.append(f"{name}_status=unavailable ({error.code})")
                complete = False
                unavailable = True
                continue
            value_text = value.decode("utf-8", errors="replace").replace("\r", "").strip()
            metadata.append(f"{name}={value_text} ({status})")
        if unavailable:
            raise CollectionFailure("one or more runtime properties could not be collected", code="property_query_failed")

    optional("runtime_properties", capture_properties)

    def capture_display() -> None:
        display = bytearray()
        for command in (("shell", "wm", "size"), ("shell", "wm", "density")):
            value, status = run_adb(serial, list(command), timeout=5, maximum=2048)
            display.extend(f"[{status}] ".encode() + value)
        (output_dir / "display-state.txt").write_bytes(
            bounded_bytes(bytes(display), 4096, "display state")
        )

    optional("display_state", capture_display)

    def capture_graphics() -> None:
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

    optional("graphics_capabilities", capture_graphics)

    def capture_processes() -> None:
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
        process_logs = []
        for pid, name in processes:
            log, log_status = run_adb(
                serial,
                ["logcat", "-d", "-v", "threadtime", "-t", "2000", f"--pid={pid}"],
                timeout=10,
                maximum=MAX_PROCESS_LOG_BYTES,
            )
            safe_name = name.replace(".", "_")
            process_logs.append((safe_name, pid, log_status, log))
        (output_dir / "processes.txt").write_text(
            f"command={process_status}\n" + "".join(f"{pid} {name}\n" for pid, name in processes),
            encoding="utf-8",
        )
        for safe_name, pid, log_status, log in process_logs:
            (output_dir / "process-logcat" / f"{safe_name}-{pid}.txt").write_bytes(
                bounded_bytes(f"command={log_status}\n".encode() + log, MAX_PROCESS_LOG_BYTES, "process logcat")
            )

    optional("process_evidence", capture_processes)

    def capture_device_logcat() -> None:
        device_logcat, logcat_status = run_adb(
            serial,
            ["logcat", "-d", "-v", "threadtime", "-t", "4000"],
            timeout=15,
            maximum=MAX_LOGCAT_BYTES,
        )
        logcat_name = "instrumentation-logcat.txt" if instrumentation_attempted else "emulator-system-logcat.txt"
        logcat_label = "instrumentation logcat" if instrumentation_attempted else "emulator system logcat"
        (output_dir / logcat_name).write_bytes(
            instrumentation_logcat_artifact(
                serial,
                logcat_status,
                device_logcat,
                label=logcat_label,
            )
        )
        status_name = "instrumentation_logcat" if instrumentation_attempted else "system_logcat"
        metadata.append(f"{status_name}_status=present ({logcat_status})")

    optional(
        "runtime_logcat",
        capture_device_logcat,
        failure_name="instrumentation_logcat" if instrumentation_attempted else "system_logcat",
    )
    return complete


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


def classify_diagnostic_mode(setup_outcome: str, instrumentation_outcome: str) -> str:
    """Classify a completed smoke or a run stopped before instrumentation."""
    if setup_outcome == "skipped" and instrumentation_outcome == "skipped":
        return "pre_instrumentation_setup_not_started"
    if setup_outcome == "failure" and instrumentation_outcome == "skipped":
        return "pre_instrumentation_setup_failure"
    if setup_outcome == "success" and instrumentation_outcome in {"success", "failure"}:
        return "instrumentation_attempted"
    raise CollectionFailure("workflow outcomes do not identify a supported smoke stage")


def collect_diagnostics(
    runner_temp: Path,
    serial: str,
    *,
    setup_outcome: str,
    instrumentation_outcome: str,
) -> Path:
    """Build a sanitized artifact for the identified smoke stage, then publish it atomically."""
    if runner_temp.is_symlink() or not runner_temp.is_dir():
        raise CollectionFailure("runner temporary directory is unavailable")
    mode = classify_diagnostic_mode(setup_outcome, instrumentation_outcome)
    setup_only = mode.startswith("pre_instrumentation_")
    if not setup_only and not re.fullmatch(r"emulator-[0-9]+", serial):
        raise CollectionFailure("the selected emulator serial is invalid")

    output_dir = runner_temp / "screen-latency-tool-diagnostics"
    if output_dir.exists() or output_dir.is_symlink():
        raise CollectionFailure("diagnostic output path already exists")
    staging_dir = Path(tempfile.mkdtemp(prefix=".screen-latency-tool-diagnostics-", dir=runner_temp))
    published = False
    try:
        (staging_dir / "process-logcat").mkdir()
        metadata_path = staging_dir / "runtime-metadata.txt"
        metadata = [
            f"expected_avd={EXPECTED_AVD}",
            "requested_gpu_mode=swiftshader_indirect",
            f"diagnostic_mode={mode}",
            f"smoke_setup_outcome={setup_outcome}",
            f"smoke_instrumentation_outcome={instrumentation_outcome}",
        ]

        if setup_only:
            metadata.extend(
                (
                    "connected_test_results_status=not_run",
                    "connected_test_report_status=not_run",
                    "instrumentation_logcat_status=not_run",
                )
            )
        else:
            metadata.extend(
                copy_selected_tree(
                    RESULTS_SOURCE,
                    staging_dir / "connected-test-results",
                    category="connected_test_results",
                    total_limit=MAX_RESULTS_BYTES,
                    file_limit=16,
                )
            )
            metadata.append("connected_test_results_status=present")
            metadata.extend(
                copy_selected_tree(
                    REPORT_SOURCE,
                    staging_dir / "connected-test-report",
                    category="connected_test_report",
                    total_limit=MAX_REPORT_BYTES,
                    file_limit=64,
                )
            )
            metadata.append("connected_test_report_status=present")
        startup_log = runner_temp / "screen-latency-tool-emulator.log"
        if startup_log.is_symlink():
            raise CollectionFailure("emulator startup log path is unsafe")
        if not startup_log.exists() and setup_outcome == "skipped":
            metadata.append("emulator_startup_log_status=unavailable (not_created_before_emulator_start)")
        elif not startup_log.is_file():
            raise CollectionFailure("emulator startup log is unavailable")
        else:
            startup = read_bounded_file(startup_log, MAX_STARTUP_LOG_BYTES, "emulator startup log")
            (staging_dir / "emulator-startup.log").write_bytes(startup)
            metadata.append(f"emulator_startup_log_bytes={len(startup)}")

        setup_transcript = runner_temp / SETUP_TRANSCRIPT_NAME
        if setup_transcript.is_symlink():
            raise CollectionFailure("immersive setup transcript path is unsafe")
        if setup_outcome == "skipped":
            if setup_transcript.exists():
                raise CollectionFailure("immersive setup transcript exists although its step was skipped")
            metadata.append("setup_transcript_status=not_created_setup_not_started")
        else:
            if not setup_transcript.is_file():
                raise CollectionFailure("immersive setup transcript is unavailable")
            transcript = read_bounded_file(
                setup_transcript,
                MAX_SETUP_TRANSCRIPT_BYTES,
                "immersive setup transcript",
                strict=True,
            )
            (staging_dir / "setup-transcript.txt").write_bytes(transcript)
            metadata.append(f"setup_transcript_status=present ({len(transcript)} bytes)")

        strict_runtime = not setup_only
        if not re.fullmatch(r"emulator-[0-9]+", serial):
            if strict_runtime:
                raise CollectionFailure("the selected emulator serial is invalid")
            metadata.extend(
                (
                    "adb_device_inventory_status=not_run (selected_serial_invalid)",
                    "runtime_evidence_status=not_collected",
                )
            )
        else:
            inventory_verified, inventory_reason = verify_device_inventory(serial)
            if not inventory_verified:
                metadata.append(f"adb_device_inventory_status=unavailable ({inventory_reason})")
                if strict_runtime:
                    raise CollectionFailure("the connected device inventory could not be verified")
                metadata.append("runtime_evidence_status=not_collected")
            else:
                metadata.append("adb_device_inventory_status=verified_one_online_emulator")
                try:
                    identity = verify_runtime_identity(serial, metadata)
                except CollectionFailure as error:
                    if strict_runtime:
                        raise
                    metadata.append(f"runtime_evidence_status=unavailable ({error.code})")
                else:
                    runtime_complete = capture_runtime(
                        serial,
                        staging_dir,
                        metadata,
                        identity=identity,
                        instrumentation_attempted=(mode == "instrumentation_attempted"),
                        strict=strict_runtime,
                    )
                    metadata.append(
                        "runtime_evidence_status=complete" if runtime_complete else "runtime_evidence_status=partial"
                    )
        metadata.append("diagnostic_artifact_status=ready")
        if mode == "pre_instrumentation_setup_not_started":
            metadata.append("smoke_qualification_status=setup_not_started_instrumentation_not_run")
        elif setup_only:
            metadata.append("smoke_qualification_status=setup_failed_instrumentation_not_run")
        else:
            metadata.append(f"smoke_qualification_status=instrumentation_{instrumentation_outcome}")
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
        setup_outcome = os.environ.get("SMOKE_SETUP_OUTCOME", "")
        instrumentation_outcome = os.environ.get("SMOKE_INSTRUMENTATION_OUTCOME", "")
        output_dir = collect_diagnostics(
            runner_temp,
            serial,
            setup_outcome=setup_outcome,
            instrumentation_outcome=instrumentation_outcome,
        )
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
