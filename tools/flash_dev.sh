#!/usr/bin/env bash
# Flash a development build to a board that has the OTA layout (partitions.csv: updater in `factory`, phone in `ota_0`).
#
#   tools/flash_dev.sh [--port P] [--app-only | --all] [--dry-run]
#
# Do NOT use `idf.py flash` / `app-flash` for the phone: ESP-IDF flashes "the app" to the first app partition, which
# is `factory` (the updater), so the phone would be written over it.
#
#   --app-only   (default) write build/phone.bin at the ota_0 offset of partitions.csv; nothing else
#   --all        also write the bootloader, the partition table, a blank otadata and the updater
#                (updater/build/updater.bin; build it first with `idf.py -C updater build`)
#   --port P     serial port, passed to esptool (default: esptool looks for the board)
#   --dry-run    print the command, do not run it
#
# It never writes nvs (settings) or the speech model. The exact command is printed before it runs.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
usage() { sed -n '2,/^set -e/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; exit "${1:-2}"; }

PORT=""; ALL=0; DRY=0
while [ $# -gt 0 ]; do
    case "$1" in
        --port) PORT="${2:?--port needs a device}"; shift 2 ;;
        --app-only) ALL=0; shift ;;
        --all) ALL=1; shift ;;
        --dry-run) DRY=1; shift ;;
        -h|--help) usage 0 ;;
        *) echo "unknown argument $1" >&2; usage ;;
    esac
done

if [ "$DRY" = 0 ] && ! python3 -c 'import esptool' >/dev/null 2>&1 && [ -z "${FLASH_DEV_ACTIVATED:-}" ]; then
    ACT="${IDF_ACTIVATE:-$HOME/.espressif/tools/activate_idf_v6.1.sh}"
    [ -f "$ACT" ] || { echo "esptool not found and $ACT is missing: activate ESP-IDF v6.1 first" >&2; exit 1; }
    ARGS=(); [ -z "$PORT" ] || ARGS+=(--port "$PORT"); [ "$ALL" = 0 ] || ARGS+=(--all)
    exec env FLASH_DEV_ACTIVATED=1 bash -c 'source "$1" >/dev/null; shift; exec "$@"' bash "$ACT" "$0" "${ARGS[@]}"
fi

part() { awk -F'[ \t]*,[ \t]*' -v n="$1" -v c="$2" '$1==n {print $c}' "$ROOT/partitions.csv"; }
APP_OFF="$(part ota_0 4)"; APP_MAX=$(( $(part ota_0 5) ))
[ -n "$APP_OFF" ] || { echo "no ota_0 in partitions.csv" >&2; exit 1; }
PHONE="$ROOT/build/phone.bin"
[ -f "$PHONE" ] || { echo "$PHONE is missing: run idf.py build first" >&2; exit 1; }
SIZE=$(stat -c %s "$PHONE")
[ "$SIZE" -le "$APP_MAX" ] || { echo "phone.bin ($SIZE bytes) is larger than ota_0 ($APP_MAX)" >&2; exit 1; }

CMD=(python3 -m esptool --chip esp32p4)
[ -z "$PORT" ] || CMD+=(--port "$PORT")
CMD+=(--before default-reset --after hard-reset write-flash --flash-mode dio --flash-freq 80m --flash-size 16MB)
if [ "$ALL" = 1 ]; then
    FA="$ROOT/build/flasher_args.json"
    [ -f "$FA" ] || { echo "$FA is missing: run idf.py build first" >&2; exit 1; }
    read -r BOOT_OFF PT_OFF OTADATA_OFF < <(python3 -c '
import json, sys
j = json.load(open(sys.argv[1]))
print(j["bootloader"]["offset"], j["partition-table"]["offset"], j["otadata"]["offset"])' "$FA")
    FACTORY_OFF="$(part factory 4)"; FACTORY_MAX=$(( $(part factory 5) ))
    UPD="$ROOT/updater/build/updater.bin"
    for f in "$ROOT/build/bootloader/bootloader.bin" "$ROOT/build/partition_table/partition-table.bin" \
             "$ROOT/build/ota_data_initial.bin" "$UPD"; do
        [ -f "$f" ] || { echo "$f is missing: build it first" >&2; exit 1; }
    done
    [ "$(stat -c %s "$UPD")" -le "$FACTORY_MAX" ] || { echo "updater.bin does not fit factory" >&2; exit 1; }
    CMD+=("$BOOT_OFF" "$ROOT/build/bootloader/bootloader.bin" "$PT_OFF" "$ROOT/build/partition_table/partition-table.bin"
          "$OTADATA_OFF" "$ROOT/build/ota_data_initial.bin" "$FACTORY_OFF" "$UPD")
fi
CMD+=("$APP_OFF" "$PHONE")

printf '%q ' "${CMD[@]}"; echo
if [ "$DRY" = 1 ]; then echo "(dry run, nothing written)"; exit 0; fi
"${CMD[@]}"
