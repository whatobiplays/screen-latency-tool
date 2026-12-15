#!/usr/bin/env bash
set -euo pipefail

# Limit this SystemUI setting to the two disposable API 36 smoke AVDs.
serial="${ANDROID_SERIAL:-}"
if [[ ! "${serial}" =~ ^emulator-[0-9]+$ ]]; then
  echo "ANDROID_SERIAL must identify an emulator device." >&2
  exit 1
fi

verify_only_selected_emulator() {
  local connected_devices
  connected_devices="$(adb devices | awk 'NR > 1 && $1 != "" { print $1 ":" $2 }')"
  if [[ "${connected_devices}" != "${serial}:device" ]]; then
    echo "Expected only ${serial} as an online device; found: ${connected_devices:-none}" >&2
    exit 1
  fi
}

verify_selected_avd() {
  local avd_response
  avd_response="$(adb -s "${serial}" emu avd name)"
  avd_name="$(printf '%s\n' "${avd_response}" | sed -n '1{s/\r$//;p;}')"
  boot_avd_name="$(adb -s "${serial}" shell getprop ro.boot.qemu.avd_name | tr -d '\r')"
  qemu="$(adb -s "${serial}" shell getprop ro.kernel.qemu | tr -d '\r')"
  api="$(adb -s "${serial}" shell getprop ro.build.version.sdk | tr -d '\r')"
  abi="$(adb -s "${serial}" shell getprop ro.product.cpu.abi | tr -d '\r')"

  case "${avd_name}:${abi}" in
    screen-latency-api36-arm64:arm64-v8a|screen-latency-api36:x86_64)
      ;;
    *)
      echo "Unapproved software smoke AVD/ABI: ${avd_name:-unknown}/${abi:-unknown}." >&2
      exit 1
      ;;
  esac

  if [[ "${boot_avd_name}" != "${avd_name}" || "${qemu}" != "1" || "${api}" != "36" ]]; then
    echo "Emulator identity did not match the selected API 36 AVD." >&2
    exit 1
  fi
}

verify_only_selected_emulator
if [[ "$(adb -s "${serial}" get-state)" != "device" ]]; then
  echo "${serial} is not ready for commands." >&2
  exit 1
fi
verify_selected_avd

adb -s "${serial}" shell settings put secure immersive_mode_confirmations confirmed
confirmation="$(adb -s "${serial}" shell settings get secure immersive_mode_confirmations | tr -d '\r')"
if [[ "${confirmation}" != "confirmed" ]]; then
  echo "Immersive confirmation setup could not be verified; refusing the smoke test." >&2
  exit 1
fi
boot_id_before="$(adb -s "${serial}" shell cat /proc/sys/kernel/random/boot_id | tr -d '\r')"
if [[ ! "${boot_id_before}" =~ ^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$ ]]; then
  echo "Emulator did not report a valid boot ID before confirmation reboot." >&2
  exit 1
fi

# Restart SystemUI after the persistent setting is stored, then wait for Android to finish booting.
adb -s "${serial}" reboot
deadline=$((SECONDS + 120))
boot_completed=""
while (( SECONDS < deadline )); do
  if device_state="$(adb -s "${serial}" get-state 2>/dev/null)" && [[ "${device_state}" == "device" ]]; then
    boot_completed="$(adb -s "${serial}" shell getprop sys.boot_completed 2>/dev/null | tr -d '\r' || true)"
    if [[ "${boot_completed}" == "1" ]]; then
      break
    fi
  fi
  sleep 1
done

if [[ "${boot_completed}" != "1" ]]; then
  echo "${serial} did not report completed boot within 120 seconds after confirmation setup." >&2
  exit 1
fi
boot_id_after="$(adb -s "${serial}" shell cat /proc/sys/kernel/random/boot_id | tr -d '\r')"
if [[ ! "${boot_id_after}" =~ ^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$ ]]; then
  echo "Emulator did not report a valid boot ID after confirmation reboot." >&2
  exit 1
fi
if [[ "${boot_id_after}" == "${boot_id_before}" ]]; then
  echo "Emulator boot ID did not change after immersive confirmation setup." >&2
  exit 1
fi

verify_only_selected_emulator
verify_selected_avd
confirmation="$(adb -s "${serial}" shell settings get secure immersive_mode_confirmations | tr -d '\r')"
if [[ "${confirmation}" != "confirmed" ]]; then
  echo "Immersive confirmation was not retained after reboot; refusing the smoke test." >&2
  exit 1
fi

printf 'smoke_avd=%s\n' "${avd_name}"
printf 'smoke_serial=%s\n' "${serial}"
printf 'smoke_api=%s\n' "${api}"
printf 'smoke_abi=%s\n' "${abi}"
printf 'smoke_immersive_confirmation=%s\n' "${confirmation}"
printf 'smoke_system_boot_completed_after_confirmation=1\n'
printf 'smoke_boot_id_before=%s\n' "${boot_id_before}"
printf 'smoke_boot_id_after=%s\n' "${boot_id_after}"
printf 'smoke_boot_epoch_changed=true\n'
