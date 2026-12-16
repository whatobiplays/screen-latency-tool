#!/usr/bin/env bash
set -euo pipefail

runner_temp="${RUNNER_TEMP:-${TMPDIR:-/tmp}}"
transcript="${SMOKE_SETUP_TRANSCRIPT_PATH:-${runner_temp}/screen-latency-tool-setup-transcript.txt}"
mkdir -p "$(dirname "${transcript}")"
umask 077
: > "${transcript}"
chmod 600 "${transcript}"

record() {
  local key="$1"
  local value="$2"
  if [[ ! "${key}" =~ ^[a-z0-9_]+$ || "${value}" == *$'\n'* || "${value}" == *$'\r'* ]]; then
    return 1
  fi
  printf '%s=%s\n' "${key}" "${value}" >> "${transcript}"
}

record_boot_poll_observation() {
  # Keep early samples and one terminal sample so the 120-second poll stays bounded.
  local label="$1"
  local kind="$2"
  local value="$3"
  if ((boot_poll_attempt_count <= boot_poll_detail_limit)); then
    record "${label}" "${value}"
  else
    boot_poll_observation_omitted_count=$((boot_poll_observation_omitted_count + 1))
  fi
  case "${kind}" in
    get_state|device_state) BOOT_POLL_TERMINAL_GET_STATE="${value}" ;;
    boot_completed) BOOT_POLL_TERMINAL_BOOT_COMPLETED="${value}" ;;
  esac
}

monotonic_ns() {
  python3 -c 'import time; print(time.monotonic_ns())'
}

finish_setup() {
  local status=$?
  trap - EXIT
  set +e
  if [[ "${POST_REBOOT_SETTING_OBSERVED:-false}" != true ]]; then
    record setting_after_reboot_observation_status "not_observed_${SETUP_FAILURE_REASON:-setup_exit}"
  fi
  record setup_finished_monotonic_ns "$(monotonic_ns)"
  record setup_exit_status "${status}"
  return "${status}"
}
trap finish_setup EXIT

fail_setup() {
  local reason="$1"
  local message="$2"
  SETUP_FAILURE_REASON="${reason}"
  record setup_failure_reason "${reason}"
  echo "${message}" >&2
  exit 1
}

trim_output() {
  local value="${1//$'\r'/}"
  value="${value#"${value%%[![:space:]]*}"}"
  value="${value%"${value##*[![:space:]]}"}"
  printf '%s' "${value}"
}

classify_setting() {
  case "$(trim_output "${1}")" in
    confirmed) printf 'confirmed' ;;
    unconfirmed) printf 'unconfirmed' ;;
    null|'') printf 'unset' ;;
    *) printf 'other' ;;
  esac
}

safe_value() {
  local value
  value="$(trim_output "${1}")"
  local kind="$2"
  case "${kind}" in
    user)
      [[ "${value}" =~ ^[0-9]{1,10}$ ]] && printf '%s' "${value}" || printf 'invalid'
      ;;
    avd)
      value="${value%%$'\n'*}"
      case "${value}" in
        screen-latency-api36-arm64|screen-latency-api36) printf '%s' "${value}" ;;
        *) printf 'unapproved' ;;
      esac
      ;;
    api)
      [[ "${value}" =~ ^[0-9]{1,3}$ ]] && printf '%s' "${value}" || printf 'invalid'
      ;;
    abi)
      case "${value}" in arm64-v8a|x86_64) printf '%s' "${value}" ;; *) printf 'unapproved' ;; esac
      ;;
    boolean)
      case "${value}" in 0|1) printf '%s' "${value}" ;; *) printf 'invalid' ;; esac
      ;;
    boot_id)
      if [[ "${value}" =~ ^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$ ]]; then
        printf '%s' "${value}"
      else
        printf 'invalid'
      fi
      ;;
    fingerprint)
      if [[ "${value}" =~ ^[A-Za-z0-9._:/+-]+$ && "${#value}" -le 512 ]]; then printf '%s' "${value}"; else printf 'unavailable'; fi
      ;;
    tool_version)
      local first_line="${value%%$'\n'*}"
      if [[ "${first_line}" =~ ^Android\ Debug\ Bridge\ version\ [0-9]+\.[0-9]+\.[0-9]+$ ]]; then
        printf '%s' "${first_line}"
      else
        printf 'unavailable'
      fi
      ;;
    platform_tools_version)
      local second_line="${value#*$'\n'}"
      second_line="${second_line%%$'\n'*}"
      local platform_version="${second_line#Version }"
      if [[ "${second_line}" == Version\ * && "${platform_version}" =~ ^[A-Za-z0-9._+-]+$ && "${#platform_version}" -le 128 ]]; then
        printf '%s' "${platform_version}"
      else
        printf 'unavailable'
      fi
      ;;
    device_state)
      [[ "${value}" == device ]] && printf 'online' || printf 'not_online'
      ;;
    boot_completed)
      case "${value}" in
        1) printf 'complete' ;;
        0) printf 'not_complete' ;;
        *) printf 'unexpected' ;;
      esac
      ;;
    *) printf 'unavailable' ;;
  esac
}

