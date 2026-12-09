#!/usr/bin/env bash
# Build a release of the phone firmware and its SD-card updater from a clean export of the sources.
#
#   tools/release.sh <tag> [--ref REV | --worktree] [--cable-only] [--notes-vi TEXT] [--notes-en TEXT] [--draft]
#                          [--force] [--keep]
#
#   <tag>        version name, for example v0.4.0 (also written to version.txt of both projects)
#   --ref REV    export this git revision with `git archive` (default: the tag itself)
#   --worktree   export the working tree instead (tracked and untracked files that git does not ignore), for a trial
#                build of work that is not committed yet; the tag must then start with "trial-" so that the result cannot
#                be taken for a release
#   --cable-only the release needs a cable install: "cable_only": true in the manifest
#   --notes-vi / --notes-en TEXT   release notes of the manifest; both are required unless --draft (a manifest with
#                the "TODO" notes is for looking at, never for update/<channel>.json)
#   --draft      allow the placeholder notes
#   --force      replace an existing dist/<tag>
#   --keep       keep the temporary export and build directories
#   --reuse DIR  take the export and the builds of an earlier --keep run (DIR as printed) instead of building again;
#                only to try the packaging steps, never for a real release
#
# Output in dist/<tag>/ (dist/ is not in git):
#   esp32p4c5_phone-<tag>.bin        16 MB image of the whole flash (first install / rescue by cable; erases NVS)
#   esp32p4c5_phone-app-<tag>.bin    the phone app only (what the OTA writes to ota_0)
#   flash_args, flash_args_model     offsets for esptool (keep NVS); the second one also writes the speech model
#   bootloader.bin partition-table.bin ota_data_initial.bin updater.bin srmodels.bin   the files flash_args names
#   SHA256SUMS, release-notes-<tag>.txt
# and the channel manifest (update/<channel>.json) is printed on stdout.
#
# It never commits, tags, pushes or uploads anything; that is left to the project owner.
# Needs ESP-IDF v6.1 (activated here from ~/.espressif/tools/activate_idf_v6.1.sh when idf.py is not on the PATH),
# git, python3, a host gcc (HOST_CC, default /usr/bin/gcc) and the network (the component manager fetches the dependencies into the export).
set -euo pipefail

REPO="ngttai/esp32p4c5_phone"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

usage() { sed -n '2,/^set -e/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; exit "${1:-2}"; }

if [ "${1:-}" != "-h" ] && [ "${1:-}" != "--help" ] && ! command -v idf.py >/dev/null 2>&1; then
    # The activation script must be sourced by an interactive-style shell (it tests $0), so run this script again
    # from inside one. The guard stops a loop when the activation does not provide idf.py.
    [ -z "${RELEASE_SH_ACTIVATED:-}" ] || { echo "idf.py not found after activating ESP-IDF" >&2; exit 1; }
    ACT="${IDF_ACTIVATE:-$HOME/.espressif/tools/activate_idf_v6.1.sh}"
    [ -f "$ACT" ] || { echo "idf.py not found and $ACT is missing: activate ESP-IDF v6.1 first" >&2; exit 1; }
    exec env RELEASE_SH_ACTIVATED=1 bash -c 'source "$1" >/dev/null; export -f idf.py; shift; exec "$@"' bash "$ACT" "$0" "$@"
fi
TAG=""; REF=""; WORKTREE=0; KEEP=0; REUSE=""; CABLE=0; NOTES_VI=""; NOTES_EN=""; DRAFT=0; FORCE=0
while [ $# -gt 0 ]; do
    case "$1" in
        --ref) REF="${2:?--ref needs a revision}"; shift 2 ;;
        --worktree) WORKTREE=1; shift ;;
        --keep) KEEP=1; shift ;;
        --cable-only) CABLE=1; shift ;;
        --notes-vi) NOTES_VI="${2:?--notes-vi needs a text}"; shift 2 ;;
        --notes-en) NOTES_EN="${2:?--notes-en needs a text}"; shift 2 ;;
        --draft) DRAFT=1; shift ;;
        --force) FORCE=1; shift ;;
        --reuse) REUSE="${2:?--reuse needs a directory}"; shift 2 ;;
        -h|--help) usage 0 ;;
        -*) echo "unknown option $1" >&2; usage ;;
        *) [ -z "$TAG" ] || usage; TAG="$1"; shift ;;
    esac
