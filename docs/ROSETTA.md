# Rosetta 2 on the Pi (experimental)

macOS can run Intel (x86_64) apps on the Pi through Apple's Rosetta 2. It works, and it is slow: translated
code runs 8 to 80 times slower than native, depending on the program. It is meant for the odd tool or app that
has no Apple silicon build.

## What it takes

The Cortex-A76 lacks several things Rosetta relies on. Malum supplies them:

| Rosetta needs | The A76 | Malum |
|---|---|---|
| The kernel's x86_64 exec gate (AIDR_EL1 bits) | No Apple bits | The EL2 stub answers AIDR_EL1 reads with the bits the gate checks. On by default; build with `MALUM_EL2_ROSETTA_AIDR=0` to leave it out. |
| FEAT_FlagM / FlagM2 (CFINV, RMIF, SETF8/16, AXFLAG, XAFLAG) | Missing | Emulated in the EL1 shim (`malum-xlate/flagm_emulate.h`) |
| FEAT_FRINTTS, FEAT_JSCVT | Missing | Emulated in the EL1 shim (`malum-xlate/el0_translate.h`), also used by native JavaScriptCore |
| Apple's TSO memory-ordering mode | Missing | Every translated thread runs on CPU 3, so translated threads never run in parallel and can't see each other's reordering |
| Apple IMPDEF registers on translated threads' kernel entry/exit, and AFPCR_EL0 | Missing | Reads return 0 and writes are ignored |

You also need Apple's Rosetta software, which Malum doesn't ship:

1. **The Rosetta runtime**, `/Library/Apple/usr/libexec/oah/`. On a Mac this is the `RosettaUpdateAuto` package that
   `softwareupdate --install-rosetta --agree-to-license` installs. Whether Apple's update server offers it to the Pi
   is untested. Copying `/Library/Apple/usr/libexec/oah` from your own Mac (same or newer macOS) works.
2. **The Rosetta cryptex** (the x86_64 system libraries). It is a disk image inside the macOS IPSW you install from
   (for 27.2.1 / 26B131: `141-12278-177.dmg`). Copy its contents as plain files into
   `/System/Volumes/Preboot/Cryptexes/Rosetta`, so that folder holds `System` and `usr`, as on a Mac.

Then `arch -x86_64 /usr/bin/true` should exit 0, and Intel apps open normally.

AVX/AVX2/FMA are off unless the app runs with `ROSETTA_ADVERTISE_AVX=1` in its environment.

## Tested

On a Pi 5 at 3.1 GHz:

- Command-line tools: `perl`, `python3` (sqlite3, json, re, hashlib, zlib), `bzip2` (four copies at once) and `jq`
  (the Intel-only release build) give output identical to the native tools.
- An AppKit/Core Animation app (the x86_64 slice of a universal binary) opens its window and animates.
- A SIMD test (SSE2, SSE4.2, and with `ROSETTA_ADVERTISE_AVX=1` AVX and AVX2) gives the expected results.
- Node.js 22 (darwin-x64) starts and runs worker threads, but `Buffer.toString('hex')` throws `RangeError`, even
  with `--jitless`. See the first known limit below.
- A TSO litmus suite (message passing, load buffering, store buffering with MFENCE) with 4 pairs of threads:
  0 forbidden outcomes.

## Speed

Wall time for the same job, x86_64 build under Rosetta against the native arm64 build, on the Pi 5 at 3.1 GHz and
on an M1 MacBook Air for comparison (48 MiB of mixed text, 1,000,000-row SQLite script):

| Job | Pi native | Pi x86_64 | Slowdown on the Pi | Slowdown on the M1 |
|---|---|---|---|---|
| gzip | 1.6 s | 13.0 s | 8x | 1.0x |
| sqlite3 | 3.8 s | 184 s | 48x | 1.4x |
| bzip2 | 3.7 s | 297 s | 81x | 1.4x |
| Core Animation app, 200 moving layers | 60 fps | 48 fps | | |

