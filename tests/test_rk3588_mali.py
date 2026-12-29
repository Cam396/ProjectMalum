# SPDX-License-Identifier: MIT
"""Host models for the experimental Mali driver and macOS Panfrost bridge."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "drivers/experimental/rk3588"
METAL = DRIVER / "metal"


def clean_env():
    return {k: v for k, v in os.environ.items() if k != "CPPFLAGS"}


class TestMali(unittest.TestCase):
    def test_models(self):
        with tempfile.TemporaryDirectory() as td:
            for name in ("mali_sync_test", "scanout_driver", "mali_queue_driver"):
                source = ROOT / f"tests/rk3588_{name}.cpp"
                exe = Path(td) / name
                for flags in (["-O0", "-g"], ["-O2", "-DNDEBUG"], ["-O1", "-fsanitize=address,undefined"]):
                    with self.subTest(name=name, flags=flags):
                        subprocess.run(["clang++", "-std=c++20", "-pthread", "-Wall", "-Wextra", "-Werror",
                                        *flags, f"-I{DRIVER}", f"-I{ROOT / 'core/kext'}", str(source), "-o", str(exe)],
                                       env=clean_env(), check=True)
                        subprocess.run([str(exe)], env=clean_env(), check=True, timeout=60)

    def test_mali_gallium_unified_backend_end_to_end(self) -> None:
        mali_out = ROOT / "build/graphics/out-mali"
        pan_lib = mali_out / "lib/libmalum_panfrost.a"
        if not pan_lib.is_file() or not (mali_out / "panfrost.flags").is_file():
            self.skipTest("libmalum_panfrost.a not built")
        llvm_cfg = os.environ.get("LLVM_CONFIG", shutil.which("llvm-config") or "")
        if not Path(llvm_cfg).is_file():
            self.skipTest("llvm-config not found")

        sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
        llvm_inc = subprocess.check_output([llvm_cfg, "--includedir"], text=True).strip()
        llvm_libdir = subprocess.check_output([llvm_cfg, "--libdir"], text=True).strip()
        llvm_static = subprocess.check_output(
            [
                llvm_cfg, "--link-static", "--libs",
                "core", "bitreader", "ipo", "instcombine", "scalaropts", "transformutils", "analysis", "target",
            ],
            text=True,
        ).split()

        sys_flags: list[str] = []
        sys_flags.extend(["-isystem", str(mali_out / "mesa-src/src/panfrost/shared")])
        for tok in (mali_out / "panfrost.flags").read_text().split():
            if tok.startswith("-I"):
                sys_flags.extend(["-isystem", tok[2:]])
            else:
                sys_flags.append(tok)
        pan_defs = (mali_out / "panfrost.defs").read_text().split()
        pan_libs = (mali_out / "panfrost.libs").read_text().split()

        metal_src = r"""