run_host_command() {
  local label="$1"
  shift
  local started ended output status deadline_ns failure_class
  started="$(monotonic_ns)"
  deadline_ns=$((started + ADB_COMMAND_TIMEOUT_SECONDS * 1000000000))
  if output="$(run_adb_until_deadline "${deadline_ns}" "$@")"; then
    status=0
  else
    status=$?
  fi
  ended="$(monotonic_ns)"
  if ((ended > deadline_ns)); then
    status=124
    output=""
  fi
  if [[ "${status}" == 124 ]]; then failure_class="timeout"
  elif [[ "${status}" != 0 ]]; then failure_class="unavailable"
  else failure_class="none"
  fi
  record "${label}_started_monotonic_ns" "${started}"
  record "${label}_finished_monotonic_ns" "${ended}"
  record "${label}_command_status" "${status}"
  record "${label}_failure_class" "${failure_class}"
  printf '%s' "${output:-}"
  return "${status}"
}

run_adb_until_deadline() {
  # Stop the ADB client at its monotonic deadline and report timeouts as status 124.
  local deadline_ns="$1"
  shift
  python3 -c '
import subprocess
import sys
import time

remaining_seconds = (int(sys.argv[1]) - time.monotonic_ns()) / 1_000_000_000
if remaining_seconds <= 0:
    raise SystemExit(124)
try:
    completed = subprocess.run(
        sys.argv[2:],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        timeout=remaining_seconds,
        check=False,
    )
except subprocess.TimeoutExpired:
    raise SystemExit(124)
sys.stdout.buffer.write(completed.stdout)
raise SystemExit(completed.returncode)
' "${deadline_ns}" "$@"
}

