#!/usr/bin/env bash
# Load the unmodified vgk.sys as a kernel service in a Wine-only x64 build and
# record what its DriverEntry does. No Riot client, no account and no network:
# the container runs with --network=none and the prefix is created fresh.
#
#   VANGUARD_BUILD  directory holding wine-src/ and wine-obj/ (docs/BUILDING.md,
#                   "Isolated x64 Wine conformance build")
#   VGK_DIR         directory holding vgk.sys, extracted from the public Vanguard
#                   setup.exe with 7-Zip. Never commit it.
#   WATCH           optional driver name for WINE_DRIVER_ENTRY_WATCH (needs the
#                   diagnostic Wine patch that accompanies this script)
#   WINEDEBUG_CHANNELS  optional replacement for the default trace channels
#
# Usage: vgk-entry.sh <label>
# Writes $VANGUARD_BUILD/logs/vgk-<label>-<utc>.log, .summary and .excerpt
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd -P)
B=${VANGUARD_BUILD:-$here/../build}
V=${VGK_DIR:-$here/../vendor/x}
SDK=${VANGUARD_SDK:-registry.gitlab.steamos.cloud/proton/steamrt4/sdk/x86_64@sha256:97526b794ce1a9bed5f891084462260b3a02399569f7438a3a57b5a253001db9}
ENGINE=${CONTAINER_ENGINE:-podman}
ENGINE_OPTS=${CONTAINER_OPTS:---userns=keep-id --security-opt label=disable}
label=${1:?usage: vgk-entry.sh <label>}
ts=$(date -u +%Y%m%dT%H%M%SZ)
mkdir -p "$B/logs"
log=$B/logs/vgk-$label-$ts.log
CH=${WINEDEBUG_CHANNELS:-+timestamp,+pid,+tid,+seh,+loaddll,warn+module,+service,+ntoskrnl,+plugplay,+int}

# shellcheck disable=SC2086
$ENGINE run --rm --network=none $ENGINE_OPTS \
  -v "$B/wine-src:/src:ro" -v "$B/wine-obj:/build" -v "$V:/vendor:ro" -w /build \
  -e HOME=/build/home -e WINEPREFIX=/build/pfx-vgk-$ts -e WINEARCH=win64 \
  -e 'WINEDLLOVERRIDES=mscoree,mshtml=' -e CH="$CH" -e WINE_DRIVER_ENTRY_WATCH="${WATCH:-}" "$SDK" \
  bash -lc 'timeout --kill-after=15s 240s xvfb-run -a bash -c "
    WINEDEBUG=-all /build/wine wineboot -i
    # services take their environment from the registry, not from this shell
    [ -z \"\$WINE_DRIVER_ENTRY_WATCH\" ] || WINEDEBUG=-all /build/wine reg add \"HKLM\\\\System\\\\CurrentControlSet\\\\Control\\\\Session Manager\\\\Environment\" /v WINE_DRIVER_ENTRY_WATCH /d \"\$WINE_DRIVER_ENTRY_WATCH\" /f
    /build/server/wineserver -w
    d=\"\$WINEPREFIX/drive_c/Program Files/Riot Vanguard\"; mkdir -p \"\$d\"; cp /vendor/vgk.sys \"\$d/\"
    export WINEDEBUG=\$CH
    /build/wine sc create vgk type= kernel start= demand binPath= \"C:\\\\Program Files\\\\Riot Vanguard\\\\vgk.sys\"
    /build/wine net start vgk; echo net_start_exit=\$?
    /build/server/wineserver -k"; echo "container_exit=$?"' > "$log" 2>&1 || true
rm -rf "$B/wine-obj/pfx-vgk-$ts"

# The driver-entry window: the thread that loads vgk.sys, from the load request
# to the result. With +relay only the part between the entry call and its return
# is kept, because image relocation alone produces thousands of relay lines.
strip() { sed -E 's/^[0-9]+\.[0-9]+://'; }
first=$(grep -a -n 'load_driver loading driver.*vgk\.sys' "$log" | head -1 | cut -d: -f1 || true)
last=$(grep -a -n 'ZwLoadDriver failed to create driver.*vgk\|init_driver init done for L"vgk"' "$log" | tail -1 | cut -d: -f1 || true)
: > "$log.excerpt"
if [ -n "$first" ] && [ -n "$last" ]; then
  tid=$(sed -n "${first}p" "$log" | strip | cut -d: -f1,2)
  sed -n "${first},${last}p" "$log" | strip | grep -a "^$tid:" > "$log.window" || true
  if grep -aq 'Call driver init' "$log.window"; then
    sed -n '/Call driver init/,/Ret  driver init/p' "$log.window" > "$log.excerpt"
  else
    cp "$log.window" "$log.excerpt"
  fi
fi
{
  echo "vgk.sys sha256: $(sha256sum "$V/vgk.sys" | cut -d' ' -f1)"
  echo "wine source: $(cat "$B/wine-revision.txt" 2>/dev/null || echo unknown)"
  echo "unimplemented imports: $(grep -a -c 'No implementation for .* imported from .*vgk\.sys' "$log" || true)"
  if [ -s "$log.window" ]; then
    echo "exceptions in the driver-entry window (code, count):"
    grep -a -o 'dispatch_exception code=[0-9a-f]*' "$log.window" | sort | uniq -c | sed 's/^/  /' || true
    echo "emulated shared-data reads:"
    grep -a -o 'emulate_instruction USD offset.*' "$log.window" | sed 's/^/  /' || true
    echo "import calls made by the entry point (needs +relay; -1 = not traced):"
    if grep -aq 'Call driver init' "$log.window"; then
      echo "  $(sed -n '/Call driver init/,/Ret  driver init/p' "$log.window" | grep -a -c -E ':Call [A-Za-z0-9_.]+\.[A-Za-z0-9_@]+\(.*ret=10[0-6][0-9a-f]{6}$' || true)"
    else echo "  -1"; fi
  fi
  grep -a 'driver_entry_watch:' "$log" | cut -c1-220 || true
  grep -a 'ZwLoadDriver failed to create driver.*vgk' "$log" | strip | cut -c1-200 || true
  grep -a 'net_start_exit\|container_exit' "$log" || true
  echo "log sha256: $(sha256sum "$log" | cut -d' ' -f1)"
} > "$log.summary"
rm -f "$log.window"
cat "$log.summary"; echo "log: $log"
