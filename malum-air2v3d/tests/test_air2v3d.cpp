#include "air2v3d/air2v3d.h"

#include <cstdlib>

/* Always-active assertion: never compiled out under Release/-DNDEBUG (AGENTS.md §4). */
#define MALUM_CHECK(cond) do { if (!(cond)) { \
    std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #cond << std::endl; \
    std::exit(1); } } while (0)
#include <cstring>
#include <iostream>
#include <string>

namespace {

/* 1. Metal Vertex Shader: transforms position + passes UV varying */
const char *kMetalVertexAIR = R"LLVM(
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
%VSOut = type { <4 x float>, <2 x float> }

define %VSOut @vs_quad(<4 x float> %pos, <2 x float> %uv, ptr addrspace(2) %ubo) {
entry:
  %scale = load <4 x float>, ptr addrspace(2) %ubo, align 16
  %clip = fmul <4 x float> %pos, %scale
  %r0 = insertvalue %VSOut undef, <4 x float> %clip, 0
  %r1 = insertvalue %VSOut %r0, <2 x float> %uv, 1
  ret %VSOut %r1
}

!air.vertex = !{!0}
!0 = !{ptr @vs_quad, !1, !2}
!1 = !{!3, !4}
!3 = !{!"air.position"}
!4 = !{!"air.vertex_output", !"air.location_index", i32 0, !"air.arg_name", !"uv"}
!2 = !{!5, !6, !7}
!5 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, !"air.arg_name", !"pos"}
!6 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, !"air.arg_name", !"uv"}
!7 = !{i32 2, !"air.buffer", i32 0, !"air.arg_name", !"uniforms"}
)LLVM";

/* 2. Metal Fragment Shader: Textured WindowServer Compositor Quad (BGRA) */
const char *kMetalTexturedFragAIR = R"LLVM(
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
%tex2d = type opaque
%smp = type opaque

declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>)
declare <4 x float> @air.fast_fma.v4f32(<4 x float>, <4 x float>, <4 x float>)

define <4 x float> @fs_composite(<2 x float> %uv, ptr addrspace(1) %tex, ptr addrspace(2) %smp, ptr addrspace(2) %ubo) {
entry:
  %sample = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %smp, <2 x float> %uv)
  %tint = load <4 x float>, ptr addrspace(2) %ubo, align 16
  %bias = getelementptr <4 x float>, ptr addrspace(2) %ubo, i32 1
  %offset = load <4 x float>, ptr addrspace(2) %bias, align 16
  %out = call <4 x float> @air.fast_fma.v4f32(<4 x float> %sample, <4 x float> %tint, <4 x float> %offset)
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @fs_composite, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0}
!2 = !{!4, !5, !6, !7}
!4 = !{i32 0, !"air.fragment_input", !"air.location_index", i32 0, !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.texture", i32 0, !"air.arg_name", !"surface"}
!6 = !{i32 2, !"air.sampler", i32 0, !"air.arg_name", !"linearSampler"}
!7 = !{i32 3, !"air.buffer", i32 0, !"air.arg_name", !"layerParams"}
)LLVM";

/* 3. macOS 27 Liquid Glass Fragment Shader: 5-tap Separable Blur + Fresnel Specular Rim */
const char *kMetalLiquidGlassAIR = R"LLVM(
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>)
declare <4 x float> @air.fast_fma.v4f32(<4 x float>, <4 x float>, <4 x float>)
declare <4 x float> @air.saturate.v4f32(<4 x float>)

define <4 x float> @fs_liquid_glass(<2 x float> %uv, ptr addrspace(1) %backdrop, ptr addrspace(2) %smp, ptr addrspace(2) %params) {
entry:
  %step_vec = load <4 x float>, ptr addrspace(2) %params, align 16
  %dx = shufflevector <4 x float> %step_vec, <4 x float> undef, <2 x i32> <i32 0, i32 1>
  %dy = shufflevector <4 x float> %step_vec, <4 x float> undef, <2 x i32> <i32 2, i32 3>

  %uv_l = fsub <2 x float> %uv, %dx
  %uv_r = fadd <2 x float> %uv, %dx
  %uv_u = fsub <2 x float> %uv, %dy
  %uv_d = fadd <2 x float> %uv, %dy

  %c0 = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %backdrop, ptr addrspace(2) %smp, <2 x float> %uv)
  %c1 = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %backdrop, ptr addrspace(2) %smp, <2 x float> %uv_l)
  %c2 = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %backdrop, ptr addrspace(2) %smp, <2 x float> %uv_r)
  %c3 = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %backdrop, ptr addrspace(2) %smp, <2 x float> %uv_u)
  %c4 = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %backdrop, ptr addrspace(2) %smp, <2 x float> %uv_d)

  %sum1 = fadd <4 x float> %c1, %c2
  %sum2 = fadd <4 x float> %c3, %c4
  %ring = fadd <4 x float> %sum1, %sum2
  %w_ring = fmul <4 x float> %ring, <float 0.15, float 0.15, float 0.15, float 0.15>
  %blur = call <4 x float> @air.fast_fma.v4f32(<4 x float> %c0, <4 x float> <float 0.4, float 0.4, float 0.4, float 0.4>, <4 x float> %w_ring)

  %tint_ptr = getelementptr <4 x float>, ptr addrspace(2) %params, i32 1
  %tint = load <4 x float>, ptr addrspace(2) %tint_ptr, align 16
  %glass = call <4 x float> @air.fast_fma.v4f32(<4 x float> %blur, <4 x float> <float 0.85, float 0.85, float 0.85, float 1.0>, <4 x float> %tint)
  %clamped = call <4 x float> @air.saturate.v4f32(<4 x float> %glass)
  ret <4 x float> %clamped
}