run_device_command() {
  local label="$1"
  shift
  local deadline_ns=""
  local poll_kind=""
  if [[ "${1:-}" == --poll ]]; then
    shift
    deadline_ns="$1"
    poll_kind="$2"
    shift 2
  fi
  local started ended output status poll_class failure_class timeout_seconds command_deadline_ns
  started="$(monotonic_ns)"
  if [[ -n "${poll_kind}" ]]; then
    # Each poll command has its own bound; the readiness deadline still caps the full loop.
    command_deadline_ns=$((started + ADB_COMMAND_TIMEOUT_SECONDS * 1000000000))
    if ((deadline_ns < command_deadline_ns)); then command_deadline_ns="${deadline_ns}"; fi
    if output="$(run_adb_until_deadline "${command_deadline_ns}" adb -s "${serial}" "$@")"; then
      status=0
    else
      status=$?
    fi
    if [[ "${SMOKE_SETUP_TEST_MODE:-}" == 1 && "${SMOKE_SETUP_TEST_FORCE_LATE_BOOT_PROPERTY:-}" == 1 && "${poll_kind}" == boot_completed && "${status}" == 0 ]]; then
      # Move the test deadline just before this successful result without a timing race.
      ended="$(monotonic_ns)"
      deadline_ns=$((ended - 1))
      boot_wait_deadline_ns="${deadline_ns}"
      command_deadline_ns="${deadline_ns}"
      record boot_wait_deadline_monotonic_ns "${deadline_ns}"
      record boot_poll_test_late_completion_seam used
    else
      ended="$(monotonic_ns)"
    fi
  fi
  if [[ -z "${poll_kind}" ]]; then
    timeout_seconds="${ADB_COMMAND_TIMEOUT_SECONDS}"
    if [[ "$#" == 1 && "$1" == reboot ]]; then timeout_seconds="${ADB_REBOOT_TIMEOUT_SECONDS}"; fi
    deadline_ns=$((started + timeout_seconds * 1000000000))
    if output="$(run_adb_until_deadline "${deadline_ns}" adb -s "${serial}" "$@")"; then
      status=0
    else
      status=$?
    fi
    ended="$(monotonic_ns)"
    if ((ended > deadline_ns)); then
      status=124
      output=""
    fi
  fi
  if [[ -n "${poll_kind}" ]]; then
    if ((ended > command_deadline_ns || ended > deadline_ns)); then
      status=124
      output=""
    fi
    if [[ "${status}" == 124 ]]; then
      poll_class="timeout"
    elif [[ "${status}" != 0 ]]; then
      poll_class="unavailable"
    else
      poll_class="$(safe_value "${output}" "${poll_kind}")"
    fi
    if [[ "${status}" != 0 ]]; then output=""; fi
    record_boot_poll_observation "${label}" "${poll_kind}" "start_ns=${started};finish_ns=${ended};command_deadline_ns=${command_deadline_ns};readiness_deadline_ns=${deadline_ns};status=${status};class=${poll_class}"
  else
    if [[ "${status}" == 124 ]]; then failure_class="timeout"
    elif [[ "${status}" != 0 ]]; then failure_class="unavailable"
    else failure_class="none"
    fi
    record "${label}_started_monotonic_ns" "${started}"
    record "${label}_finished_monotonic_ns" "${ended}"
    record "${label}_command_status" "${status}"
    record "${label}_failure_class" "${failure_class}"
  fi
  if [[ -n "${poll_kind}" ]]; then
    RUN_DEVICE_COMMAND_OUTPUT="${output:-}"
  else
    printf '%s' "${output:-}"
  fi
  return "${status}"
}

verify_only_selected_emulator() {
  local output rows count found state
  local started ended status deadline_ns failure_class
  started="$(monotonic_ns)"
  deadline_ns=$((started + ADB_COMMAND_TIMEOUT_SECONDS * 1000000000))
  if output="$(run_adb_until_deadline "${deadline_ns}" adb devices)"; then status=0; else status=$?; fi
  ended="$(monotonic_ns)"
  if ((ended > deadline_ns)); then
    status=124
    output=""
  fi
  if [[ "${status}" == 124 ]]; then failure_class="timeout"
  elif [[ "${status}" != 0 ]]; then failure_class="unavailable"
  else failure_class="none"
  fi
  record device_inventory_started_monotonic_ns "${started}"
  record device_inventory_finished_monotonic_ns "${ended}"
  record device_inventory_command_status "${status}"
  record device_inventory_failure_class "${failure_class}"
  if [[ "${status}" -ne 0 ]]; then
    fail_setup device_inventory_command_failed "Unable to verify the connected Android device inventory."
  fi

  rows="$(printf '%s\n' "${output}" | awk 'NR > 1 && NF { print $1 " " $2 }')"
  count="$(printf '%s\n' "${rows}" | awk 'NF { count++ } END { print count + 0 }')"
  found="$(printf '%s\n' "${rows}" | awk -v serial="${serial}" '$1 == serial { print "yes"; exit } END { if (NR == 0) print "no" }')"
  state="$(printf '%s\n' "${rows}" | awk -v serial="${serial}" '$1 == serial { print $2; exit }')"
  record device_inventory_entry_count "${count}"
  record selected_serial_present "${found:-no}"
  case "${state:-}" in device|offline|unauthorized) record selected_serial_state "${state}" ;; *) record selected_serial_state unknown ;; esac

  if [[ "${count}" != "1" || "${found:-no}" != "yes" || "${state:-}" != "device" ]]; then
    fail_setup device_inventory_rejected "Expected only ${serial} as an online device; the smoke setup is stopping."
  fi
  record device_inventory_status verified_one_online_emulator
}