Native code is not affected. Main without these changes and with them, on the same Pi: the same desktop frame rates
(window drag 19.7 / 20.0 fps on screen, a 200-layer animation 58.8 / 60.0 fps in the app), the same app launch times,
JavaScriptCore kernels 4106 / 3964 ms, and `insncheck` matching an M1 on 51 instruction kinds instead of 45.

Almost all of the difference comes from FlagM: Rosetta follows nearly every flag-setting x86 instruction with
CFINV or RMIF, which the A76 traps, so tight loops take an exception every few instructions (about 2.7 million
a second). Patching those sites once instead of trapping on each execution is the planned fix (Tier 2 in
[ARM64E-PI5-TRANSLATION-ARCHITECTURE.md](ARM64E-PI5-TRANSLATION-ARCHITECTURE.md)).

Two pieces of that are in the kernel, both on by default; the boot-arg `malum_flagm_patch` (a bit mask, default
`3`) selects them, and `malum_flagm_patch=0` turns both off:

- `1`: the EL0 synchronous vector emulates the six FlagM instructions itself (`malum-xlate/flagm_fast.S`), before
  XNU saves any state, instead of going through XNU's full exception path to the shim. It does the same for
  FJCVTZS and FRINT32Z/32X/64Z/64X, which JavaScriptCore and V8 use for JavaScript number-to-integer conversions,
  with the shim's own code (`fp_fast_regs` in `malum-xlate/el0_translate.h`).
- `2`: the shim replaces a FlagM instruction by a NOP the first time it traps when the flags it writes are
  overwritten before anything reads them (`malum-xlate/flagm_sites.h`). That decision assumes no flag is passed
  across a call or a return (true of compiled x86-64 and arm64 code); pages user code can write are left alone.
- `3`: both. With `malum_trapstat=1` the vector path is off, so the census still counts every trap; NOPs show up
  as `word` rewrites.

`ioreg -rn RavynPi5Status -w0 | grep -A8 TrapShim` shows what the kernel applied. On the Pi, before the FP
instructions were added to the vector, `3` took gzip to 4.1 s, bzip2 to 63 s and sqlite3 to 23 s (13.0, 297 and
175 s with `0`).

## Known limits

- **Some x86 floating-point code computes wrong values.** Apple's cores have a mode, set through AFPCR_EL0, in
  which scalar floating-point instructions keep the upper half of the destination register, as x86 SSE does.
  Rosetta relies on it, and the A76 doesn't have it, so translated `addsd` and `minsd` (at least) clear the upper
  64 bits of the XMM register where x86 keeps them. `cvtsi2sd`, `sqrtsd` and `cvtss2sd` are correct. Code that
  keeps a value in the upper half across such an instruction gets a wrong result without any error; Node.js 22 is
  one program that breaks, very likely from this. Tests that only look at the low half pass, which is why the SIMD
  test above doesn't catch it. Don't trust numeric results from x86 apps without checking them.
- **One CPU.** All x86 threads of all x86 processes share CPU 3. Multithreaded Intel apps don't scale, and a
  thread that spins waiting for another translated thread holds the CPU until it is preempted.
- **Threads are bound lazily**, at their first trap into the shim. Rosetta code traps within microseconds of
  starting, but a thread that never executes a trapping instruction stays unbound and could, in principle, observe
  another thread's reordering.
- **Real-time x86 threads** (audio I/O threads, for example) are bound to the same CPU as everything else. Audio
  apps under Rosetta may glitch.
- **PF and AF flags read as 0.** Rosetta keeps the x86 parity and adjust flags in Apple-only NZCV bits that the A76
  doesn't have. Code that tests parity after a floating-point compare (`ucomisd` followed by `jp`, a common NaN
  check) takes the wrong branch.
- **MXCSR flush-to-zero / denormals-are-zero** are ignored: writes to AFPCR_EL0 are dropped, so x86 code that turns
  on FTZ/DAZ still gets IEEE denormals.
- No Rosetta for Linux VMs.