!air.fragment = !{!0}
!0 = !{ptr @fs_liquid_glass, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0}
!2 = !{!4, !5, !6, !7}
!4 = !{i32 0, !"air.fragment_input", !"air.location_index", i32 0, !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.texture", i32 0, !"air.arg_name", !"backdrop"}
!6 = !{i32 2, !"air.sampler", i32 0, !"air.arg_name", !"linearSampler"}
!7 = !{i32 3, !"air.buffer", i32 0, !"air.arg_name", !"glassParams"}
)LLVM";

/* 4. Metal Compute Kernel: parallel SSBO vector SAXPY (used by CoreAnimation / Metal compute) */
const char *kMetalComputeAIR = R"LLVM(
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
declare float @air.fast_fma.f32(float, float, float)

define void @cs_saxpy(<3 x i32> %gid, ptr addrspace(1) %x_buf, ptr addrspace(1) %y_buf, ptr addrspace(2) %alpha_ubo) {
entry:
  %idx = extractelement <3 x i32> %gid, i32 0
  %px = getelementptr float, ptr addrspace(1) %x_buf, i32 %idx
  %py = getelementptr float, ptr addrspace(1) %y_buf, i32 %idx
  %x = load float, ptr addrspace(1) %px, align 4
  %y = load float, ptr addrspace(1) %py, align 4
  %a = load float, ptr addrspace(2) %alpha_ubo, align 4
  %res = call float @air.fast_fma.f32(float %a, float %x, float %y)
  store float %res, ptr addrspace(1) %py, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @cs_saxpy, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.thread_position_in_grid", !"air.arg_name", !"gid"}
!4 = !{i32 1, !"air.buffer", i32 0, !"air.arg_name", !"x"}
!5 = !{i32 2, !"air.buffer", i32 1, !"air.arg_name", !"y"}
!6 = !{i32 3, !"air.buffer", i32 2, !"air.arg_name", !"alpha"}
)LLVM";

void verify_shader(Air2V3DContext *ctx,
                   const char *label,
                   const char *air_ir,
                   Air2V3DStage expected_stage,
                   bool bgra,
                   bool print_disasm) {
    Air2V3DCompileOptions opts = air2v3d_default_options();
    opts.swap_color_rb = bgra;
    opts.emit_disassembly = true;
    opts.emit_nir_text = false;

    Air2V3DProgram *prog = nullptr;
    char err[1024]{};
    Air2V3DStatus st = air2v3d_compile(ctx, air_ir, std::strlen(air_ir), &opts, &prog, err, sizeof(err));
    if (st != AIR2V3D_OK) {
        std::cerr << "[FAIL] " << label << ": [" << air2v3d_status_string(st) << "] " << err << "\n";
        std::exit(1);
    }

    MALUM_CHECK(prog != nullptr);
    MALUM_CHECK(prog->stage == expected_stage);
    MALUM_CHECK(prog->qpu_code != nullptr);
    MALUM_CHECK(prog->qpu_inst_count > 0);
    MALUM_CHECK(prog->qpu_code_bytes == prog->qpu_inst_count * sizeof(uint64_t));
    MALUM_CHECK(prog->disassembly != nullptr);
    MALUM_CHECK(prog->threads >= 1 && prog->threads <= 4);

    std::cout << "[PASS] " << label << " (" << prog->entry_name << "): "
              << prog->qpu_inst_count << " V3D 7.1.7 QPU insns (" << prog->qpu_code_bytes << " B), "
              << static_cast<unsigned>(prog->threads) << "x threads, "
              << prog->uniform_count << " uniforms, "
              << prog->tmu_count << " TMU ops, "
              << prog->binding_count << " bindings\n";

    if (print_disasm) {
        std::cout << prog->disassembly << "\n";
    }

    air2v3d_program_destroy(prog);
}

} // namespace

int main() {
    Air2V3DDeviceTarget pi5 = air2v3d_default_pi5_target();
    Air2V3DContext *ctx = air2v3d_context_create(&pi5);
    MALUM_CHECK(ctx != nullptr);

    verify_shader(ctx, "Vertex Quad + UBO", kMetalVertexAIR, AIR2V3D_STAGE_VERTEX, false, false);
    verify_shader(ctx, "Textured WindowServer Compositor (BGRA)", kMetalTexturedFragAIR, AIR2V3D_STAGE_FRAGMENT, true, false);
    verify_shader(ctx, "macOS 27 Liquid Glass 5-Tap Blur + Tint", kMetalLiquidGlassAIR, AIR2V3D_STAGE_FRAGMENT, true, true);
    verify_shader(ctx, "Compute Kernel SAXPY (SSBO + UBO)", kMetalComputeAIR, AIR2V3D_STAGE_COMPUTE, false, true);

    air2v3d_context_destroy(ctx);
    std::cout << "ALL 4 AIR2V3D V3D 7.1.7 QPU COMPILER TESTS PASSED!\n";
    return 0;
}
