# 2026-12-24 — which inputs the unmodified vgk.sys entry point uses before it returns

Status: completed. Claim label: Observed, except where a line says otherwise.

This record follows the [first full build and driver-entry record](../2026-10-13-first-proton-build-and-vgk-entry/README.md).
That run established that `DriverEntry` of the unmodified Vanguard 1.19.1.18
driver returns `0xD4494E49` before it calls any *unimplemented* import. It
left open whether the entry point calls implemented imports, reads the objects
Wine passes to it, or reads data exports.

This record closes those three questions for one host. The answer to each is
no.

## Question and scope

- **Question.** Between the call of `DriverEntry` and its return, which of the
  inputs that Wine supplies does the unmodified `vgk.sys` use?
  1. imported functions, implemented or not;
  2. its `DRIVER_OBJECT`, its registry path and the loader entry behind
     `DriverSection`;
  3. the five data exports it imports from `ntoskrnl.exe`.
- **Hypothesis under test.** A wrong value in something Wine supplies (a field,
  a data export, an emulated read) causes the early return. If the entry point
  uses none of these, the hypothesis is false for all of them at once.
- **Related gates and work.** G2 and G4; outcome stage 3 in
  [TESTING.md](../../TESTING.md#record-distinct-outcomes); "Next" items 1 to 3
  of the 13 October record; [erick-dsnk/Proton#6](https://github.com/erick-dsnk/Proton/issues/6);
  [erick-dsnk/wine#3](https://github.com/erick-dsnk/wine/pull/3).
- **Controls.**
  - Baseline: the same run on unpatched Wine `main`.
  - Positive control for call tracing: a builtin driver's entry point in the
    same log.
  - Positive controls for the access watch: the same watch applied to the
    builtin `winebus` driver, and one read made by `ntoskrnl.exe` itself in
    every watched run.
- **Limits.**
  - Wine-only x64 build. This is **not** a full Proton build and not a Steam
    session.
  - No Riot Client, no account, no network. The driver is registered and
    started as a kernel service by hand. Nothing after driver entry was
    attempted.
  - One host. No Windows reference (G0/E00). i386 not built.
  - Only behaviour visible from outside the driver was recorded: Wine's own
    trace channels and access faults on memory that Wine owns. The driver image
    was not disassembled, unpacked, patched or single-stepped.

## Inputs

| Input | Exact value |
|---|---|
| Proton SHA | `7d91754fbea7e624303afd5396aac86e12b95835`. The `wine` gitlink is not used; Wine was built from the three commits below. |
| Wine, baseline | `4961ec28ba2d8cc9d9f20e5bb69041c5e319634a` (erick-dsnk/wine `main`) |
| Wine, fixes | `802de8e43138e661e7f8d42d0837f373850c16e3`, the head of [erick-dsnk/wine#3](https://github.com/erick-dsnk/wine/pull/3): zero-extension of emulated 32-bit shared-data reads, and `KeNumberProcessors` / `MmHighestUserAddress` as data exports |
| Wine, diagnostic | `9ec811f365dde5470c9c301fe7647074774f6644`, branch [`diag/driver-entry-watch`](https://github.com/felixfrancia27/wine/tree/diag/driver-entry-watch) on felixfrancia27/wine: the fixes plus the access watch. The exact difference from the fixes commit is [`wine-driver-entry-watch.diff`](wine-driver-entry-watch.diff) (sha256 in [SHA256SUMS](SHA256SUMS)). Not proposed for merging. |
| SDK | `registry.gitlab.steamos.cloud/proton/steamrt4/sdk/x86_64@sha256:97526b794ce1a9bed5f891084462260b3a02399569f7438a3a57b5a253001db9`: gcc 14.2.0-19, `x86_64-w64-mingw32-gcc` 14-win32 |
| Build | The [isolated x64 Wine conformance build](../../BUILDING.md#isolated-x64-wine-conformance-build), `configure --enable-win64`. Between the three source states only `dlls/ntoskrnl.exe` and its tests were rebuilt; no other file differs. |
| Host | Fedora 44, kernel `7.2.13-200.fc44.x86_64`, x86_64, AMD Ryzen 5 4600G (12 logical processors), rootless podman 5.8.9, SELinux enforcing. Secure Boot and TPM state were not recorded; nothing in this experiment reads them. |
| Runtime | The SDK container, `--network=none`, a fresh prefix per run, `WINEARCH=win64`, `WINEDLLOVERRIDES=mscoree,mshtml=`. All fork options unset. |
| Vendor | Public Vanguard installer 1.19.1.18 from the URL in the [feasibility study](../../vanguard-linux-feasibility.md#23-vendor-package), retrieved 2026-12-24: 143,832,456 bytes, sha256 `6aa37a069b776377de1e8029c1f93988010c18d3c1cf0f0ef5d58c15e3bf6cc9`. The installer differs from the frozen one in size and hash. The `vgk.sys` extracted from it with 7-Zip is **identical** to the frozen audit: sha256 `8ba32cfbc4a07fd41a082344e23e312515ffafef0e568ba72e7d33e83b558f13`. So is `vgc.exe` (`c8f330a7…7c51`), which was not run. |
| Windows reference | None |

## Commands and artifacts

[`vgk-entry.sh`](vgk-entry.sh) is the runner. It starts the SDK container
without network, creates a fresh prefix, copies `vgk.sys` to
`C:\Program Files\Riot Vanguard`, registers it with
`sc create vgk type= kernel start= demand binPath= …`, runs `net start vgk`
and stops the prefix. It then cuts the driver-entry window out of the log: the
lines of the thread that loads `vgk.sys`, from the load request to the result.

```bash
# $VANGUARD_BUILD as in docs/BUILDING.md; $VGK_DIR holds the extracted vgk.sys.
# After each checkout: refresh wine-src, rebuild dlls/ntoskrnl.exe and its tests.

git -C wine checkout 4961ec28ba
./vgk-entry.sh base

git -C wine checkout 802de8e431
./vgk-entry.sh pr1
./vgk-entry.sh pr2
./vgk-entry.sh pr3
WINEDEBUG_CHANNELS='+pid,+tid,+seh,+loaddll,warn+module,+ntoskrnl,+int,+relay' \
  ./vgk-entry.sh relay

git -C wine checkout 9ec811f365
WATCH=vgk     ./vgk-entry.sh watch
WATCH=winebus ./vgk-entry.sh control
```

The default channels are
`+timestamp,+pid,+tid,+seh,+loaddll,warn+module,+service,+ntoskrnl,+plugplay,+int`.
Every run ended with `net start` exit 1 and container exit 0. There were no
excluded attempts among the seven recorded runs. Earlier exploratory runs on
uncommitted source gave the same results and are not used here.

The runner uses `podman run --userns=keep-id --security-opt label=disable`.
`CONTAINER_ENGINE` and `CONTAINER_OPTS` replace both for Docker.

### The access watch

With `WINE_DRIVER_ENTRY_WATCH=<driver name>` in the service environment, the
diagnostic build changes what `init_driver` does around the entry call:

- `DriverEntry` receives copies of its `DRIVER_OBJECT` (with the driver
  extension and Wine's object header), its registry path (the
  `UNICODE_STRING` and its characters) and the loader entry. Each copy is
  alone on a page with no access rights.
- The five data exports the driver imports are placed in a section of their
  own in `ntoskrnl.exe`, which is made inaccessible for the same interval:
  `KeNumberProcessors`, `MmHighestUserAddress`, `IoFileObjectType`,
  `PsThreadType`, `ExEventObjectType`.
- Each access faults. The handler records the page, the offset, the direction
  and the origin, opens the page, lets that one instruction run with the trap
  flag, and closes the page again.
- Right after arming the watch, `ntoskrnl.exe` reads `KeNumberProcessors`
  once. That read must appear in every report.

The watch covers reads and writes of those pages by any code on the calling
thread. It does not cover the pointer values passed in `rcx` and `rdx`, which
the callee can inspect without touching memory.

Services do not inherit the shell environment, so the runner sets the variable
under `HKLM\System\CurrentControlSet\Control\Session Manager\Environment`
before the prefix restarts.

### Artifacts

Committed, all without account or host identifiers:

| Artifact | Content |
|---|---|
| [`logs/base.summary.txt`](logs/base.summary.txt), [`pr1`](logs/pr1.summary.txt), [`pr2`](logs/pr2.summary.txt), [`pr3`](logs/pr3.summary.txt), [`relay`](logs/relay.summary.txt), [`watch`](logs/watch.summary.txt), [`control`](logs/control.summary.txt) | Runner summary of each run, including the sha256 of its full log |
| [`logs/base.excerpt.log`](logs/base.excerpt.log), [`logs/pr1.excerpt.log`](logs/pr1.excerpt.log), [`logs/watch.excerpt.log`](logs/watch.excerpt.log) | The complete driver-entry window, unfiltered apart from the removed timestamps |
| [`logs/relay.excerpt.log`](logs/relay.excerpt.log) | Every line between `Call driver init` and `Ret  driver init` for `vgk` |
| [`logs/relay-control.excerpt.log`](logs/relay-control.excerpt.log) | The same interval for the builtin `winebus` driver in the same log |
| [`wine-driver-entry-watch.diff`](wine-driver-entry-watch.diff), [`vgk-entry.sh`](vgk-entry.sh) | The diagnostic source and the runner |
| [`SHA256SUMS`](SHA256SUMS) | Hashes of the committed files |

The seven full logs (200 kB to 17 MB) are retained locally. Their sha256
values are the last line of each summary. They contain no account data and
can be provided on request.

## Results

### Outcome of every run

| Run | Wine | `DriverEntry` status | Exceptions in the window | Emulated shared-data reads |
|---|---|---|---|---|
| `base` | `4961ec28ba` | `d4494e49` | 2 × `c0000005` | `+0x320`, `+0x4` |
| `pr1`, `pr2`, `pr3` | `802de8e431` | `d4494e49` (3 of 3) | 2 × `c0000005` | `+0x320`, `+0x4` |
| `relay` | `802de8e431` | `d4494e49` | 2 × `c0000005` | `+0x320`, `+0x4` |
| `watch` | `9ec811f365` | `d4494e49` | 3 × `c0000005`, 1 × `80000004` | `+0x320`, `+0x4` |
| `control` (`vgk` unwatched) | `9ec811f365` | `d4494e49` | 2 × `c0000005` | `+0x320`, `+0x4` |

- The two reads fault at image offsets `0x64810A4` and `0x64817F7` in all
  seven runs. These are the offsets of the 13 October record, which used a
  different host, CPU, distribution and kernel.
- All 14 K01–K06 imports are reported unresolved at load in every run, as on
  13 October.
- No privileged-instruction (`c0000096`) or illegal-instruction (`c000001d`)
  exception occurs in the window. Both register dumps show `cs=0033 ss=002b`.
- The extra exceptions in `watch` are the built-in control read and its single
  step.

### 1. The Wine fixes do not change the result

`base` shows the zero-extension divergence of the 13 October record: after the
emulated read of offset `0x4`, `r9` is `814b390701000000`. With the fix
(`pr1`), `r9` is `0000000001000000`, as on a real processor. `DriverEntry`
returns `d4494e49` either way.

The fixes commit also turns `KeNumberProcessors` and `MmHighestUserAddress`
from function stubs into data. On the baseline a driver reads `72` and
`0xBD0D8D4828EC8348` there; with the fix it reads `12` and
`0x00007FFFFFFEFFFF`. The result is again unchanged, and result 3 shows why.

The generic conformance comparison for these fixes is in
[erick-dsnk/wine#3](https://github.com/erick-dsnk/wine/pull/3): 21 failures
before and after, with identical failure lines.

### 2. The entry point calls no imported function

`+relay` logs each call into a builtin module together with its return
address. [`logs/relay.excerpt.log`](logs/relay.excerpt.log) holds all 38 lines
between the entry call and its return:

- the two access violations and their emulation;
- one `KERNEL32.IsBadStringPtrW` call whose return address `0x6ffffe1f8e45` is
  inside `ntoskrnl.exe`. It belongs to the trace statement that prints the
  return;
- no call whose return address lies in the driver image
  (`0x100300000`–`0x106AF2000`).

Positive control: in the same log, `+relay` records 400 calls to
`ntoskrnl.exe` exports from other drivers, and the `winebus` entry interval
([`logs/relay-control.excerpt.log`](logs/relay-control.excerpt.log)) shows
calls returning into that driver's image.

This extends the 13 October finding from "no unimplemented import" to **no
import at all**. It removes the Unknown recorded there for `Zw*` aliases,
Rtl and CRT routines and untraced `ntoskrnl.exe` functions.

Not covered: a call that bypasses the export tables, and instructions that
neither fault nor call, such as `cpuid` or `rdtsc`. Their use is Unknown.

### 3. The entry point reads none of the objects or data exports

| Watched region | `vgk` | `winebus` control |
|---|---:|---:|
| `DRIVER_OBJECT`, extension and object header | 0 | 5 |
| Registry path (`UNICODE_STRING` and characters) | 0 | 180 |
| Loader entry (`DriverSection`) | 0 | 0 |
| Data exports | 0 by the driver; 1 control read | 0 by the driver; 1 control read |
| Total reported | 1 | 186 |

- `vgk`: `DriverEntry returned d4494e49; 1 accesses, 1 distinct, 0 dropped`.
  The single access is `DataExports+0x18` (`KeNumberProcessors`) read from
  `0x6FFFFE1E9981`, which is `ntoskrnl.exe`: the built-in control.
- `winebus`: 186 accesses, of which 185 come from the driver or from code it
  calls (61 of them from outside its image). The watch therefore reports accesses to the object and to the
  registry path when they happen. No access to the loader entry or to the data
  exports by a driver was observed in either run, so for those two regions the
  only positive evidence that the watch works is the mechanism they share with
  the other regions and, for the data exports, the control read.
- The watch did not change the outcome: `watch` returns the same status with
  the same two shared-data reads at the same offsets.

## Conclusion and next action

**Established**

- On this host the unmodified `vgk.sys` 1.19.1.18 returns `0xD4494E49` from
  `DriverEntry` in 7 of 7 fresh-prefix runs, across three Wine source states.
  With the 13 October run and the same image offsets, the early return looks
  deterministic. A Wine-only build without Steam, Riot Client or account
  reproduces it in about a minute.
- Before it returns, the entry point uses nothing that Wine hands to it:
  - it calls no imported function;
  - it does not read or write its `DRIVER_OBJECT`, its registry path or its
    loader entry;
  - it does not read the data exports it imports.
- What it does that Wine can see is two reads of the kernel alias of the
  shared user data page, `TickCount` and `TickCountMultiplier`.
- Correcting the emulated 32-bit read and the two stubbed data exports does
  not change the result. Those remain genuine generic defects, fixed in
  erick-dsnk/wine#3.
- Stage 3 is unchanged: an observed early rejection. No gate moved.

**Consequence (design inference, not an observation)**

The hypothesis that a wrong value supplied by Wine causes the return is false
for every supplied input that was watched. What remains is what code can learn
without a call and without touching those objects:

- the two shared-data values, which are Wine's real tick count and a constant;
- the values of its arguments and of its own code and stack addresses. All of
  them are in the lower half of the address space here: image at
  `0x100300000`, stack near `0xb1f000`, objects near `0x34e000`;
- processor state readable without a fault: the code runs at CPL 3 with
  `cs=0x33`, and `gs` addresses the TEB;
- instructions such as `cpuid` and `rdtsc`;
- the bytes of its own image.

This record does not establish which of these, if any, the driver uses. It
makes no claim about Vanguard's internal checks. Deciding between them would
require tracing the driver's own instructions, which is outside the project
scope.

The list is the A1 execution model itself rather than a missing API. That is
consistent with G2 being the first gate, and it weakens the case for more
`ntoskrnl.exe` export work as a way to advance stage 3.

**Not established**

- What a Windows reference does (G0/E00).
- Whether any opt-in fork mode changes the result. None of them changes the
  CPL, the address-space half or the thread that runs the entry point.
- Anything about `vgc.exe`, the session verifier or gameplay (G1, G5).

**Next**, all without Riot software unless stated:

1. Add a benign probe to the generic test driver that records the call-free
   observables listed above (segment selectors, the address-space half of the
   image, stack and arguments, the `gs` base, what `cpuid` reports) under the
   default and managed modes. This is "Next" item 1 of the 13 October record
   and gives the Windows reference a concrete list to compare.
2. Run that probe on ordinary Windows.
3. Decide with the [architecture-decision template](../architecture-decision-template.md)
   whether A1 can make each divergent observable truthful. If it cannot for one
   that a kernel driver may legitimately rely on, record that as the reason to
   evaluate a different execution model before more export work.
4. Rerun `vgk-entry.sh` only when a change alters one of those observables.

## References

- [First full build and driver-entry record](../2026-10-13-first-proton-build-and-vgk-entry/README.md):
  the full-session observation this record narrows.
- [Feasibility study](../../vanguard-linux-feasibility.md): frozen hashes, the
  K01–K29 audit and architectures A1–A6.
- [Implementation register](../../vanguard-implementation-progress.md) and
  [ROADMAP](../../ROADMAP.md): gates G0–G6.
- [erick-dsnk/wine#3](https://github.com/erick-dsnk/wine/pull/3) and
  [erick-dsnk/Proton#6](https://github.com/erick-dsnk/Proton/issues/6).
- Intel SDM Vol. 1, §3.4.1.1, for the zero-extension rule (accessed
  2026-12-24).
