# ntvm

Runs the entry point of a Windows kernel driver at ring 0, in kernel address
space, inside a minimal KVM guest. Experimental research prototype for the
question left open by `erick-dsnk/Proton#7`: is the user-mode execution model
(architecture A1) what makes `vgk.sys` reject its entry under Wine?

The guest has no firmware, no devices and no operating system. The host maps
the driver, builds page tables, a GDT, an IDT, a processor control region and
a synthetic `ntoskrnl.exe` image whose exports are two-instruction stubs that
exit to the host. The host implements a call or stops the run at the first one
it does not implement. The driver image is only relocated and import-bound.
CPUID is passed through exactly as KVM reports it (hypervisor bit set).

## Build and run

    make                      # host program, needs /dev/kvm
    ./build-probe.sh          # probe/probe.sys and probe/threads.sys, MinGW from the pinned Proton SDK
    ./gen-exports.sh <wine>/dlls/ntoskrnl.exe/ntoskrnl.exe.spec > ntoskrnl.exe.exports   # also hal.dll, cng.sys
    ./ntvm probe/probe.sys
    ./ntvm probe/threads.sys
    ./ntvm -w -n vgk /path/to/vgk.sys                    # -w logs accesses to host-supplied structures and MSRs
    ./ntvm -M ci.dll -r <sandbox-dir> -n vgk /path/to/vgk.sys

Options: `-l 0|1|2` what `KPCR.LockArray` entries point at (inside the kernel
image, null, outside any image); `-r dir` host directory that stands for the
guest volumes (`dir/C/Windows/...`), without it file calls stop the run;
`-M name` one more synthetic module (its exports from `name.exports`);
`-t ms` time limit; `-q`/`-v` verbosity.

Exit codes: 0 entry returned success, 1 entry returned a failure status,
3 stopped at an unimplemented call, 4 timeout, 5 CPU exception, 6 other stop.

## Results, 24 December 2026

Host: Fedora 44, kernel 7.2.13-200.fc44.x86_64, AMD Ryzen 5 4600G, KVM (SVM).
`vgk.sys` 1.19.1.18, sha256 `8ba32cfb…58f13`, unmodified, never redistributed.
Logs: `../logs/` and the earlier record, with `SHA256SUMS`.

1. **Probe driver** (`probe/probe.c`): all 11 checks pass — CPL 0, code, stack,
   driver object, registry path, pool, export and `gs` region above
   `MmHighestUserAddress`, `cr0`/`efer` readable. Returns `STATUS_SUCCESS`.
2. **`vgk.sys` no longer returns `0xD4494E49`** when the kernel image can be
   found. Observed order (black box, accesses to our own structures only):
   - reads `SharedUserData+0x320` and `+0x4` (as under Wine);
   - reads `KPCR.Self` (`gs:[0x18]`), then `KPCR+0x28` (`LockArray`, public
     symbols), then `LockArray+0x68` (entry 6, `Lock`), giving a pointer P;
   - calls `RtlPcToFileHeader(P+8)` — the first import call ever observed from
     this entry point;
   - parses the returned image: `MZ`, `PE`, optional header, export directory;
     looks up `ExAllocatePoolWithTag` and `ExFreePoolWithTag` by export table;
   - allocates pool (tag `Stub`), stores stage numbers at P+0xc and a block at
     P+0x10..0x28, then starts ordinary initialisation:
     `RtlDuplicateUnicodeString(RegistryPath)`, `ExSystemTimeToLocalTime`, …
3. **Control** (`-l 2`): same run with P pointing outside any image.
   `RtlPcToFileHeader` returns NULL, the driver stores `0xE0000135` at P+8 and
   `'0ini'` at P+0xc and returns `0xD4494E49` — the code seen under Wine.
4. With `LockArray` or P null and no exception dispatcher, the entry faults
   reading address `0x68` / writing `0xc` (`-l 1`).

Inference (not proven): under Wine `gs` is the TEB, so the same chain cannot
reach a kernel image and the entry takes the `0xD4494E49` path. The rejection
is a consequence of the missing kernel execution context, not of a missing
API.

### Second pass, same day: 2,623 calls into the entry point

With real implementations for what the driver calls (time, formatted output,
pool, MDLs, locks, events, timers, system threads with a round-robin
scheduler, a sandboxed file backend, loaded-module queries,
`KeIpiGenericCall`), `DriverEntry` runs to a clean, self-reported failure:

1. Creates `\??\C:\Windows\Logs\vgk_<date>.log` and
   `\??\C:\Windows\vgkbootstatus.dat` (in the sandbox) and logs its own
   version and the OS version it sees (`10 ; 0 ; 19045`, from our shared data).
2. Starts its trace subsystem: pool, spin locks, an MDL over a 4 MiB buffer, a
   system thread. The thread asks `MmGetSystemRoutineAddress` for
   `KeSetActualBasePriorityThread` and calls the result **without a NULL
   check** (Wine does not export it).
3. `KeIpiGenericCall`, then `ZwQuerySystemInformation(SystemModuleInformationEx)`
   three times. Read pattern of the answer (watched): takes entry 0 as the
   kernel; looks for a file name that matches `ci.dll`; looks for `cng.sys`.
   Without a `ci.dll` module it fails here.
4. Walks export tables itself (binary search, calling our `strcmp`): 245 names
   — 208 in `ntoskrnl.exe`, 4 in `ci.dll` (`CiCheckSignedFile`,
   `CiFreePolicyInfo`, `CiValidateFileObject`, `CiVerifyHashInCatalog`),
   5 in `cng.sys`, and 28 looked up in `ntoskrnl.exe` that Wine's spec for it
   does not have (3 of them Wine exports only from `hal.dll`). With
   `KeSetActualBasePriorityThread` that is 29 names, kept in
   `ntoskrnl.exe.extra.exports`. Any missing name ends the entry with
   `STATUS_PROCEDURE_NOT_FOUND` (`0xC000007A`).
5. With every name present it logs `[E00001AC]: 0`, then `[E00000B8]`,
   `[E0000050]: C000007A`, tears down (stops its thread, frees, closes its
   log) and returns `0xC000007A`. **No call into the host happens between the
   last successful lookup and `E00001AC`.**

Hypothesis for step 5 (not verified): the driver inspects what it resolved —
the bytes of an exported function, or a data export such as
`HalPrivateDispatchTable` — and our two-instruction stubs and zero-filled
tables do not contain what it expects.

Findings that apply to Wine as it is (independent of ntvm):

- Wine's `SystemModuleInformationEx` returns three fake modules at made-up
  addresses; the driver uses entry 0 as the kernel base and looks for
  `ci.dll` and `cng.sys`.
- 29 exports the driver needs are absent from the `ntoskrnl.exe` spec file;
  36 more are `stub`. Several data exports are declared as function stubs
  (`KdDebuggerNotPresent`, `KdEnteredDebugger`, `MmUserProbeAddress`,
  `MmSectionObjectType`, `HalDispatchTable`, `HalPrivateDispatchTable`).
- There is no `ci.dll`. Its four functions verify signatures; they must not
  be stubbed to report success.

## Assumptions and limits

- No Windows reference. What `LockArray[6].Lock` points at on Windows is an
  assumption (a lock in the kernel image's data); the driver writes at P+0xc
  onward, so the real target must be understood before this is modelled.
- No exception dispatch, no interrupts, one processor, IRQL not modelled, pool
  is a bump allocator that never frees. One processor; threads are scheduled
  round-robin with tick preemption below DISPATCH_LEVEL; priorities, APCs,
  DPC delivery and reference counts are not modelled. About 90 calls are
  implemented (see the `impls` table in `ntvm.c`); the rest stop the run.
- `ci.dll` export names come from public knowledge, not from a reference.
- The hypervisor is not hidden and must not be. Nothing here addresses Riot's
  server-side acceptance (G1).
- No disassembly or patching of vendor code; only calls, accesses to
  structures we supply, MSR accesses and fault addresses are logged.

## Plan

1. Done — ring-0 host, probe driver, access watch.
2. Done — the entry proceeds past the early rejection.
3. Done — scheduler, files, MDLs, modules; the entry runs 2,623 calls to a
   self-reported `0xC000007A`.
4. Next — find what step 5 inspects, black box: vary one thing at a time
   (stub shape, table contents) and watch the reported detail value; do not
   read the driver's code.
5. Exception dispatch in the guest (`__C_specific_handler`, unwinding).
6. Windows reference for the KPCR chain, the module list and the probe (G0).
7. Bridge to Wine's `ntoskrnl.exe` instead of growing this reimplementation;
   upstream the Wine findings above as separate small PRs.
