#!/usr/bin/env bash
# Build probe/probe.sys and probe/threads.sys with the MinGW compiler of the pinned Proton SDK.
# The import library is generated from probe/ntoskrnl.def.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd -P)
SDK=${VANGUARD_SDK:-registry.gitlab.steamos.cloud/proton/steamrt4/sdk/x86_64@sha256:97526b794ce1a9bed5f891084462260b3a02399569f7438a3a57b5a253001db9}
ENGINE=${CONTAINER_ENGINE:-podman}
ENGINE_OPTS=${CONTAINER_OPTS:---userns=keep-id --security-opt label=disable}
# shellcheck disable=SC2086
$ENGINE run --rm --network=none $ENGINE_OPTS -v "$here/probe:/probe" -w /probe "$SDK" \
  bash -lc 'x86_64-w64-mingw32-dlltool -d ntoskrnl.def -l libntoskrnl.a &&
    x86_64-w64-mingw32-gcc -O1 -Wall -ffreestanding -fno-stack-protector -mno-stack-arg-probe -nostdlib \
    -Wl,--subsystem,native -Wl,-e,DriverEntry -Wl,--dynamicbase -Wl,--image-base,0x140000000 \
    -o probe.sys probe.c libntoskrnl.a &&
    x86_64-w64-mingw32-gcc -O1 -Wall -ffreestanding -fno-stack-protector -mno-stack-arg-probe -nostdlib \
    -Wl,--subsystem,native -Wl,-e,DriverEntry -Wl,--dynamicbase -Wl,--image-base,0x140000000 \
    -o threads.sys threads.c libntoskrnl.a &&
    x86_64-w64-mingw32-objdump -p probe.sys | grep -E "ImageBase|Subsystem|DLL Name|reloc|^\s+[0-9a-f]+\s+[0-9]+\s+[A-Za-z_]" | head -20'