done
[ -n "$TAG" ] || usage
[[ "$TAG" =~ ^[A-Za-z0-9][A-Za-z0-9._-]{0,30}$ ]] || { echo "bad tag '$TAG' (letters, digits, . _ - ; at most 31 chars)" >&2; exit 2; }
[ "$WORKTREE" = 0 ] || [ -z "$REF" ] || { echo "--ref and --worktree exclude each other" >&2; exit 2; }
[ "$WORKTREE" = 0 ] || [[ "$TAG" == trial-* ]] || { echo "--worktree builds are not releases: name the tag trial-<something>" >&2; exit 2; }
DIST="$ROOT/dist/$TAG"
if [ -e "$DIST" ] && [ "$FORCE" = 0 ]; then echo "$DIST exists (--force replaces it)" >&2; exit 1; fi
if [ "$DRAFT" = 0 ]; then
    { [ -n "$NOTES_VI" ] && [ -n "$NOTES_EN" ] && [ "$NOTES_VI" != TODO ] && [ "$NOTES_EN" != TODO ]; } \
        || { echo "give --notes-vi and --notes-en (or --draft for a manifest with placeholder notes)" >&2; exit 2; }
else
    NOTES_VI="${NOTES_VI:-TODO}"; NOTES_EN="${NOTES_EN:-TODO}"
fi

export IDF_TARGET=esp32p4

if [ -n "$REUSE" ]; then WORK="$REUSE"; KEEP=1; else WORK="$(mktemp -d "${TMPDIR:-/tmp}/phone-release.XXXXXX")"; fi
SRC="$WORK/src"
cleanup() {
    local rc=$?
    if [ "$KEEP" = 1 ] || [ "$rc" != 0 ]; then echo "work directory kept: $WORK" >&2; else rm -rf "$WORK"; fi
}
trap cleanup EXIT
mkdir -p "$SRC"

SRC_DESC="an earlier run (--reuse)"
if [ -z "$REUSE" ]; then
# ---- 1. clean export ----
cd "$ROOT"
if [ "$WORKTREE" = 1 ]; then
    SRC_DESC="working tree of $(git rev-parse --short HEAD) (uncommitted work included)"
    git ls-files -co --exclude-standard -z | grep -zv -e '^\.mcp\.json$' -e '^\.claude/' -e '^\.superpowers/' \
        | tar --null --ignore-failed-read -T - -cf - 2>/dev/null | tar -xf - -C "$SRC"
else
    REF="${REF:-$TAG}"
    git rev-parse --verify --quiet "$REF^{commit}" >/dev/null || { echo "revision '$REF' not found (use --ref HEAD or --worktree for a trial build)" >&2; exit 1; }
    SRC_DESC="git $REF ($(git rev-parse --short "$REF^{commit}"))"
    git archive "$REF" | tar -xf - -C "$SRC"
fi
printf '%s\n' "$TAG" > "$SRC/version.txt"
printf '%s\n' "$TAG" > "$SRC/updater/version.txt"
# the lock files are in git: a release must build with the dependency versions that were committed
for l in dependencies.lock updater/dependencies.lock; do
    if [ ! -e "$SRC/$l" ]; then
        if [ "$WORKTREE" = 1 ] && [ -e "$ROOT/$l" ]; then
            cp "$ROOT/$l" "$SRC/$l"
            echo "note: $l copied from the working directory (not committed yet)" >&2
        else
            echo "$l is not in the export: commit it (a release needs the locked dependency versions)" >&2
            exit 1
        fi
    fi
done

# ---- 2. build both projects ----
echo "== building updater ($SRC_DESC)" >&2
( cd "$SRC/updater" && idf.py -B "$WORK/build-updater" build ) > "$WORK/updater.log" 2>&1 || { tail -30 "$WORK/updater.log" >&2; exit 1; }
echo "== building phone" >&2
( cd "$SRC" && idf.py -B "$WORK/build-phone" build ) > "$WORK/phone.log" 2>&1 || { tail -30 "$WORK/phone.log" >&2; exit 1; }

fi

BP="$WORK/build-phone"; BU="$WORK/build-updater"
# the bootloader factory-reset (key) must erase otadata only, never nvs (settings)
for c in "$SRC/sdkconfig" "$SRC/updater/sdkconfig"; do
    [ -f "$c" ] || { echo "missing $c" >&2; exit 1; }
    if grep -E '^CONFIG_BOOTLOADER_DATA_FACTORY_RESET=.*nvs' "$c" >/dev/null; then
        echo "$c: CONFIG_BOOTLOADER_DATA_FACTORY_RESET lists nvs" >&2; exit 1
    fi
done
# test hooks (sdkconfig.crashtest) never go into a release
for o in CONFIG_PHONE_UPDATE_CRASH_TEST CONFIG_PHONE_UPDATE_URL_OVERRIDE; do
    if grep -E "^$o=y" "$SRC/sdkconfig" >/dev/null; then
        echo "$SRC/sdkconfig: $o=y is a test build option, not for a release" >&2; exit 1
    fi