verify_selected_avd() {
  local phase="$1"
  local value avd_name boot_avd_name qemu api abi fingerprint

  if value="$(run_device_command "${phase}_avd_name" emu avd name)"; then :; else
    fail_setup avd_query_failed "The selected AVD name could not be verified."
  fi
  avd_name="$(safe_value "${value}" avd)"
  record "${phase}_avd_name_class" "${avd_name}"

  if [[ "${avd_name}" == screen-latency-api36-arm64 ]]; then
    EXPECTED_ABI_FOR_AVD=arm64-v8a
  elif [[ "${avd_name}" == screen-latency-api36 ]]; then
    EXPECTED_ABI_FOR_AVD=x86_64
  else
    fail_setup avd_identity_mismatch "The selected AVD is not an approved API 36 smoke emulator."
  fi

  if value="$(run_device_command "${phase}_boot_avd_name" shell getprop ro.boot.qemu.avd_name)"; then :; else
    fail_setup boot_avd_identity_query_failed "The selected AVD identity could not be verified."
  fi
  boot_avd_name="$(safe_value "${value}" avd)"
  record "${phase}_boot_avd_name_class" "${boot_avd_name}"

  if value="$(run_device_command "${phase}_qemu_flag" shell getprop ro.kernel.qemu)"; then :; else
    fail_setup emulator_identity_query_failed "The selected emulator identity could not be verified."
  fi
  qemu="$(safe_value "${value}" boolean)"
  record "${phase}_qemu_flag" "${qemu}"

  if value="$(run_device_command "${phase}_api_level" shell getprop ro.build.version.sdk)"; then :; else
    fail_setup api_identity_query_failed "The selected Android API level could not be verified."
  fi
  api="$(safe_value "${value}" api)"
  record "${phase}_api_level" "${api}"

  if value="$(run_device_command "${phase}_abi" shell getprop ro.product.cpu.abi)"; then :; else
    fail_setup abi_identity_query_failed "The selected Android ABI could not be verified."
  fi
  abi="$(safe_value "${value}" abi)"
  record "${phase}_abi" "${abi}"

  if value="$(run_device_command "${phase}_build_fingerprint" shell getprop ro.build.fingerprint)"; then :; else
    fail_setup build_fingerprint_query_failed "The Android build identity could not be recorded."
  fi
  fingerprint="$(safe_value "${value}" fingerprint)"
  record "${phase}_build_fingerprint" "${fingerprint}"

  if [[ "${boot_avd_name}" != "${avd_name}" || "${qemu}" != "1" || "${api}" != "36" || "${abi}" != "${EXPECTED_ABI_FOR_AVD}" ]]; then
    fail_setup emulator_identity_mismatch "Emulator identity did not match the selected API 36 AVD."
  fi
  record "${phase}_identity_status" verified
  SELECTED_AVD_NAME="${avd_name}"
}

capture_current_user() {
  local phase="$1"
  local value user_class
  if value="$(run_device_command "${phase}_current_user" shell am get-current-user)"; then :; else
    fail_setup current_user_query_failed "The current Android user could not be verified."
  fi
  user_class="$(safe_value "${value}" user)"
  record "${phase}_current_user_id" "${user_class}"
  if [[ "${user_class}" == invalid ]]; then
    fail_setup current_user_invalid "The current Android user ID was not numeric."
  fi
  CURRENT_USER_ID="${user_class}"
}

capture_confirmation() {
  local label="$1"
  local user="$2"
  local value setting_class
  if value="$(run_device_command "${label}" shell settings --user "${user}" get secure immersive_mode_confirmations)"; then :; else
    fail_setup "${label}_command_failed" "The immersive confirmation value could not be read."
  fi
  setting_class="$(classify_setting "${value}")"
  record "${label}_value_class" "${setting_class}"
  CONFIRMATION_CLASS="${setting_class}"
}

serial="${ANDROID_SERIAL:-}"
SETUP_FAILURE_REASON=unspecified
POST_REBOOT_SETTING_OBSERVED=false
test_expire_before_boot_property="${SMOKE_SETUP_TEST_EXPIRE_BEFORE_BOOT_PROPERTY:-0}"
if [[ -n "${SMOKE_SETUP_TEST_EXPIRE_BEFORE_BOOT_PROPERTY:-}" && "${SMOKE_SETUP_TEST_MODE:-}" != 1 ]]; then
  fail_setup test_expiry_flag_outside_test_mode "The boot-expiry test flag requires test mode."
