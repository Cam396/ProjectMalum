# `malum-air2v3d` — Apple Metal AIR → Mesa NIR → Broadcom V3D 7.1.7 QPU Shader Compiler

`malum-air2v3d` translates Apple Intermediate Representation (**AIR** — LLVM bitcode inside macOS `.metallib` archives) into **Mesa NIR** and compiles it via Mesa's Broadcom **V3D 7.1.7** backend into native 64-bit **VideoCore VII QPU machine code**.

## Verified Capabilities

- **33 / 33 (100%)** stock macOS 27 `SkyLightShaders.air64.metallib` shaders compiled cleanly to V3D 7.1.7 QPU instructions at **4× thread occupancy** with **0 register spills**.
- Supports Vertex (`VS` + Coordinate Shader), Fragment (`FS` with `PIPE_LOGICOP_COPY` and `BGRA` R/B swap), and Compute (`CS` for CSD) stages.
- Supports AIR 2.9 function constants (`[[function_constant(N)]]`), TMU texture sampling (`air.sample_texture_2d`), UBO/SSBO buffer reflection, and full QPU disassembly output.

## Building & Testing

```bash
./malum-air2v3d/build_air2v3d.sh
/home/cam/air2v3d-build/test_air2v3d
```
