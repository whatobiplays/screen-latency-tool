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
import subprocess
import sys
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
TEXT_SUFFIXES = {".txt", ".log", ".xml", ".html", ".css", ".js", ".svg"}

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
    """Copy selected regular files under explicit per-tree and per-file caps."""
    if not source.is_dir():
        return [f"{category}=missing", f"{category}_files=0", f"{category}_bytes=0"]

    if category == "connected_test_results":
        selected = lambda path: path.suffix.lower() == ".xml" or (
            path.name.startswith("logcat-") and path.suffix.lower() == ".txt"
        )
        priority = lambda path: (path.suffix.lower() != ".xml", str(path))
    else:
        selected = lambda path: path.suffix.lower() in {".html", ".css", ".js", ".svg"}
        priority = lambda path: (path.name != "index.html", path.suffix.lower(), str(path))

    paths = sorted(
        (path for path in source.rglob("*") if path.is_file() and not path.is_symlink() and selected(path)),
        key=priority,
    )
    destination.mkdir(parents=True, exist_ok=True)
    copied_bytes = 0
    copied_files = 0
    omitted_files = 0
    for path in paths:
        if copied_files >= file_limit or copied_bytes >= total_limit:
            omitted_files += 1
            continue

        size = path.stat().st_size
        budget = total_limit - copied_bytes
        target = destination / path.relative_to(source)
        target.parent.mkdir(parents=True, exist_ok=True)
        if path.name.startswith("logcat-"):
            copied = read_bounded_file(path, min(MAX_LOGCAT_BYTES, budget), "logcat")
        elif size <= min(MAX_RESULTS_BYTES, budget):
            with path.open("rb") as source_file:
                copied = source_file.read(budget + 1)
            if len(copied) > budget:
                omitted_files += 1
                continue
        else:
            omitted_files += 1
            continue

        if len(copied) > budget:
            omitted_files += 1
            continue
        target.write_bytes(copied)
        copied_bytes += len(copied)
        copied_files += 1

    return [
        f"{category}={('present' if copied_files else 'no_selected_files')}",
        f"{category}_files={copied_files}",
        f"{category}_bytes={copied_bytes}",
        f"{category}_omitted_files={omitted_files}",
    ]


def run_adb(serial: str, arguments: list[str], *, timeout: int, maximum: int) -> tuple[bytes, str]:
    """Run a bounded-time command against the one selected emulator serial."""
    try:
        result = subprocess.run(
            ["adb", "-s", serial, *arguments],
            check=False,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=timeout,
        )
    except subprocess.TimeoutExpired as error:
        output = error.stdout or b""
        if isinstance(output, str):
            output = output.encode()
        return bounded_bytes(output, maximum, "ADB output"), "timeout"
    except OSError:
        return b"", "unavailable"
    output = result.stdout or b""
    return bounded_bytes(output, maximum, "ADB output"), f"exit_{result.returncode}"


def append_metadata(path: Path, entries: list[str]) -> None:
    with path.open("a", encoding="utf-8") as output:
        output.write("".join(f"{entry}\n" for entry in entries))


def capture_runtime(serial: str, output_dir: Path, metadata: list[str]) -> None:
    avd_output, avd_status = run_adb(serial, ["emu", "avd", "name"], timeout=10, maximum=1024)
    avd_name = avd_output.decode("utf-8", errors="replace").splitlines()[0].strip() if avd_output else ""
    metadata.extend((f"avd_query={avd_status}", f"selected_serial={serial}"))
    if avd_name != EXPECTED_AVD:
        metadata.append("target_emulator_runtime_state=unavailable_wrong_avd")
        return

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
    for name in properties:
        value, status = run_adb(serial, ["shell", "getprop", name], timeout=5, maximum=256)
        value_text = value.decode("utf-8", errors="replace").replace("\r", "").strip()
        metadata.append(f"{name}={value_text} ({status})")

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


def scrub_retained_text(root: Path) -> None:
    for path in root.rglob("*"):
        if not path.is_file() or path.suffix.lower() not in TEXT_SUFFIXES:
            continue
        text = path.read_bytes().decode("utf-8", errors="surrogateescape")
        for pattern, replacement in SECRET_PATTERNS:
            text = pattern.sub(replacement, text)
        path.write_text(text, encoding="utf-8", errors="surrogateescape")


def main() -> int:
    runner_temp = Path(os.environ.get("RUNNER_TEMP", "/tmp"))
    output_dir = runner_temp / "screen-latency-tool-diagnostics"
    (output_dir / "process-logcat").mkdir(parents=True, exist_ok=True)
    metadata_path = output_dir / "runtime-metadata.txt"
    metadata = [f"expected_avd={EXPECTED_AVD}", "requested_gpu_mode=swiftshader_indirect"]

    metadata.extend(
        copy_selected_tree(
            RESULTS_SOURCE,
            output_dir / "connected-test-results",
            category="connected_test_results",
            total_limit=MAX_RESULTS_BYTES,
            file_limit=16,
        )
    )
    metadata.extend(
        copy_selected_tree(
            REPORT_SOURCE,
            output_dir / "connected-test-report",
            category="connected_test_report",
            total_limit=MAX_REPORT_BYTES,
            file_limit=64,
        )
    )

    startup_log = runner_temp / "screen-latency-tool-emulator.log"
    if startup_log.is_file():
        startup = read_bounded_file(startup_log, MAX_STARTUP_LOG_BYTES, "emulator startup log")
        (output_dir / "emulator-startup.log").write_bytes(startup)
        metadata.append(f"emulator_startup_log_bytes={len(startup)}")
    else:
        metadata.append("emulator_startup_log=missing")

    serial = os.environ.get("ANDROID_SERIAL", "")
    if re.fullmatch(r"emulator-[0-9]+", serial):
        capture_runtime(serial, output_dir, metadata)
    else:
        metadata.append("target_emulator_runtime_state=unavailable_no_selected_serial")
    append_metadata(metadata_path, metadata)
    scrub_retained_text(output_dir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
