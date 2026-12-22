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

## Scalar SSE: patching the translator

Without this step, translated `addsd`, `mulss`, `minsd`, `cmpltsd`, `roundsd` and similar instructions clear the
upper bits of the XMM register (see the first known limit). Rosetta translates each of them into one AArch64
scalar instruction that writes the XMM register in place (`addsd %xmm1, %xmm0` becomes `fadd d0, d0, d1`). On
Apple's cores Rosetta turns on an alternate FP mode for translated threads (the same thing FEAT_AFP's FPCR.NEP and
FPCR.AH do) in which such instructions keep the rest of the register and follow x86 NaN, min/max and compare rules.
The Cortex-A76 has no such mode, and Rosetta on macOS has no other code path: at startup it requires either
Apple's mode or FEAT_AFP and stops with "Unsupported floating point mode" otherwise.

`malum-xlate/rosetta_nep_patch.py` patches your copy of the two translators. It hooks the function both use to
append each AArch64 instruction word to the translated code, and changes the words that depend on the FP mode into
UNALLOCATED variants with the same register fields: FP 2-source FMUL/FDIV/FADD/FSUB/FMAX/FMIN, FP 1-source
FSQRT/FCVT/FRINT* written in place, and the scalar FCMEQ/FCMGE/FCMGT that `cmpeqsd`/`cmplesd`/`cmpltsd` become.
The translated code keeps its size and layout. On the Pi each marked instruction traps to the EL1 shim, which
computes what an M1 computes (`malum-xlate/nep_emulate.h`); on any other machine it would raise SIGILL, so a
patched Rosetta is only for the Pi. Native code is not affected: the shim only takes the markers from Rosetta
threads.

The same hook fixes x86 PF after `ucomisd`/`comisd`. Rosetta reads PF from NZCV bit 26 (`mrs x24, nzcv` then
`ubfx w24, w24, #26, #1`), an Apple-only bit that is always 0 on the A76, so a NaN compared "equal" to any
number. The patched translator reads bit 28 (V) there instead, and for Rosetta threads the shim's AXFLAG
emulation leaves V set for an unordered compare. Rewritten are only such UBFX words that follow an
`mrs Xn, nzcv` of the same register within 4 instructions, with no instruction writing that register in between.

Copy `/Library/Apple/usr/libexec/oah/libRosettaRuntime` and `/Library/Apple/usr/lib/libRosettaAot.dylib` from the
Pi to a Mac (the patching itself works anywhere Python 3 runs; the signing needs macOS `codesign`) and patch them:

```sh
python3 malum-xlate/rosetta_nep_patch.py --sign libRosettaRuntime     # keeps libRosettaRuntime.nep-orig
python3 malum-xlate/rosetta_nep_patch.py --sign libRosettaAot.dylib
```

`--sign` re-signs the file ad hoc (keeping its identifier) and prints its CDHash. A file patched by the first
version of the script (FP markers only) is upgraded in place; `--check` exits 0 only for the current version. The
Rosetta runtime and `oahd-helper` only load libraries the kernel trusts, so build the next boot image with both
patched files in the TrustCache (add them to any `--extra-bins` list you already pass; the single-module `--trustcache` path ignores
`--extra-bins`, see [malum-xlate/README.md](../malum-xlate/README.md)):

```sh
python3 malum-xlate/malum_pack.py --trustcaches ... --extra-bins libRosettaRuntime,libRosettaAot.dylib
```

Then, on the Pi with SIP off, put the files in place and throw away the translations the old translator made:

```sh
sudo cp libRosettaRuntime /Library/Apple/usr/libexec/oah/libRosettaRuntime.new   # new file, then rename:
sudo mv /Library/Apple/usr/libexec/oah/libRosettaRuntime.new /Library/Apple/usr/libexec/oah/libRosettaRuntime
sudo cp libRosettaAot.dylib /Library/Apple/usr/lib/libRosettaAot.dylib.new          # running x86 programs keep
sudo mv /Library/Apple/usr/lib/libRosettaAot.dylib.new /Library/Apple/usr/lib/libRosettaAot.dylib   # the old one
sudo launchctl kill TERM system/com.apple.oahd
sudo rm -rf /var/db/oah/*
```

Boot the new image before running anything x86: until the CDHashes are in the TrustCache, every x86 program fails
to start.

The patched AOT library also needs a kernel built from this tree. Apple lists the CDHash of every AOT file its own
translator makes for a system binary (`dyld.aot`, the AOT of `/usr/bin/true`, ...) in the static TrustCache, and
AMFI requires the AOT of a trust-cached binary to be listed too. AOT made by the patched library differs, so every
x86 launch failed with `Attachment of code signature supplement failed: 1`. `inject_el1_shim.py` turns that
requirement off (one instruction in `supplementalVnodeCheckSignature`). Such AOT files then need the AMFI
signature that `oahd-helper` gets from the kernel for each file, as the AOT of every non-system x86 program
always has.