fi
if [[ "${SMOKE_SETUP_TEST_MODE:-}" == 1 && ! "${test_expire_before_boot_property}" =~ ^[01]$ ]]; then
  fail_setup invalid_test_expiry_flag "The boot-expiry test flag must be zero or one."
fi
boot_wait_timeout_seconds=120
# Bound individual ADB commands separately from the overall boot-readiness deadline.
ADB_COMMAND_TIMEOUT_SECONDS=10
ADB_REBOOT_TIMEOUT_SECONDS=30
boot_poll_interval_seconds=1
boot_poll_attempt_test_limit=0
if [[ "${SMOKE_SETUP_TEST_MODE:-}" == 1 ]]; then
  test_timeout="${SMOKE_SETUP_TEST_TIMEOUT_SECONDS:-120}"
  if [[ ! "${test_timeout}" =~ ^[0-9]{1,3}$ ]] || ((test_timeout < 1 || test_timeout > 120)); then
    fail_setup invalid_test_boot_wait_timeout "The test boot-wait timeout must be between 1 and 120 seconds."
  fi
  boot_wait_timeout_seconds="${test_timeout}"
  test_command_timeout="${SMOKE_SETUP_TEST_COMMAND_TIMEOUT_SECONDS:-}"
  if [[ -n "${test_command_timeout}" ]]; then
    if [[ ! "${test_command_timeout}" =~ ^[0-9]{1,2}$ ]] || ((test_command_timeout < 1 || test_command_timeout > 30)); then
      fail_setup invalid_test_command_timeout "The test ADB command timeout must be between 1 and 30 seconds."
    fi
    ADB_COMMAND_TIMEOUT_SECONDS="${test_command_timeout}"
    ADB_REBOOT_TIMEOUT_SECONDS="${test_command_timeout}"
  fi
  test_poll_interval="${SMOKE_SETUP_TEST_POLL_INTERVAL_SECONDS:-}"
  if [[ -n "${test_poll_interval}" ]]; then
    if [[ ! "${test_poll_interval}" =~ ^[01]$ ]]; then
      fail_setup invalid_test_poll_interval "The test poll interval must be zero or one second."
    fi
    boot_poll_interval_seconds="${test_poll_interval}"
  fi
  test_poll_attempt_limit="${SMOKE_SETUP_TEST_POLL_ATTEMPT_LIMIT:-}"
  if [[ -n "${test_poll_attempt_limit}" ]]; then
    if [[ ! "${test_poll_attempt_limit}" =~ ^[0-9]{1,2}$ ]] || ((test_poll_attempt_limit < 1 || test_poll_attempt_limit > 20)); then
      fail_setup invalid_test_poll_attempt_limit "The test poll-attempt limit must be between 1 and 20."
    fi
    boot_poll_attempt_test_limit="${test_poll_attempt_limit}"
  fi
  if [[ "${SMOKE_SETUP_TEST_FORCE_LATE_BOOT_PROPERTY:-}" != "" && "${SMOKE_SETUP_TEST_FORCE_LATE_BOOT_PROPERTY}" != 1 ]]; then
    fail_setup invalid_test_late_boot_property_value "The test late boot-property seam must be set to 1."
  fi
elif [[ -n "${SMOKE_SETUP_TEST_TIMEOUT_SECONDS:-}" ]]; then
  fail_setup test_boot_wait_timeout_requires_test_mode "The test boot-wait timeout requires test mode."
elif [[ -n "${SMOKE_SETUP_TEST_COMMAND_TIMEOUT_SECONDS:-}" || -n "${SMOKE_SETUP_TEST_POLL_INTERVAL_SECONDS:-}" || -n "${SMOKE_SETUP_TEST_POLL_ATTEMPT_LIMIT:-}" || -n "${SMOKE_SETUP_TEST_FORCE_LATE_BOOT_PROPERTY:-}" ]]; then
  fail_setup test_setup_options_require_test_mode "Test-only setup options require test mode."
fi
record setup_started_monotonic_ns "$(monotonic_ns)"
if [[ "${serial}" =~ ^emulator-[0-9]+$ ]]; then
  record selected_serial "${serial}"