done
for f in "$BP/phone.bin" "$BU/updater.bin" "$BP/bootloader/bootloader.bin" "$BP/partition_table/partition-table.bin" \
         "$BP/ota_data_initial.bin" "$BP/srmodels/srmodels.bin" "$BP/flasher_args.json"; do
    [ -f "$f" ] || { echo "missing build output $f" >&2; exit 1; }
done

# ---- 3. layout from partitions.csv and flasher_args.json ----
# (flasher_args.json says the app goes to the first app partition, factory: not where the phone lives, so the phone
# offset is the one of ota_0 in partitions.csv)
part() { # part <name> <column 4=offset|5=size>
    awk -F'[ \t]*,[ \t]*' -v n="$1" -v c="$2" '$1==n {print $c}' "$SRC/partitions.csv"
}
APP_OFF="$(part ota_0 4)"; FACTORY_OFF="$(part factory 4)"; FACTORY_SIZE="$(part factory 5)"; OTA0_SIZE="$(part ota_0 5)"
[ -n "$APP_OFF" ] && [ -n "$FACTORY_OFF" ] && [ -n "$FACTORY_SIZE" ] && [ -n "$OTA0_SIZE" ] || { echo "cannot read partitions.csv" >&2; exit 1; }
read -r BOOT_OFF PT_OFF OTADATA_OFF MODEL_OFF _IDF_APP_OFF FMODE FSIZE FFREQ < <(python3 - "$BP/flasher_args.json" <<'PY'
import json, sys
j = json.load(open(sys.argv[1]))
s = j["flash_settings"]
print(j["bootloader"]["offset"], j["partition-table"]["offset"], j["otadata"]["offset"], j["model"]["offset"],
      j["app"]["offset"], s["flash_mode"], s["flash_size"], s["flash_freq"])
PY
)
UPD_SIZE=$(stat -c %s "$BU/updater.bin"); APP_SIZE=$(stat -c %s "$BP/phone.bin")
[ "$UPD_SIZE" -le $((FACTORY_SIZE)) ] || { echo "updater.bin ($UPD_SIZE) does not fit factory ($FACTORY_SIZE)" >&2; exit 1; }
[ "$APP_SIZE" -le $((OTA0_SIZE)) ] || { echo "phone.bin ($APP_SIZE) does not fit ota_0 ($OTA0_SIZE)" >&2; exit 1; }
python3 - "$BP/ota_data_initial.bin" <<'PY' || { echo "ota_data_initial.bin is not blank (0xFF)" >&2; exit 1; }
import sys
d = open(sys.argv[1], "rb").read()
sys.exit(0 if d and d.count(b"\xff") == len(d) else 1)
PY

# ---- 4. check the images with the code the phone runs (update_core) ----
CJ="$SRC/managed_components/espressif__cjson/cJSON"
[ -d "$CJ" ] || CJ="$ROOT/managed_components/espressif__cjson/cJSON"
CHK="$WORK/release_check"
CHK_SRC="$SRC/tools/release_check.c"; [ -f "$CHK_SRC" ] || CHK_SRC="$ROOT/tools/release_check.c"
"${HOST_CC:-/usr/bin/gcc}" -B/usr/bin -std=gnu11 -Wall -Wextra -I"$SRC/components/update_core/include" -I"$CJ" \
    "$CHK_SRC" "$SRC/components/update_core/update_core.c" "$CJ/cJSON.c" -lm -o "$CHK"
"$CHK" image "$BP/phone.bin" "$TAG" >&2

# ---- 5. collect ----
rm -rf "$DIST"; mkdir -p "$DIST"   # only reached when dist/<tag> is new or --force was given
APPBIN="esp32p4c5_phone-app-$TAG.bin"; FULLBIN="esp32p4c5_phone-$TAG.bin"
cp "$BP/phone.bin" "$DIST/$APPBIN"
cp "$BU/updater.bin" "$DIST/updater.bin"
cp "$BP/bootloader/bootloader.bin" "$DIST/bootloader.bin"
cp "$BP/partition_table/partition-table.bin" "$DIST/partition-table.bin"
cp "$BP/ota_data_initial.bin" "$DIST/ota_data_initial.bin"
cp "$BP/srmodels/srmodels.bin" "$DIST/srmodels.bin"
BASE="--flash-mode $FMODE --flash-freq $FFREQ --flash-size $FSIZE"
{
    echo "$BASE"
    echo "$BOOT_OFF bootloader.bin"
    echo "$PT_OFF partition-table.bin"
    echo "$OTADATA_OFF ota_data_initial.bin"
    echo "$FACTORY_OFF updater.bin"
    echo "$APP_OFF $APPBIN"
} > "$DIST/flash_args"
{ cat "$DIST/flash_args"; echo "$MODEL_OFF srmodels.bin"; } > "$DIST/flash_args_model"

