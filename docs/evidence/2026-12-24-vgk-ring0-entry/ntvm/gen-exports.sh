#!/usr/bin/env bash
# Generate ntoskrnl.exports, the list of export names of the synthetic kernel
# image, from the ntoskrnl.exe spec file of a Wine source tree. Entries that
# exist only on 32-bit x86 are left out. Data exports are marked "data".
set -euo pipefail
spec=${1:?usage: gen-exports.sh path/to/wine/dlls/ntoskrnl.exe/ntoskrnl.exe.spec}
awk '
  /^[@0-9]/ {
    if ($0 ~ /-arch=(i386|win32)([ ,]|$)/) next
    kind = $2; i = 3
    while ($i ~ /^-/) i++
    name = $i; sub(/\(.*/, "", name)
    if (name == "" || name ~ /^@/) next
    print name (kind == "extern" ? " data" : "")
  }' "$spec" | LC_ALL=C sort -u