else
  record selected_serial_class invalid
fi

if version="$(run_host_command adb_version adb version)"; then
  record adb_version "$(safe_value "${version}" tool_version)"
  record adb_platform_tools_version "$(safe_value "${version}" platform_tools_version)"
else
  fail_setup adb_version_unavailable "The Android Debug Bridge version could not be recorded."
fi

if [[ ! "${serial}" =~ ^emulator-[0-9]+$ ]]; then
  record selected_serial_class invalid
  fail_setup selected_serial_invalid "ANDROID_SERIAL must identify an emulator device."
fi

verify_only_selected_emulator
verify_selected_avd before_reboot
capture_current_user current_user_before_reboot
user_before_reboot="${CURRENT_USER_ID}"

capture_confirmation setting_before_write "${user_before_reboot}"
if value="$(run_device_command setting_write shell settings --user "${user_before_reboot}" put secure immersive_mode_confirmations confirmed)"; then :; else
  fail_setup setting_write_failed "Immersive confirmation could not be set; refusing the smoke test."
fi
record setting_write_value_class confirmed

capture_confirmation setting_after_write "${user_before_reboot}"
if [[ "${CONFIRMATION_CLASS}" != confirmed ]]; then
  fail_setup setting_after_write_unconfirmed "Immersive confirmation setup could not be verified; refusing the smoke test."
fi
capture_confirmation setting_before_reboot "${user_before_reboot}"
if [[ "${CONFIRMATION_CLASS}" != confirmed ]]; then
  fail_setup setting_before_reboot_unconfirmed "Immersive confirmation setup could not be verified before reboot."
fi

if value="$(run_device_command boot_id_before shell cat /proc/sys/kernel/random/boot_id)"; then :; else
  fail_setup boot_id_before_query_failed "Emulator boot identity could not be read before confirmation reboot."
fi
boot_id_before="$(safe_value "${value}" boot_id)"
record boot_id_before "${boot_id_before}"
if [[ "${boot_id_before}" == invalid ]]; then
  fail_setup boot_id_before_invalid "Emulator did not report a valid boot ID before confirmation reboot."
fi

if value="$(run_device_command confirmation_reboot reboot)"; then :; else
  fail_setup confirmation_reboot_failed "The smoke AVD could not be rebooted for SystemUI confirmation setup."
fi