#include <metal_stdlib>
using namespace metal;
struct VIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };
struct VOut { float4 pos [[position]]; float2 uv; };
vertex VOut vs_main(VIn in [[stage_in]]) {
    VOut o; o.pos = float4(in.pos, 0.0, 1.0); o.uv = in.uv; return o;
}
fragment float4 fs_tex(VOut in [[stage_in]], constant float4 &tint [[buffer(0)]],
                       texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    constexpr sampler cs(address::clamp_to_edge, filter::linear);
    return t.sample(s, in.uv) * 0.5 + t.sample(cs, in.uv) * tint * 0.5;
}
fragment float4 fs_fbfetch(VOut in [[stage_in]], float4 dst [[color(0)]]) {
    return dst * 0.5 + float4(in.uv, 0.0, 1.0) * 0.5;
}
fragment float4 fs_builtins(VOut in [[stage_in]], float2 pc [[point_coord]], bool front [[front_facing]]) {
    return float4(in.pos.xy * in.pos.w + in.uv, front ? pc : float2(in.pos.z));
}
vertex VOut vs_ids(ushort vid [[vertex_id]], ushort inst [[instance_id]], ushort bv [[base_vertex]],
                   ushort bi [[base_instance]]) {
    VOut o; float x;
    switch (vid & 3) { case 0: case 2: x = -1.0; break; default: x = 1.0; }
    o.pos = float4(x, inst == 2 ? 1.0 : -1.0, bv == 3 ? 0.5 : 0.0, 1.0); o.uv = bi == 5 ? 1.0 : 0.0; return o;
}
kernel void cs_levels(texture2d<float, access::write> t [[texture(3)]], constant uint &level [[buffer(0)]],
                      uint2 at [[thread_position_in_grid]]) {
    t.write(float4(0.25), at, 0); t.write(float4(0.5), at, 1); t.write(float4(1.0), at, level);
}
struct Pixel { half4 color; };
kernel void cs_block(imageblock<Pixel> block, texture2d<half, access::write> t [[texture(2)]],
                     ushort2 at [[thread_position_in_threadgroup]], ushort i [[thread_index_in_threadgroup]],
                     uint2 group [[threadgroup_position_in_grid]]) {
    threadgroup_imageblock Pixel *p = block.data(at);
    p->color = half4(at.x, at.y, 0, 1);
    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
    if (i == 0) t.write(block.slice(p->color), group * 16, 1);
}
"""
        mali_dir = METAL
        gen_air_objc = r"""
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
@interface NSObject (MalumBitcode)
- (NSData *)bitcodeData;
@end
int main(int argc, char **argv) {
    @autoreleasepool {
        NSError *err = nil;
        NSString *src = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:&err];
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "no MTLDevice on host\n"); return 2; }
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) { fprintf(stderr, "compile failed: %s\n", [[err description] UTF8String]); return 1; }
        for (int i = 2; i + 1 < argc; i += 2) {
            id<MTLFunction> fn = [lib newFunctionWithName:@(argv[i])];
            NSData *bc = fn ? [(id)fn bitcodeData] : nil;
            if (!bc || ![bc writeToFile:@(argv[i + 1]) atomically:YES]) {
                fprintf(stderr, "missing bitcode for %s\n", argv[i]); return 1;
            }
        }
    }
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            msl = tdp / "gfx_test.metal"
            gen_m = tdp / "gen_air.m"
            gen_exe = tdp / "gen_air"
            vs_air = tdp / "vs_main.air"
            fs_tex_air = tdp / "fs_tex.air"
            fs_fb_air = tdp / "fs_fbfetch.air"
            fs_builtins_air = tdp / "fs_builtins.air"
            vs_ids_air = tdp / "vs_ids.air"
            cs_levels_air = tdp / "cs_levels.air"
            cs_block_air = tdp / "cs_block.air"
            msl.write_text(metal_src)
            gen_m.write_text(gen_air_objc)
            subprocess.run(
                [
                    "xcrun", "clang", "-arch", "arm64", "-isysroot", sdk,
                    "-framework", "Foundation", "-framework", "Metal",
                    str(gen_m), "-o", str(gen_exe),
                ],
                env=clean_env(),
                check=True,
            )
            subprocess.run(
                [
                    str(gen_exe), str(msl),
                    "vs_main", str(vs_air),
                    "fs_tex", str(fs_tex_air),
                    "fs_fbfetch", str(fs_fb_air),
                    "fs_builtins", str(fs_builtins_air),
                    "vs_ids", str(vs_ids_air),
                    "cs_levels", str(cs_levels_air),
                    "cs_block", str(cs_block_air),
                ],
                env=clean_env(),
                check=True,
            )

            air_dir = tdp / "drivers/v3d71/air2v3d/runtime"
            shutil.copytree(ROOT / "drivers/v3d71/air2v3d/runtime", air_dir)
            subprocess.run(["git", "apply", str(METAL / "air.patch")], cwd=td, check=True)
            air_objs = []
            for name in ("air2nir.c", "air_stitch.c", "air_reflect.c", "mfcs_zstd_stubs.c"):
                o = tdp / f"{Path(name).stem}.o"
                subprocess.run(
                    [
                        "xcrun", "clang", "-arch", "arm64", "-isysroot", sdk, "-O2", "-std=c11",
                        "-D_GNU_SOURCE", *pan_defs, f"-I{air_dir}", f"-I{ROOT / 'drivers/v3d71/metal/v3d'}",
                        f"-I{llvm_inc}", *sys_flags, "-c", str(air_dir / name), "-o", str(o),
                    ],
                    env=clean_env(),
                    check=True,
                )
                air_objs.append(o)
            po = tdp / "air2nir_passes.o"
            subprocess.run(
                [
                    "xcrun", "clang++", "-arch", "arm64", "-isysroot", sdk, "-O2", "-std=c++17",
                    "-fno-rtti", "-fno-exceptions", "-DNDEBUG", f"-I{llvm_inc}",
                    "-c", str(air_dir / "air2nir_passes.cpp"), "-o", str(po),
                ],
                env=clean_env(),
                check=True,
            )
            air_objs.append(po)

            tests = [ROOT / f"tests/rk3588_mali_{name}_test.c" for name in ("gallium_backend", "async", "shader_cache")]
            mali_srcs = [
                *tests,
                mali_dir / "mali_air_nir.c",
                mali_dir / "mali_imageblock.c",
                mali_dir / "mali_gallium_formats.c",
                mali_dir / "mali_gallium_submit.c",
                mali_dir / "mali_gallium_queue.c",
                mali_dir / "mali_gallium_worker.c",
                mali_dir / "mali_gallium_ctx.c",
                mali_dir / "mali_gallium_present.c",
                mali_dir / "mali_gallium_compute.c",
                mali_dir / "mali_gallium_pipeline.c",
                mali_dir / "mali_shader_cache.c",
                mali_dir / "mali_gallium_render.c",
            ]
            # Mesa itself is built without the sanitizers.
            for tag, extra in (
                ("debug", ["-O0", "-g"]),
                ("release", ["-O2", "-DNDEBUG"]),
                ("asan", ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer"]),
                ("tsan", ["-O1", "-g", "-fsanitize=thread", "-fno-omit-frame-pointer"]),
            ):
                objs: dict[Path, str] = {}
                for src in mali_srcs:
                    o = tdp / f"{src.stem}_{tag}.o"
                    subprocess.run(
                        [
                            "xcrun", "clang", "-arch", "arm64", "-mmacosx-version-min=15.0",
                            "-isysroot", sdk, "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-parameter", "-D_GNU_SOURCE", *extra, *pan_defs,
                            f"-I{mali_dir}", f"-I{mali_dir / 'drm/include'}", f"-I{DRIVER}",
                            f"-I{air_dir}", f"-I{ROOT / 'drivers/v3d71/metal/compositor'}", f"-I{ROOT / 'drivers/v3d71/metal/v3d'}",
                            *sys_flags, "-c", str(src), "-o", str(o),
                        ],
                        env=clean_env(),
                        check=True,
                    )
                    objs[src] = str(o)
                shared = [o for src, o in objs.items() if src not in tests]
                run_env = clean_env()
                run_env["ASAN_OPTIONS"] = "detect_leaks=0"
                run_env["MallocScribble"] = "1"
                for test in tests:
                    exe = tdp / f"{test.stem}_{tag}"
                    subprocess.run(
                        [
                            "xcrun", "clang++", "-arch", "arm64", "-mmacosx-version-min=15.0",
                            "-isysroot", sdk, *extra, objs[test], *shared, *[str(p) for p in air_objs],
                            str(pan_lib), f"-L{llvm_libdir}", *llvm_static, *pan_libs,
                            "-framework", "CoreFoundation",
                            "-o", str(exe),
                        ],
                        env=clean_env(),
                        check=True,
                    )
                    res = subprocess.run(
                        [str(exe), str(vs_air), str(fs_tex_air), str(fs_fb_air), str(fs_builtins_air), str(vs_ids_air),
                         str(cs_levels_air), str(cs_block_air)],
                        env=run_env,
                        capture_output=True,
                        text=True,
                        check=False,
                        timeout=300,
                    )
                    self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                    self.assertIn("ALL PASS:", res.stdout, res.stdout + res.stderr)
                    if test.stem != "rk3588_mali_async_test":
                        continue
                    # Once more with the kernel's queue, as WindowServer has it.
                    res = subprocess.run(res.args, env={**run_env, "MALI_MOCK_FIFO": "1"}, capture_output=True,
                                         text=True, check=False, timeout=300)
                    self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                    self.assertIn("ALL PASS:", res.stdout, res.stdout + res.stderr)

    def test_mali_drm_shim_iokit_bridge(self) -> None:
        mali_out = ROOT / "build/graphics/out-mali"
        mesa_inc = mali_out / "mesa-src/include"
        if not mesa_inc.is_dir():
            self.skipTest("Mesa headers not unpacked")
        sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
        drm_dir = METAL / "drm"
        srcs = [
            ROOT / "tests/rk3588_mali_drm_shim_test.c",
            drm_dir / "malum_drm_mali.c",
            drm_dir / "malum_drm_fifo.c",
            drm_dir / "malum_drm_sync.c",
            drm_dir / "malum_drm_map.c",
            drm_dir / "malum_drm_chain.c",
        ]
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            for tag, extra in (
                ("debug", ["-O0", "-g"]),
                ("release", ["-O2", "-DNDEBUG"]),
                ("asan", ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer"]),
                ("tsan", ["-O1", "-g", "-fsanitize=thread", "-fno-omit-frame-pointer"]),
            ):
                exe = tdp / f"drm_shim_{tag}"
                subprocess.run(
                    [
                        "xcrun", "clang", "-arch", "arm64", "-mmacosx-version-min=15.0",
                        "-isysroot", sdk, "-std=c11", "-Wall", "-Wextra", "-Werror",
                        *extra,
                        f"-I{METAL}", f"-I{drm_dir}", f"-I{drm_dir / 'include'}", f"-I{DRIVER}",
                        "-isystem", str(mesa_inc),
                        *[str(s) for s in srcs],
                        "-o", str(exe),
                    ],
                    env=clean_env(),
                    check=True,
                )
                run_env = clean_env()
                run_env["ASAN_OPTIONS"] = "detect_leaks=0"
                run_env["MallocScribble"] = "1"
                res = subprocess.run([str(exe)], env=run_env, capture_output=True, text=True)
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                self.assertIn("DRM SHIM PASS:", res.stdout, res.stdout + res.stderr)
