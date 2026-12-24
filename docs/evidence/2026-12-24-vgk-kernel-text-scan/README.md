# 2026-12-24 — the unmodified vgk.sys entry point scans the kernel image's `.text`

Status: completed. Claim label: Observed, except where a line says otherwise.

This record follows the [ring-0 initialisation record](../2026-12-24-vgk-ring0-initialisation/README.md).
That run ended with the driver logging `[E00001AC]: 0` and returning
`STATUS_PROCEDURE_NOT_FOUND` after it had found every export it looked up,
without any call into the host in between. The cause was left as an untested
hypothesis.

This record tests it. Between the last export lookup and that message, the
driver finds the section named `.text` in the kernel image's section table
and reads it one byte at a time from start to end.

## Question and scope

- **Question.** What does the entry point read between its last successful
  export lookup and `[E00001AC]`?
- **Hypothesis under test.** The driver inspects the contents of the kernel
  image rather than calling it. Falsified if no read of the image is seen in
  that interval.
- **Related gates and work.** G2, G4 and G1; architecture A1 and any other
  host that does not run Microsoft's kernel image.
- **Method.** The tool of the previous record with one opt-in change (`-x`,
  [`ntvm-text-watch.diff`](ntvm-text-watch.diff)): the synthetic kernel image
  gets a fourth section. The section named `.text` becomes a separate,
  zero-filled, non-executable 32 KiB range whose guest-physical pages have no
  memory slot, so every read of it exits to the host and is logged. The
  export stubs move to a section named `STUBS`. Nothing else changes.
- **Limits.**
  - Everything in the limits of the previous record applies: standalone tool,
    not Wine, not Proton, no Windows reference, one host.
  - The watched range is all zeros. What the driver does when a compare
    succeeds was not observed, and **what it is looking for was not
    determined and was deliberately not probed**: recovering the searched
    bytes through the driver's compare behaviour would be reverse engineering
    by another route.
  - The driver image was not disassembled, unpacked, patched or
    single-stepped. Only reads of host-owned memory were logged.

## Inputs

As in the [previous record](../2026-12-24-vgk-ring0-initialisation/README.md#inputs),
with its `ntvm/` directory plus [`ntvm-text-watch.diff`](ntvm-text-watch.diff)
applied to `ntvm.c` (sha256 in [SHA256SUMS](SHA256SUMS)). Same host, same
`vgk.sys` (sha256 `8ba32cfbc4a07fd41a082344e23e312515ffafef0e568ba72e7d33e83b558f13`).
Windows reference: none.

## Commands

```sh
cd docs/evidence/2026-12-24-vgk-ring0-initialisation/ntvm
patch -p1 < ../../2026-12-24-vgk-kernel-text-scan/ntvm-text-watch.diff
make
mkdir -p sandbox/C/Windows/Logs sandbox/C/Windows/System32/drivers
./ntvm -x -M ci.dll -r sandbox -n vgk /path/to/vgk.sys
```

Four runs, sandbox emptied before each. The full log of run 1 is 42,489
lines (sha256 `04a1f63504833344a727e69e32f8790c4ae18cb10dee10ceb9d8eba4df9d5d80`,
local); [logs/scan.excerpt.log](logs/scan.excerpt.log) keeps the lines around
the start and the end of the scan, and
[logs/scan.summary.txt](logs/scan.summary.txt) the counts of all four runs.

## Observations

Identical in 4 of 4 runs:

1. Up to the last export lookup (`ObFindHandleForObject`) the run is the one
   of the previous record.
2. The driver then reads the kernel image headers: `MZ`, `e_lfanew`, `PE`,
   `SizeOfOptionalHeader`, `NumberOfSections`, and the first section header:
   its 8-byte name (`.text`), its `VirtualAddress` and its `VirtualSize`.
3. It reads the `.text` range one byte at a time, at consecutive offsets from
   `0xd` to `0x7fff`: 32,755 reads, all from one instruction address in the
   driver (`image+0x1431f6`). Every byte read is zero.
4. It then formats `[E00001AC]: 0`, `[E00000B8]`, `[E0000050]: C000007A`,
   tears down and returns `0xC000007A` after 2,623 import calls, as before.

With the unmodified tool (previous record) the same header reads occur. There
`.text` is the 32 KiB of export stubs, which is executable memory and cannot
be watched this way, so the scan itself was not visible (inferred).

## Result

- The hypothesis survived. The entry point performs a linear scan of the
  kernel image's `.text` section and reports a failure when the scan finds
  nothing.
- **Inferred:** this is a search for a byte sequence in the kernel's machine
  code, used to locate something the kernel does not export. The start
  offset (13) and the one-read-per-position pattern over zeros are
  consistent with that. The sequence itself is unknown.
- **Consequence.** This requirement is not an API and not an execution
  context. It is the content of Microsoft's `ntoskrnl.exe` code section.
  Wine's `ntoskrnl.exe` is a different program; so is any synthetic image.
  No amount of API coverage satisfies a search for bytes of the original.
- Stage 3 under Wine is unchanged. **No gate moved.**

## What this means for the project

Stated as a limit, not as a plan:

- A host can make the scan succeed only by containing the searched bytes.
  Doing that with code written to match the driver's search would be
  presenting a fabricated kernel to an integrity component, and getting the
  bytes would require analysing the driver. Both are outside
  [CONTRIBUTING.md](../../../CONTRIBUTING.md).
- What the driver does with a match (call it, read offsets from it, compare
  it) is unknown. Any of those would in turn depend on the internals of the
  real kernel.
- This strengthens the feasibility study's position that the path to League
  on Linux runs through vendor support (G1), not through emulating the
  kernel more closely.
- The work that remains useful regardless: the Wine gaps listed in the
  previous record, which affect any Windows driver.

## Next

1. Windows reference (G0), to confirm on a real kernel that the scan
   succeeds and what the driver calls next.
2. The Wine gaps from the previous record, as fixes with conformance tests.
3. Nothing further on locating or satisfying the scan.