# the 16 MB image: everything above plus the model, padded with 0xFF
( cd "$DIST" && python3 -m esptool --chip esp32p4 merge-bin --pad-to-size "$FSIZE" -o "$FULLBIN" $BASE \
    "$BOOT_OFF" bootloader.bin "$PT_OFF" partition-table.bin "$OTADATA_OFF" ota_data_initial.bin \
    "$FACTORY_OFF" updater.bin "$APP_OFF" "$APPBIN" "$MODEL_OFF" srmodels.bin ) >&2

# ---- 6. versions of what decides "cable only", notes ----
lockver() { # lockver <component> <lock file>
    awk -v n="  $1:" '$0==n {b=1; next} /^  [^ ]/ {b=0} b && /^    version:/ {print $2; exit}' "$2"
}
LOCK="$SRC/dependencies.lock"
HOSTED="$(lockver espressif/esp_hosted "$LOCK")"; SR="$(lockver espressif/esp-sr "$LOCK")"
IDFV="$(idf.py --version 2>/dev/null | head -1 || true)"; IDFV="${IDFV:-unknown}"
SHA_APP="$(sha256sum "$DIST/$APPBIN" | cut -d' ' -f1)"
SIZE_APP=$(stat -c %s "$DIST/$APPBIN")
MINUPD="$(sed -n 's/^#define UC_UPDATER_PROTOCOL[[:space:]]\{1,\}\([0-9]\{1,\}\).*/\1/p' "$SRC/components/update_core/include/update_core.h")"
[ -n "$MINUPD" ] || { echo "cannot read UC_UPDATER_PROTOCOL" >&2; exit 1; }
cat > "$DIST/release-notes-$TAG.txt" <<NOTES
Release $TAG
Built:        $(date -u +%Y-%m-%dT%H:%MZ) from $SRC_DESC
ESP-IDF:      $IDFV
Updater protocol (UC_UPDATER_PROTOCOL): $MINUPD

Versions that decide whether a release must be "cable_only" (compare with the previous release; a change in
either, in the partition table or in the bootloader means "cable_only": true in update/<channel>.json):
  esp_hosted  $HOSTED   (protocol with the running ESP32-C5 firmware)
  esp-sr      $SR   (must match the model partition)
Partition table SHA-256: $(sha256sum "$DIST/partition-table.bin" | cut -d' ' -f1)
Bootloader SHA-256:      $(sha256sum "$DIST/bootloader.bin" | cut -d' ' -f1)

Flash layout: nvs $(part nvs 4), phy_init $(part phy_init 4), otadata $OTADATA_OFF, factory (updater) $FACTORY_OFF/$FACTORY_SIZE, ota_0 (phone) $APP_OFF/$OTA0_SIZE, model $MODEL_OFF
Sizes: updater $UPD_SIZE of $((FACTORY_SIZE)), phone $APP_SIZE of $((OTA0_SIZE))

Install by cable: flash_args (offsets, keeps NVS: Wi-Fi and settings stay) or $FULLBIN at 0x0 (erases NVS).
NOTES
# ---- 7. the channel manifest ----
URL="https://github.com/$REPO/releases/download/$TAG/$APPBIN"
python3 - "$TAG" "$URL" "$SIZE_APP" "$SHA_APP" "$MINUPD" "$CABLE" "$NOTES_VI" "$NOTES_EN" > "$DIST/channel-$TAG.json" <<'PY'
import json, sys
tag, url, size, sha, minupd, cable, vi, en = sys.argv[1:]
print(json.dumps({"version": tag, "url": url, "size": int(size), "sha256": sha, "min_updater": int(minupd),
                  "cable_only": cable == "1", "notes_vi": vi, "notes_en": en}, ensure_ascii=False, indent=2))
PY
"$CHK" channel "$DIST/channel-$TAG.json" >&2

( cd "$DIST" && sha256sum "$FULLBIN" "$APPBIN" updater.bin bootloader.bin partition-table.bin ota_data_initial.bin \
    srmodels.bin flash_args flash_args_model "release-notes-$TAG.txt" "channel-$TAG.json" > SHA256SUMS )

{
    echo
    echo "dist/$TAG:"
    ls -l "$DIST" | tail -n +2
    echo
    echo "Channel manifest (paste into update/stable.json or beta.json; saved as dist/$TAG/channel-$TAG.json):"
    cat "$DIST/channel-$TAG.json"
} >&2
cat "$DIST/channel-$TAG.json"