boot_wait_started="$(monotonic_ns)"
boot_wait_deadline_ns=$((boot_wait_started + boot_wait_timeout_seconds * 1000000000))
record boot_wait_timeout_seconds "${boot_wait_timeout_seconds}"
record boot_wait_deadline_monotonic_ns "${boot_wait_deadline_ns}"
boot_completed=""
boot_poll_attempt_count=0
boot_poll_get_state_failure_count=0
boot_poll_get_state_timeout_count=0
boot_poll_device_not_online_count=0
boot_poll_property_failure_count=0
boot_poll_property_timeout_count=0
boot_poll_not_completed_count=0
boot_poll_unexpected_property_count=0
boot_wait_failure_class=deadline_expired_before_readiness
boot_poll_detail_limit=4
boot_poll_observation_omitted_count=0
BOOT_POLL_TERMINAL_GET_STATE=
BOOT_POLL_TERMINAL_BOOT_COMPLETED=
boot_ready=false
while true; do
  poll_started="$(monotonic_ns)"
  remaining_ns=$((boot_wait_deadline_ns - poll_started))
  if ((remaining_ns <= 0)); then break; fi

  boot_poll_attempt_count=$((boot_poll_attempt_count + 1))
  boot_completed=""
  RUN_DEVICE_COMMAND_OUTPUT=
  if run_device_command "boot_poll_$(printf '%03d' "${boot_poll_attempt_count}")_get_state" --poll "${boot_wait_deadline_ns}" device_state get-state; then
    device_state="${RUN_DEVICE_COMMAND_OUTPUT}"
    get_state_status=0
  else
    get_state_status=$?
    device_state="${RUN_DEVICE_COMMAND_OUTPUT}"
  fi
  get_state_class=unavailable
  if [[ "${get_state_status}" == 124 ]]; then
    boot_poll_get_state_timeout_count=$((boot_poll_get_state_timeout_count + 1))
    boot_wait_failure_class=get_state_command_timeout
  elif [[ "${get_state_status}" != 0 ]]; then
    boot_poll_get_state_failure_count=$((boot_poll_get_state_failure_count + 1))
    boot_wait_failure_class=get_state_command_failed
  else
    get_state_class="$(safe_value "${device_state}" device_state)"
    if [[ "${get_state_class}" != online ]]; then
      boot_poll_device_not_online_count=$((boot_poll_device_not_online_count + 1))
      boot_wait_failure_class=device_not_online
    fi
  fi

  if [[ "${get_state_status}" == 0 && "${get_state_class}" == online ]]; then
    if [[ "${SMOKE_SETUP_TEST_MODE:-}" == 1 && "${test_expire_before_boot_property}" == 1 ]]; then
      # Exercise the deadline boundary after transport becomes online.
      boot_wait_deadline_ns=$(( $(monotonic_ns) - 1 ))
      record boot_wait_deadline_monotonic_ns "${boot_wait_deadline_ns}"
    fi
    remaining_ns=$((boot_wait_deadline_ns - $(monotonic_ns)))
    if ((remaining_ns > 0)); then
      RUN_DEVICE_COMMAND_OUTPUT=
      if run_device_command "boot_poll_$(printf '%03d' "${boot_poll_attempt_count}")_sys_boot_completed" --poll "${boot_wait_deadline_ns}" boot_completed shell getprop sys.boot_completed; then
        boot_completed="${RUN_DEVICE_COMMAND_OUTPUT}"
        boot_property_status=0
      else
        boot_property_status=$?
        boot_completed="${RUN_DEVICE_COMMAND_OUTPUT}"
      fi
      boot_property_class=unavailable
      if [[ "${boot_property_status}" == 124 ]]; then
        boot_poll_property_timeout_count=$((boot_poll_property_timeout_count + 1))
        boot_wait_failure_class=boot_property_command_timeout
      elif [[ "${boot_property_status}" != 0 ]]; then
        boot_poll_property_failure_count=$((boot_poll_property_failure_count + 1))
        boot_wait_failure_class=boot_property_command_failed
      else
        boot_property_class="$(safe_value "${boot_completed}" boot_completed)"
        case "${boot_property_class}" in
          complete) boot_wait_failure_class=none ;;
          not_complete)
            boot_poll_not_completed_count=$((boot_poll_not_completed_count + 1))
            boot_wait_failure_class=boot_not_completed
            ;;
          unexpected)
            boot_poll_unexpected_property_count=$((boot_poll_unexpected_property_count + 1))
            boot_wait_failure_class=boot_property_value_unexpected
            ;;
        esac
      fi
      if [[ "${boot_property_status}" == 0 && "${boot_property_class}" == complete ]]; then
        boot_ready=true
        break
      fi
    else
      boot_completed=""
      boot_wait_failure_class=deadline_expired_before_boot_property_query
    record_boot_poll_observation "boot_poll_$(printf '%03d' "${boot_poll_attempt_count}")_sys_boot_completed" boot_completed "status=not_run;class=deadline_expired"
    fi
  else
    record_boot_poll_observation "boot_poll_$(printf '%03d' "${boot_poll_attempt_count}")_sys_boot_completed" boot_completed "status=not_run;class=not_run"
  fi

  if [[ "${SMOKE_SETUP_TEST_MODE:-}" == 1 && "${boot_poll_attempt_test_limit}" -gt 0 && "${boot_poll_attempt_count}" -ge "${boot_poll_attempt_test_limit}" ]]; then
    boot_wait_deadline_ns=$(( $(monotonic_ns) - 1 ))
    record boot_wait_deadline_monotonic_ns "${boot_wait_deadline_ns}"
    record boot_poll_test_attempt_limit_reached "${boot_poll_attempt_test_limit}"
  fi
  remaining_ns=$((boot_wait_deadline_ns - $(monotonic_ns)))
  if ((remaining_ns <= 0)); then break; fi
  # Do not request a poll sleep longer than the remaining monotonic boot deadline.
  sleep_interval_ns=$((boot_poll_interval_seconds * 1000000000))
  sleep_ns="${remaining_ns}"
  if ((sleep_ns > sleep_interval_ns)); then sleep_ns="${sleep_interval_ns}"; fi
  sleep_duration="$(printf '%d.%09d' "$((sleep_ns / 1000000000))" "$((sleep_ns % 1000000000))")"
  sleep "${sleep_duration}"