`rosetta_nep_patch.py --check FILE` says whether a file is patched. The script finds the emitter by the shape of
its code and refuses, changing nothing, on a Rosetta build where it doesn't match exactly once. To undo, put the
`.nep-orig` files (Apple's originals, which need no TrustCache entry) back the same way and clear `/var/db/oah`
again.

What it does not fix: vector instructions (`addpd`, `minps`, ...) still follow Arm NaN and min/max rules, the few
scalar operations Rosetta computes in a temporary register (`sqrtsd` into another register, `rcpss`, FMA) still
give Arm's default NaN (sign bit clear) for invalid operations, and MXCSR FTZ/DAZ are still ignored. Each marked
instruction costs an exception and a software computation (the shim does the arithmetic with integer
instructions, since it must not use the FP registers), so FP-heavy x86 code gets slower; how much is not measured
yet.

`malum-xlate/insncheck/sselanes.c` tests all of this from the x86 side; `sselanes_m1.txt` and `sselanes_m1_avx.txt`
are its output on an M1 (`./sselanes`, `ROSETTA_ADVERTISE_AVX=1 ./sselanes`). `malum-xlate/insncheck/pfcheck.c` does
the same for PF after FP compares (`pfcheck_m1.txt`, identical to a real x86 CPU). On the Pi, with the patched
translator, expect its `OF=` column to read 1 for unordered compares, and its `int` lines (PF after `test`/`add`)
and the `lahf` AF bit to differ.

## Tested

On a Pi 5 at 3.1 GHz:

- Command-line tools: `perl`, `python3` (sqlite3, json, re, hashlib, zlib), `bzip2` (four copies at once) and `jq`
  (the Intel-only release build) give output identical to the native tools.
- An AppKit/Core Animation app (the x86_64 slice of a universal binary) opens its window and animates.
- A SIMD test (SSE2, SSE4.2, and with `ROSETTA_ADVERTISE_AVX=1` AVX and AVX2) gives the expected results.
- Node.js 22 (darwin-x64) starts and runs worker threads. Without the patched translator `Buffer.toString('hex')`
  throws `RangeError`, even with `--jitless` (see "PF" under Known limits); with it, not yet tested on the Pi.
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

`ioreg -rn MalumPi5Status -w0 | grep -A8 TrapShim` shows what the kernel applied. On the Pi, before the FP
instructions were added to the vector, `3` took gzip to 4.1 s, bzip2 to 63 s and sqlite3 to 23 s (13.0, 297 and
175 s with `0`).

## Known limits

- **Some x86 floating-point code computes wrong values unless the translator is patched.** Apple's cores have a
  mode, set through AFPCR_EL0, in which scalar floating-point instructions keep the upper half of the destination
  register, as x86 SSE does. Rosetta relies on it, and the A76 doesn't have it, so translated `addsd`, `subsd`,
  `mulsd`, `divsd`, `minsd`, `maxsd` (and the `ss` forms), `cmpeqsd`/`cmplesd`/`cmpltsd` and in-place
  `roundsd`/`sqrtsd`/`cvtsd2ss` clear the upper bits of the XMM register where x86 keeps them, and `minsd`/`maxsd`
  with NaN or zero inputs and arithmetic with NaN inputs return Arm's choice instead of x86's. `cvtsi2sd` and
  `sqrtsd`/`cvtss2sd` into a different register are correct. Code that keeps a value in the upper half across such
  an instruction gets a wrong result without any error. The SIMD test above only looks at the low half, which is
  why it passes. See "Scalar SSE: patching the translator" above for the fix and what it leaves.
- **One CPU.** All x86 threads of all x86 processes share CPU 3 (the boot-arg `malum_rosetta_cpu=N` picks another). Multithreaded Intel apps don't scale, and a
  thread that spins waiting for another translated thread holds the CPU until it is preempted.
- **Threads are bound lazily**, at their first trap into the shim. Rosetta code traps within microseconds of
  starting, but a thread that never executes a trapping instruction stays unbound and could, in principle, observe
  another thread's reordering.
- **Real-time x86 threads** (audio I/O threads, for example) are bound to the same CPU as everything else. Audio
  apps under Rosetta may glitch.
- **PF and AF flags.** Rosetta keeps the x86 parity and adjust flags in Apple-only NZCV bits that the A76 doesn't
  have, so with Apple's translator both read as 0. Code that tests parity after a floating-point compare
  (`ucomisd` followed by `jp`, the NaN check compilers and V8 emit) takes the wrong branch: in Node.js 22,
  `Math.trunc(undefined)` gives -2147483648 instead of NaN and `Buffer.toString('hex')` throws `RangeError`. The
  patched translator fixes PF after FP compares. AF still reads 0; PF after integer instructions reads as OF instead
  of 0 (both wrong), and OF reads 1 after an unordered `ucomisd` instead of 0 (compilers don't read it there).
- **MXCSR flush-to-zero / denormals-are-zero** are ignored: writes to AFPCR_EL0 are dropped, so x86 code that turns
  on FTZ/DAZ still gets IEEE denormals.
- No Rosetta for Linux VMs.
