# Mesa Canary Bump Runbook

Project Malum builds Mesa's Gallium `v3d` driver and NIR/V3D compiler from an **exact pinned 40-character commit SHA** stored in `malum-metal/drm-xnu/MESA_CANARY_SHA`.

- **Current pinned SHA:** `5cc155866d44287fcbdc43ba73a8ee4caf8bd30b` (`27.0.0-devel`)
- **Policy:** Never float on `main`, `HEAD`, or a moving branch/tag. Both `scripts/build_mesa.sh` and `malum-metal/drm-xnu/build_mesa_macos.sh` reject floating refs.

## How to Bump the Mesa Pin

1. **Fetch upstream `main` in your local Mesa checkout** (outside the Project Malum repo) and pick the target 40-character commit SHA:
   ```bash
   git -C "$MESA_SRC" fetch origin main
   NEW_SHA="$(git -C "$MESA_SRC" rev-parse origin/main)"
   ```

2. **Inspect upstream V3D, Broadcom, and NIR deltas** between the current pin and `$NEW_SHA`:
   ```bash
   OLD_SHA="$(bash scripts/build_mesa.sh --print-pin)"
   git -C "$MESA_SRC" log --oneline "${OLD_SHA}..${NEW_SHA}" -- \
       src/broadcom src/gallium/drivers/v3d src/compiler/nir src/util/register_allocate.c
   ```
   Check specifically for v3d 7.1 fixes, TFU/CSD changes, NIR/compiler compile-time changes, and anything that makes one of our local patches obsolete.

3. **Check and rebase our patch series** (`malum-metal/drm-xnu/mesa-patches/*.patch`), keeping one patch per concern:
   ```bash
   bash scripts/build_mesa.sh --sha "$NEW_SHA" --mesa-src "$MESA_SRC" --check-patches
   ```
   - If upstream made a patch obsolete, drop it rather than forcing it and document why in `docs/MESA_CANARY.md`.
   - If a patch needs context updates, rebase cleanly onto `$NEW_SHA` and re-export with `git format-patch` or `git diff`, preserving sequential `0001..NNNN` numbering.

4. **Cross-build for arm64 macOS** using your local macOS SDK (`MACOS_SDK`) and scratch work dir (`WORK`):
   ```bash
   bash scripts/build_mesa.sh \
       --sha "$NEW_SHA" \
       --mesa-src "$MESA_SRC" \
       --macos-sdk "$MACOS_SDK" \
       --work "$WORK"
   ```
   Verify `$WORK/out/gallium_tri` links as a 64-bit arm64 Mach-O executable.

5. **Update the pin and documentation:**
   - Write `$NEW_SHA` to `malum-metal/drm-xnu/MESA_CANARY_SHA`.
   - Update `docs/MESA_BUMP.md` and `docs/MESA_CANARY.md` with `$NEW_SHA`, dropped/refreshed patches, and upstream V3D/NIR highlights.

6. **Run host verification:**
   ```bash
   python3 scripts/canary_m0_harness.py validate-pin
   bash scripts/check.sh
   ```

7. **Run the Milestone M0 Pi 5 gate** before opening a PR:
   - Run `gallium_tri` and `gpu_test` on the Pi 5.
   - Capture before/after desktop screenshots of the same scene and verify pixel identity with:
     ```bash
     python3 scripts/canary_m0_harness.py check-screenshots --before before.ppm --after after.ppm
     ```
   - Measure before/after shader compile times (including `PRGBA_Xghfc` / `fixed_frag_lph_cpf`) and check with:
     ```bash
     python3 scripts/canary_m0_harness.py check-compile-budget --before before.json --after after.json
     ```
   - Validate the complete M0 gate manifest with:
     ```bash
     python3 scripts/canary_m0_harness.py check-gate --manifest m0_gate.json
     ```