done
boot_wait_finished="$(monotonic_ns)"
record boot_wait_started_monotonic_ns "${boot_wait_started}"
record boot_wait_finished_monotonic_ns "${boot_wait_finished}"
record boot_poll_attempt_count "${boot_poll_attempt_count}"
record boot_poll_get_state_failure_count "${boot_poll_get_state_failure_count}"
record boot_poll_get_state_timeout_count "${boot_poll_get_state_timeout_count}"
record boot_poll_device_not_online_count "${boot_poll_device_not_online_count}"
record boot_poll_property_failure_count "${boot_poll_property_failure_count}"
record boot_poll_property_timeout_count "${boot_poll_property_timeout_count}"
record boot_poll_not_completed_count "${boot_poll_not_completed_count}"
record boot_poll_unexpected_property_count "${boot_poll_unexpected_property_count}"
record boot_poll_observation_detail_limit "${boot_poll_detail_limit}"
record boot_poll_observation_omitted_count "${boot_poll_observation_omitted_count}"
record boot_poll_terminal_attempt_count "${boot_poll_attempt_count}"
if [[ -n "${BOOT_POLL_TERMINAL_GET_STATE}" ]]; then
  record boot_poll_terminal_get_state "${BOOT_POLL_TERMINAL_GET_STATE}"
fi
if [[ -n "${BOOT_POLL_TERMINAL_BOOT_COMPLETED}" ]]; then
  record boot_poll_terminal_sys_boot_completed "${BOOT_POLL_TERMINAL_BOOT_COMPLETED}"
fi
record boot_wait_failure_class "${boot_wait_failure_class}"
if [[ "${boot_ready}" != true ]]; then
  record boot_wait_status timed_out
  record boot_completed_value unavailable
  fail_setup boot_wait_timeout "${serial} did not report completed boot within 120 seconds after confirmation setup."
fi
record boot_wait_status completed
record boot_completed_value 1

if value="$(run_device_command boot_id_after shell cat /proc/sys/kernel/random/boot_id)"; then :; else
  fail_setup boot_id_after_query_failed "Emulator boot identity could not be read after confirmation reboot."
fi
boot_id_after="$(safe_value "${value}" boot_id)"
record boot_id_after "${boot_id_after}"

verify_only_selected_emulator
verify_selected_avd after_reboot
capture_current_user current_user_after_reboot
user_after_reboot="${CURRENT_USER_ID}"
record current_user_unchanged "$([[ "${user_after_reboot}" == "${user_before_reboot}" ]] && printf true || printf false)"
capture_confirmation setting_after_reboot "${user_before_reboot}"
POST_REBOOT_SETTING_OBSERVED=true

if [[ "${boot_id_after}" == invalid ]]; then
  fail_setup boot_id_after_invalid "Emulator did not report a valid boot ID after confirmation reboot."
fi
if [[ "${boot_id_after}" == "${boot_id_before}" ]]; then
  fail_setup boot_id_unchanged "Emulator boot ID did not change after immersive confirmation setup."
fi
if [[ "${CONFIRMATION_CLASS}" != confirmed ]]; then
  fail_setup setting_after_reboot_unconfirmed "Immersive confirmation was not retained after reboot; refusing the smoke test."
fi
if [[ "${user_after_reboot}" != "${user_before_reboot}" ]]; then
  fail_setup current_user_changed "The current Android user changed during confirmation setup; refusing the smoke test."
fi
record setup_result verified

printf 'smoke_avd=%s\n' "${SELECTED_AVD_NAME}"
printf 'smoke_serial=%s\n' "${serial}"
printf 'smoke_api=36\n'
printf 'smoke_abi=%s\n' "${EXPECTED_ABI_FOR_AVD}"
printf 'smoke_immersive_confirmation=confirmed\n'
printf 'smoke_system_boot_completed_after_confirmation=1\n'
printf 'smoke_boot_epoch_changed=true\n'
