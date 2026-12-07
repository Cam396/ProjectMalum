#include "air_to_nir.hpp"

#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Type.h>

extern "C" {
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
}

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace air2v3d {

namespace {

mesa_shader_stage to_mesa_stage(Air2V3DStage s) {
    switch (s) {
        case AIR2V3D_STAGE_VERTEX:   return MESA_SHADER_VERTEX;
        case AIR2V3D_STAGE_FRAGMENT: return MESA_SHADER_FRAGMENT;
        case AIR2V3D_STAGE_COMPUTE:  return MESA_SHADER_COMPUTE;
        default:                     return MESA_SHADER_FRAGMENT;
    }
}

const glsl_type *llvm_type_to_glsl(const llvm::Type *ty) {
    if (!ty) return glsl_vec4_type();
    unsigned elems = 1;
    const llvm::Type *elem = ty;
    if (const auto *vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
        elems = std::min<unsigned>(vt->getNumElements(), 4u);
        elem = vt->getElementType();
    }
    if (elem->isHalfTy()) return glsl_vector_type(GLSL_TYPE_FLOAT16, elems);
    if (elem->isFloatTy() || elem->isDoubleTy()) return glsl_vector_type(GLSL_TYPE_FLOAT, elems);
    if (elem->isIntegerTy(1)) return glsl_vector_type(GLSL_TYPE_BOOL, elems);
    if (elem->isIntegerTy(16)) return glsl_vector_type(GLSL_TYPE_UINT16, elems);
    return glsl_vector_type(GLSL_TYPE_UINT, elems);
}

unsigned llvm_scalar_bits(const llvm::Type *ty) {
    if (!ty) return 32;
    const llvm::Type *elem = ty;
    if (const auto *vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
        elem = vt->getElementType();
    }
    if (elem->isHalfTy()) return 16;
    if (elem->isFloatTy()) return 32;
    if (elem->isDoubleTy()) return 32; /* V3D 7.1 operates in FP32/FP16 */
    if (elem->isIntegerTy()) {
        unsigned w = elem->getIntegerBitWidth();
        if (w == 1) return 1;
        if (w <= 8) return 8;
        if (w <= 16) return 16;
        return 32;
    }
    return 32;
}

unsigned llvm_num_components(const llvm::Type *ty) {
    if (const auto *vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
        return std::min<unsigned>(vt->getNumElements(), 4u);
    }
    return 1;
}

struct PtrBinding {
    enum class Kind { Invalid, ConstantUbo, DeviceSsbo, LocalAlloca, Texture, Sampler };
    Kind kind = Kind::Invalid;
    uint32_t slot = 0;
    nir_def *byte_offset = nullptr;
    nir_variable *local_var = nullptr;
};

class AirToNirTranslator {
public:
    AirToNirTranslator(const AirEntryPoint &entry,
                       const Air2V3DCompileOptions &opts,
                       const nir_shader_compiler_options *nir_opts)
        : entry_(entry), dl_(entry.function->getParent()->getDataLayout()) {
        b_ = nir_builder_init_simple_shader(to_mesa_stage(entry.stage), nir_opts, "%s", entry.name.c_str());
        shader_ = b_.shader;
        if (entry.stage == AIR2V3D_STAGE_COMPUTE) {
            shader_->info.workgroup_size[0] = opts.workgroup_size[0] ? opts.workgroup_size[0] : 16;
            shader_->info.workgroup_size[1] = opts.workgroup_size[1] ? opts.workgroup_size[1] : 1;
            shader_->info.workgroup_size[2] = opts.workgroup_size[2] ? opts.workgroup_size[2] : 1;
        }
    }

    Air2V3DStatus run(TranslatedNir &out, std::string &err) {
        if (!setup_entry_bindings(err)) {
            ralloc_free(shader_);
            shader_ = nullptr;
            return AIR2V3D_ERR_UNSUPPORTED_IR;
        }

        /* Translate basic blocks in function order (handles single-block and structured if/else) */
        for (llvm::BasicBlock &bb : *entry_.function) {
            if (!translate_block(bb, err)) {
                ralloc_free(shader_);
                shader_ = nullptr;
                return AIR2V3D_ERR_UNSUPPORTED_IR;
            }
        }

        nir_shader_gather_info(shader_, nir_shader_get_entrypoint(shader_));
        nir_validate_shader(shader_, "air2v3d initial translation");

        out.shader = shader_;
        out.bindings = std::move(bindings_);
        out.vs_output_locations = std::move(vs_out_locs_);
        out.num_inputs = num_inputs_;
        out.sampler_32b_mask = sampler_32b_mask_;
        return AIR2V3D_OK;
    }

private:
    const AirEntryPoint &entry_;
        const llvm::DataLayout &dl_;
    nir_builder b_{};
    nir_shader *shader_ = nullptr;

    std::unordered_map<const llvm::Value *, nir_def *> values_;
    std::unordered_map<const llvm::Value *, std::vector<nir_def *>> structs_;
    std::unordered_map<const llvm::Value *, PtrBinding> ptrs_;
    std::vector<Air2V3DBinding> bindings_;
    std::vector<uint32_t> vs_out_locs_;
    uint32_t next_ubo_slot_ = 0;
    uint32_t next_ssbo_slot_ = 0;
    uint32_t next_tex_slot_ = 0;
    uint32_t next_sampler_slot_ = 0;
    uint32_t num_inputs_ = 0;
    uint32_t sampler_32b_mask_ = 0;

    void record_binding(Air2V3DBindingKind kind,
                        uint32_t metal_index,
                        uint32_t v3d_slot,
                        uint32_t components,
                        const std::string &name) {
        Air2V3DBinding b{};
        b.kind = kind;
        b.metal_index = metal_index;
        b.v3d_slot = v3d_slot;
        b.components = components;
        std::strncpy(b.name, name.c_str(), sizeof(b.name) - 1);
        bindings_.push_back(b);
    }

    const AirParamBinding *find_param_meta(uint32_t arg_idx) const {
        for (const auto &p : entry_.params) {
            if (p.arg_index == arg_idx) return &p;
        }
        return nullptr;
    }

    bool setup_entry_bindings(std::string &err) {
        uint32_t auto_attr = 0;
        for (unsigned i = 0; i < entry_.function->arg_size(); ++i) {
            const llvm::Argument *arg = entry_.function->getArg(i);
            const AirParamBinding *meta = find_param_meta(i);
            ArgSemantic sem = meta ? meta->semantic : ArgSemantic::Unknown;
            uint32_t metal_idx = meta ? meta->metal_index : i;
            uint32_t loc = meta ? meta->location : auto_attr;
            std::string pname = meta ? meta->name : arg->getName().str();
            if (pname.empty()) pname = "arg" + std::to_string(i);

            /* Infer semantic if metadata was omitted (e.g., standalone LLVM IR tests) */
            if (sem == ArgSemantic::Unknown) {
                if (const auto *pt = llvm::dyn_cast<llvm::PointerType>(arg->getType())) {
                    sem = (pt->getAddressSpace() == 2) ? ArgSemantic::BufferConstant : ArgSemantic::BufferDevice;
                } else {
                    sem = ArgSemantic::StageIn;
                }
            }

            switch (sem) {
                case ArgSemantic::StageIn: {
                    const glsl_type *gty = llvm_type_to_glsl(arg->getType());
                    nir_variable *var = nir_variable_create(shader_, nir_var_shader_in, gty, pname.c_str());
                    if (entry_.stage == AIR2V3D_STAGE_VERTEX) {
                        var->data.location = VERT_ATTRIB_GENERIC0 + loc;
                        var->data.driver_location = num_inputs_++;
                    } else {
                        var->data.location = VARYING_SLOT_VAR0 + loc;
                        var->data.driver_location = num_inputs_++;
                        var->data.interpolation = INTERP_MODE_SMOOTH;
                    }
                    values_[arg] = nir_load_var(&b_, var);
                    record_binding(AIR2V3D_BIND_STAGE_IN, loc, var->data.driver_location,
                                   llvm_num_components(arg->getType()), pname);
                    auto_attr++;
                    break;
                }
                case ArgSemantic::VertexId:
                    values_[arg] = nir_load_vertex_id(&b_);
                    break;
                case ArgSemantic::InstanceId:
                    values_[arg] = nir_load_instance_id(&b_);
                    break;
                case ArgSemantic::Position: {
                    nir_variable *pos = nir_variable_create(shader_, nir_var_shader_in, glsl_vec4_type(), "frag_coord");
                    pos->data.location = VARYING_SLOT_POS;
                    values_[arg] = nir_load_var(&b_, pos);
                    break;
                }
                case ArgSemantic::FrontFacing:
                    values_[arg] = nir_load_front_face(&b_, 1);
                    break;
                case ArgSemantic::SampleId:
                    values_[arg] = nir_load_sample_id(&b_);
                    break;
                case ArgSemantic::ThreadPosInGrid: {
                    nir_def *gid = nir_load_global_invocation_id(&b_, 32);
                    unsigned nc = llvm_num_components(arg->getType());
                    values_[arg] = (nc == 3) ? gid : nir_trim_vector(&b_, gid, nc);
                    break;
                }
                case ArgSemantic::ThreadPosInThreadgroup: {
                    nir_def *lid = nir_load_local_invocation_id(&b_, 32);
                    unsigned nc = llvm_num_components(arg->getType());
                    values_[arg] = (nc == 3) ? lid : nir_trim_vector(&b_, lid, nc);
                    break;
                }
                case ArgSemantic::ThreadgroupPosInGrid: {
                    nir_def *wid = nir_load_workgroup_id(&b_, 32);
                    unsigned nc = llvm_num_components(arg->getType());
                    values_[arg] = (nc == 3) ? wid : nir_trim_vector(&b_, wid, nc);
                    break;
                }
                case ArgSemantic::ThreadIndexInThreadgroup:
                    values_[arg] = nir_load_local_invocation_index(&b_);
                    break;
                case ArgSemantic::BufferConstant: {
                    uint32_t slot = next_ubo_slot_++;
                    PtrBinding pb;
                    pb.kind = PtrBinding::Kind::ConstantUbo;
                    pb.slot = slot;
                    pb.byte_offset = nir_imm_int(&b_, 0);
                    ptrs_[arg] = pb;
                    shader_->info.num_ubos = std::max<uint32_t>(shader_->info.num_ubos, slot + 1);
                    record_binding(AIR2V3D_BIND_BUFFER_CONSTANT, metal_idx, slot, 4, pname);
                    break;
                }
                case ArgSemantic::BufferDevice: {
                    uint32_t slot = next_ssbo_slot_++;
                    PtrBinding pb;
                    pb.kind = PtrBinding::Kind::DeviceSsbo;
                    pb.slot = slot;
                    pb.byte_offset = nir_imm_int(&b_, 0);
                    ptrs_[arg] = pb;
                    shader_->info.num_ssbos = std::max<uint32_t>(shader_->info.num_ssbos, slot + 1);
                    record_binding(AIR2V3D_BIND_BUFFER_DEVICE, metal_idx, slot, 4, pname);
                    break;
                }
                case ArgSemantic::Texture2D: {
                    uint32_t slot = next_tex_slot_++;
                    PtrBinding pb;
                    pb.kind = PtrBinding::Kind::Texture;
                    pb.slot = slot;
                    ptrs_[arg] = pb;
                    BITSET_SET(shader_->info.textures_used, slot);
                    sampler_32b_mask_ |= (1u << slot);
                    record_binding(AIR2V3D_BIND_TEXTURE_2D, metal_idx, slot, 4, pname);
                    break;
                }
                case ArgSemantic::Sampler: {
                    uint32_t slot = next_sampler_slot_++;
                    PtrBinding pb;
                    pb.kind = PtrBinding::Kind::Sampler;
                    pb.slot = slot;
                    ptrs_[arg] = pb;
                    record_binding(AIR2V3D_BIND_SAMPLER, metal_idx, slot, 1, pname);
                    break;
                }
                default:
                    err = "Unsupported parameter semantic on argument " + pname;
                    return false;
            }
        }
        return true;
    }

    nir_def *get_value(const llvm::Value *v, std::string &err) {
        auto it = values_.find(v);
        if (it != values_.end()) return it->second;

        if (const auto *cf = llvm::dyn_cast<llvm::ConstantFP>(v)) {
            float fv = cf->getValueAPF().convertToFloat();
            return (v->getType()->isHalfTy()) ? nir_imm_float16(&b_, fv) : nir_imm_float(&b_, fv);
        }
        if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(v)) {
            unsigned bits = llvm_scalar_bits(v->getType());
            if (bits == 1) return nir_imm_bool(&b_, !ci->isZero());
            return nir_imm_intN_t(&b_, ci->getZExtValue(), bits);
        }
        if (const auto *cdv = llvm::dyn_cast<llvm::ConstantDataVector>(v)) {
            unsigned n = std::min<unsigned>(cdv->getNumElements(), 4u);
            nir_def *elems[4]{};
            for (unsigned i = 0; i < n; ++i) {
                if (cdv->getElementType()->isFloatingPointTy()) {
                    float fv = cdv->getElementAsAPFloat(i).convertToFloat();
                    elems[i] = cdv->getElementType()->isHalfTy() ? nir_imm_float16(&b_, fv) : nir_imm_float(&b_, fv);
                } else {
                    elems[i] = nir_imm_intN_t(&b_, cdv->getElementAsInteger(i), llvm_scalar_bits(cdv->getElementType()));
                }
            }
            return nir_vec(&b_, elems, n);
        }
        if (const auto *cv = llvm::dyn_cast<llvm::ConstantVector>(v)) {
            unsigned n = std::min<unsigned>(cv->getNumOperands(), 4u);
            nir_def *elems[4]{};
            for (unsigned i = 0; i < n; ++i) {
                elems[i] = get_value(cv->getOperand(i), err);
                if (!elems[i]) return nullptr;
            }
            return nir_vec(&b_, elems, n);
        }
        if (llvm::isa<llvm::ConstantAggregateZero>(v) || llvm::isa<llvm::UndefValue>(v)) {
            unsigned n = llvm_num_components(v->getType());
            unsigned bits = llvm_scalar_bits(v->getType());
            return nir_imm_zero(&b_, n, bits);
        }

        err = "Unresolved LLVM SSA value in AIR translation";
        return nullptr;
    }

    PtrBinding resolve_ptr(const llvm::Value *v) {
        auto it = ptrs_.find(v);
        if (it != ptrs_.end()) return it->second;
        if (const auto *bc = llvm::dyn_cast<llvm::BitCastOperator>(v)) {
            return resolve_ptr(bc->getOperand(0));
        }
        if (const auto *asc = llvm::dyn_cast<llvm::AddrSpaceCastOperator>(v)) {
            return resolve_ptr(asc->getOperand(0));
        }
        return {};
    }

    nir_def *ensure_f32(nir_def *d) {
        if (!d) return nullptr;
        return (d->bit_size == 16) ? nir_f2f32(&b_, d) : d;
    }

    bool translate_air_call(const llvm::CallInst &ci, std::string &err) {
        const llvm::Function *callee = ci.getCalledFunction();
        if (!callee) {
            err = "Indirect calls are not supported in Metal AIR";
            return false;
        }
        llvm::StringRef fn = callee->getName();

        /* Strip Metal fast-math prefix ("air.fast_" -> "air.") */
        std::string norm = fn.str();
        if (fn.starts_with("air.fast_")) {
            norm = "air." + fn.substr(9).str();
        }
        llvm::StringRef op(norm);

        auto arg = [&](unsigned i) -> nir_def * {
            if (i >= ci.arg_size()) {
                err = "AIR intrinsic " + fn.str() + " missing operand " + std::to_string(i);
                return nullptr;
            }
            return get_value(ci.getArgOperand(i), err);
        };

        /* --- Math Intrinsics (Metal AIR + LLVM Intrinsics) --- */
        if (op.starts_with("air.fma.") || callee->getIntrinsicID() == llvm::Intrinsic::fma ||
            callee->getIntrinsicID() == llvm::Intrinsic::fmuladd) {
            nir_def *a = arg(0), *b = arg(1), *c = arg(2);
            if (!a || !b || !c) return false;
            values_[&ci] = nir_ffma(&b_, a, b, c);
            return true;
        }
        if (op.starts_with("air.dot.")) {
            nir_def *a = arg(0), *b = arg(1);
            if (!a || !b) return false;
            values_[&ci] = nir_fdot(&b_, a, b);
            return true;
        }
        if (op.starts_with("air.sqrt.") || callee->getIntrinsicID() == llvm::Intrinsic::sqrt) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fsqrt(&b_, a);
            return true;
        }
        if (op.starts_with("air.rsqrt.")) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_frsq(&b_, a);
            return true;
        }
        if (op.starts_with("air.sin.") || callee->getIntrinsicID() == llvm::Intrinsic::sin) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fsin(&b_, a);
            return true;
        }
        if (op.starts_with("air.cos.") || callee->getIntrinsicID() == llvm::Intrinsic::cos) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fcos(&b_, a);
            return true;
        }
        if (op.starts_with("air.exp2.") || callee->getIntrinsicID() == llvm::Intrinsic::exp2) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fexp2(&b_, a);
            return true;
        }
        if (op.starts_with("air.exp.") || callee->getIntrinsicID() == llvm::Intrinsic::exp) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fexp2(&b_, nir_fmul_imm(&b_, a, 1.4426950408889634f));
            return true;
        }
        if (op.starts_with("air.log2.") || callee->getIntrinsicID() == llvm::Intrinsic::log2) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_flog2(&b_, a);
            return true;
        }
        if (op.starts_with("air.log.") || callee->getIntrinsicID() == llvm::Intrinsic::log) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fmul_imm(&b_, nir_flog2(&b_, a), 0.6931471805599453f);
            return true;
        }
        if (op.starts_with("air.pow.") || op.starts_with("air.powr.") ||
            callee->getIntrinsicID() == llvm::Intrinsic::pow) {
            nir_def *a = arg(0), *b = arg(1);
            if (!a || !b) return false;
            values_[&ci] = nir_fpow(&b_, a, b);
            return true;
        }
        if (op.starts_with("air.fabs.") || callee->getIntrinsicID() == llvm::Intrinsic::fabs) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fabs(&b_, a);
            return true;
        }
        if (op.starts_with("air.fmin.") || callee->getIntrinsicID() == llvm::Intrinsic::minnum) {
            nir_def *a = arg(0), *b = arg(1);
            if (!a || !b) return false;
            values_[&ci] = nir_fmin(&b_, a, b);
            return true;
        }
        if (op.starts_with("air.fmax.") || callee->getIntrinsicID() == llvm::Intrinsic::maxnum) {
            nir_def *a = arg(0), *b = arg(1);
            if (!a || !b) return false;
            values_[&ci] = nir_fmax(&b_, a, b);
            return true;
        }
        if (op.starts_with("air.fclamp.") || op.starts_with("air.clamp.")) {
            nir_def *x = arg(0), *lo = arg(1), *hi = arg(2);
            if (!x || !lo || !hi) return false;
            values_[&ci] = nir_fclamp(&b_, x, lo, hi);
            return true;
        }
        if (op.starts_with("air.saturate.")) {
            nir_def *x = arg(0);
            if (!x) return false;
            values_[&ci] = nir_fsat(&b_, x);
            return true;
        }
        if (op.starts_with("air.floor.") || callee->getIntrinsicID() == llvm::Intrinsic::floor) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_ffloor(&b_, a);
            return true;
        }
        if (op.starts_with("air.ceil.") || callee->getIntrinsicID() == llvm::Intrinsic::ceil) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fceil(&b_, a);
            return true;
        }
        if (op.starts_with("air.fract.")) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_ffract(&b_, a);
            return true;
        }
        if (op.starts_with("air.mix.")) {
            nir_def *x = arg(0), *y = arg(1), *t = arg(2);
            if (!x || !y || !t) return false;
            values_[&ci] = nir_flrp(&b_, x, y, t);
            return true;
        }
        if (op.starts_with("air.dfdx.")) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_ddx(&b_, a);
            return true;
        }
        if (op.starts_with("air.dfdy.")) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_ddy(&b_, a);
            return true;
        }
        if (op == "air.discard_fragment") {
            nir_discard(&b_);
            return true;
        }

        /* --- Metal 2D Texture Sampling (Core for WindowServer & Liquid Glass!) --- */
        if (op.starts_with("air.sample_texture_2d.")) {
            if (ci.arg_size() < 3) {
                err = "air.sample_texture_2d expects at least (texture, sampler, coord)";
                return false;
            }
            PtrBinding tex_b = resolve_ptr(ci.getArgOperand(0));
            PtrBinding smp_b = resolve_ptr(ci.getArgOperand(1));
            nir_def *coord = arg(2);
            if (!coord) return false;

            nir_tex_instr *tex = nir_tex_instr_create(shader_, 1);
            tex->op = nir_texop_tex;
            tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
            tex->dest_type = nir_type_float32;
            tex->coord_components = 2;
            tex->texture_index = tex_b.slot;
            tex->sampler_index = smp_b.slot;
            tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(&b_, ensure_f32(coord), 2));
            nir_def_init(&tex->instr, &tex->def, 4, 32);
            nir_builder_instr_insert(&b_, &tex->instr);
            values_[&ci] = &tex->def;
            return true;
        }

        /* --- Metal 2D Texture Fetch (texelFetch / read) --- */
        if (op.starts_with("air.read_texture_2d.")) {
            if (ci.arg_size() < 2) {
                err = "air.read_texture_2d expects at least (texture, coord)";
                return false;
            }
            PtrBinding tex_b = resolve_ptr(ci.getArgOperand(0));
            nir_def *coord = arg(1);
            if (!coord) return false;
            nir_def *lod = (ci.arg_size() >= 3) ? arg(2) : nir_imm_int(&b_, 0);

            nir_tex_instr *tex = nir_tex_instr_create(shader_, 2);
            tex->op = nir_texop_txf;
            tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
            tex->dest_type = nir_type_float32;
            tex->coord_components = 2;
            tex->texture_index = tex_b.slot;
            tex->sampler_index = tex_b.slot;
            tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(&b_, coord, 2));
            tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
            nir_def_init(&tex->instr, &tex->def, 4, 32);
            nir_builder_instr_insert(&b_, &tex->instr);
            values_[&ci] = &tex->def;
            return true;
        }

        /* --- Metal 2D Texture Dimensions --- */
        if (op.starts_with("air.get_width_texture_2d.") || op.starts_with("air.get_height_texture_2d.")) {
            PtrBinding tex_b = resolve_ptr(ci.getArgOperand(0));
            nir_tex_instr *txs = nir_tex_instr_create(shader_, 1);
            txs->op = nir_texop_txs;
            txs->sampler_dim = GLSL_SAMPLER_DIM_2D;
            txs->dest_type = nir_type_uint32;
            txs->texture_index = tex_b.slot;
            txs->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b_, 0));
            nir_def_init(&txs->instr, &txs->def, 2, 32);
            nir_builder_instr_insert(&b_, &txs->instr);
            values_[&ci] = nir_channel(&b_, &txs->def, op.starts_with("air.get_width") ? 0 : 1);
            return true;
        }

        /* --- Threadgroup Barrier --- */
        if (op.starts_with("air.wg.barrier")) {
            nir_barrier(&b_, SCOPE_WORKGROUP, SCOPE_WORKGROUP,
                        NIR_MEMORY_ACQ_REL, nir_var_mem_shared | nir_var_mem_ssbo);
            return true;
        }

        err = "Unsupported AIR call: " + fn.str();
        return false;
    }

    bool emit_return_outputs(const llvm::ReturnInst &ri, std::string &err) {
        const llvm::Value *rv = ri.getReturnValue();
        if (!rv) return true;

        auto emit_one = [&](nir_def *val, const AirOutputBinding &ob, const llvm::Type *ty) {
            nir_def *v32 = ensure_f32(val);
            const glsl_type *gty = glsl_vector_type(GLSL_TYPE_FLOAT, v32->num_components);
            nir_variable *var = nir_variable_create(shader_, nir_var_shader_out, gty, ob.name.c_str());
            if (entry_.stage == AIR2V3D_STAGE_VERTEX) {
                if (ob.is_position) {
                    var->data.location = VARYING_SLOT_POS;
                } else if (ob.is_point_size) {
                    var->data.location = VARYING_SLOT_PSIZ;
                } else {
                    var->data.location = VARYING_SLOT_VAR0 + ob.location;
                    vs_out_locs_.push_back(ob.location);
                }
            } else if (entry_.stage == AIR2V3D_STAGE_FRAGMENT) {
                if (ob.is_depth) {
                    var->data.location = FRAG_RESULT_DEPTH;
                } else {
                    var->data.location = FRAG_RESULT_DATA0 + ob.index;
                }
            }
            nir_store_var(&b_, var, v32, (1u << v32->num_components) - 1u);
            record_binding(AIR2V3D_BIND_STAGE_OUT, ob.index, var->data.location, v32->num_components, ob.name);
        };

        if (const auto *st = llvm::dyn_cast<llvm::StructType>(rv->getType())) {
            auto it = structs_.find(rv);
            if (it == structs_.end()) {
                err = "Struct return value has no tracked aggregate elements";
                return false;
            }
            const auto &fields = it->second;
            for (unsigned i = 0; i < st->getNumElements(); ++i) {
                AirOutputBinding ob;
                if (i < entry_.outputs.size()) {
                    ob = entry_.outputs[i];
                } else {
                    ob.is_position = (entry_.stage == AIR2V3D_STAGE_VERTEX && i == 0);
                    ob.is_render_target = (entry_.stage == AIR2V3D_STAGE_FRAGMENT);
                    ob.index = i;
                    ob.location = (entry_.stage == AIR2V3D_STAGE_VERTEX && i > 0) ? (i - 1) : i;
                    ob.name = ob.is_position ? "position" : ("out" + std::to_string(i));
                }
                if (i < fields.size() && fields[i]) {
                    emit_one(fields[i], ob, st->getElementType(i));
                }
            }
            return true;
        }

        /* Direct vector/scalar return value (e.g., fragment returning float4 -> [[color(0)]]) */
        nir_def *val = get_value(rv, err);
        if (!val) return false;
        AirOutputBinding ob;
        if (!entry_.outputs.empty()) {
            ob = entry_.outputs[0];
        } else {
            ob.is_position = (entry_.stage == AIR2V3D_STAGE_VERTEX);
            ob.is_render_target = (entry_.stage == AIR2V3D_STAGE_FRAGMENT);
            ob.index = 0;
            ob.location = 0;
            ob.name = ob.is_position ? "position" : "color0";
        }
        emit_one(val, ob, rv->getType());
        return true;
    }

    bool translate_block(llvm::BasicBlock &bb, std::string &err) {
        for (llvm::Instruction &inst : bb) {
            if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
                nir_def *lhs = get_value(bo->getOperand(0), err);
                nir_def *rhs = get_value(bo->getOperand(1), err);
                if (!lhs || !rhs) return false;
                switch (bo->getOpcode()) {
                    case llvm::Instruction::FAdd: values_[&inst] = nir_fadd(&b_, lhs, rhs); break;
                    case llvm::Instruction::FSub: values_[&inst] = nir_fsub(&b_, lhs, rhs); break;
                    case llvm::Instruction::FMul: values_[&inst] = nir_fmul(&b_, lhs, rhs); break;
                    case llvm::Instruction::FDiv: values_[&inst] = nir_fdiv(&b_, lhs, rhs); break;
                    case llvm::Instruction::FRem: values_[&inst] = nir_frem(&b_, lhs, rhs); break;
                    case llvm::Instruction::Add:  values_[&inst] = nir_iadd(&b_, lhs, rhs); break;
                    case llvm::Instruction::Sub:  values_[&inst] = nir_isub(&b_, lhs, rhs); break;
                    case llvm::Instruction::Mul:  values_[&inst] = nir_imul(&b_, lhs, rhs); break;
                    case llvm::Instruction::UDiv: values_[&inst] = nir_udiv(&b_, lhs, rhs); break;
                    case llvm::Instruction::SDiv: values_[&inst] = nir_idiv(&b_, lhs, rhs); break;
                    case llvm::Instruction::URem: values_[&inst] = nir_umod(&b_, lhs, rhs); break;
                    case llvm::Instruction::SRem: values_[&inst] = nir_irem(&b_, lhs, rhs); break;
                    case llvm::Instruction::And:  values_[&inst] = nir_iand(&b_, lhs, rhs); break;
                    case llvm::Instruction::Or:   values_[&inst] = nir_ior(&b_, lhs, rhs); break;
                    case llvm::Instruction::Xor:  values_[&inst] = nir_ixor(&b_, lhs, rhs); break;
                    case llvm::Instruction::Shl:  values_[&inst] = nir_ishl(&b_, lhs, rhs); break;
                    case llvm::Instruction::LShr: values_[&inst] = nir_ushr(&b_, lhs, rhs); break;
                    case llvm::Instruction::AShr: values_[&inst] = nir_ishr(&b_, lhs, rhs); break;
                    default:
                        err = std::string("Unsupported binary opcode: ") + bo->getOpcodeName();
                        return false;
                }
            } else if (const auto *uo = llvm::dyn_cast<llvm::UnaryOperator>(&inst)) {
                nir_def *src = get_value(uo->getOperand(0), err);
                if (!src) return false;
                if (uo->getOpcode() == llvm::Instruction::FNeg) {
                    values_[&inst] = nir_fneg(&b_, src);
                } else {
                    err = std::string("Unsupported unary opcode: ") + uo->getOpcodeName();
                    return false;
                }
            } else if (const auto *fc = llvm::dyn_cast<llvm::FCmpInst>(&inst)) {
                nir_def *a = get_value(fc->getOperand(0), err);
                nir_def *b = get_value(fc->getOperand(1), err);
                if (!a || !b) return false;
                switch (fc->getPredicate()) {
                    case llvm::CmpInst::FCMP_OEQ: case llvm::CmpInst::FCMP_UEQ: values_[&inst] = nir_feq(&b_, a, b); break;
                    case llvm::CmpInst::FCMP_ONE: case llvm::CmpInst::FCMP_UNE: values_[&inst] = nir_fneu(&b_, a, b); break;
                    case llvm::CmpInst::FCMP_OLT: case llvm::CmpInst::FCMP_ULT: values_[&inst] = nir_flt(&b_, a, b); break;
                    case llvm::CmpInst::FCMP_OLE: case llvm::CmpInst::FCMP_ULE: values_[&inst] = nir_fge(&b_, b, a); break;
                    case llvm::CmpInst::FCMP_OGT: case llvm::CmpInst::FCMP_UGT: values_[&inst] = nir_flt(&b_, b, a); break;
                    case llvm::CmpInst::FCMP_OGE: case llvm::CmpInst::FCMP_UGE: values_[&inst] = nir_fge(&b_, a, b); break;
                    default: values_[&inst] = nir_imm_false(&b_); break;
                }
            } else if (const auto *ic = llvm::dyn_cast<llvm::ICmpInst>(&inst)) {
                nir_def *a = get_value(ic->getOperand(0), err);
                nir_def *b = get_value(ic->getOperand(1), err);
                if (!a || !b) return false;
                switch (ic->getPredicate()) {
                    case llvm::CmpInst::ICMP_EQ:  values_[&inst] = nir_ieq(&b_, a, b); break;
                    case llvm::CmpInst::ICMP_NE:  values_[&inst] = nir_ine(&b_, a, b); break;
                    case llvm::CmpInst::ICMP_SLT: values_[&inst] = nir_ilt(&b_, a, b); break;
                    case llvm::CmpInst::ICMP_SLE: values_[&inst] = nir_ige(&b_, b, a); break;
                    case llvm::CmpInst::ICMP_SGT: values_[&inst] = nir_ilt(&b_, b, a); break;
                    case llvm::CmpInst::ICMP_SGE: values_[&inst] = nir_ige(&b_, a, b); break;
                    case llvm::CmpInst::ICMP_ULT: values_[&inst] = nir_ult(&b_, a, b); break;
                    case llvm::CmpInst::ICMP_ULE: values_[&inst] = nir_uge(&b_, b, a); break;
                    case llvm::CmpInst::ICMP_UGT: values_[&inst] = nir_ult(&b_, b, a); break;
                    case llvm::CmpInst::ICMP_UGE: values_[&inst] = nir_uge(&b_, a, b); break;
                    default: values_[&inst] = nir_imm_false(&b_); break;
                }
            } else if (const auto *sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
                nir_def *c = get_value(sel->getCondition(), err);
                nir_def *t = get_value(sel->getTrueValue(), err);
                nir_def *f = get_value(sel->getFalseValue(), err);
                if (!c || !t || !f) return false;
                values_[&inst] = nir_bcsel(&b_, c, t, f);
            } else if (const auto *ee = llvm::dyn_cast<llvm::ExtractElementInst>(&inst)) {
                nir_def *vec = get_value(ee->getVectorOperand(), err);
                const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(ee->getIndexOperand());
                if (!vec || !ci) {
                    err = "Dynamic extractelement index not yet lowered";
                    return false;
                }
                values_[&inst] = nir_channel(&b_, vec, static_cast<unsigned>(ci->getZExtValue()));
            } else if (const auto *ie = llvm::dyn_cast<llvm::InsertElementInst>(&inst)) {
                const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(ie->getOperand(2));
                nir_def *val = get_value(ie->getOperand(1), err);
                if (!ci || !val) return false;
                unsigned n = llvm_num_components(ie->getType());
                unsigned idx = static_cast<unsigned>(ci->getZExtValue());
                nir_def *base = llvm::isa<llvm::UndefValue>(ie->getOperand(0))
                                    ? nir_imm_zero(&b_, n, val->bit_size)
                                    : get_value(ie->getOperand(0), err);
                if (!base) return false;
                nir_def *ch[4]{};
                for (unsigned k = 0; k < n; ++k) {
                    ch[k] = (k == idx) ? val : nir_channel(&b_, base, k);
                }
                values_[&inst] = nir_vec(&b_, ch, n);
            } else if (const auto *sv = llvm::dyn_cast<llvm::ShuffleVectorInst>(&inst)) {
                nir_def *v0 = get_value(sv->getOperand(0), err);
                nir_def *v1 = llvm::isa<llvm::UndefValue>(sv->getOperand(1))
                                  ? v0
                                  : get_value(sv->getOperand(1), err);
                if (!v0 || !v1) return false;
                unsigned n0 = v0->num_components;
                auto mask = sv->getShuffleMask();
                unsigned out_n = std::min<unsigned>(static_cast<unsigned>(mask.size()), 4u);
                nir_def *ch[4]{};
                for (unsigned k = 0; k < out_n; ++k) {
                    int m = mask[k];
                    if (m < 0) {
                        ch[k] = nir_imm_zero(&b_, 1, v0->bit_size);
                    } else if (static_cast<unsigned>(m) < n0) {
                        ch[k] = nir_channel(&b_, v0, static_cast<unsigned>(m));
                    } else {
                        ch[k] = nir_channel(&b_, v1, static_cast<unsigned>(m) - n0);
                    }
                }
                values_[&inst] = nir_vec(&b_, ch, out_n);
            } else if (const auto *iv = llvm::dyn_cast<llvm::InsertValueInst>(&inst)) {
                auto *st = llvm::dyn_cast<llvm::StructType>(iv->getType());
                if (!st || iv->getNumIndices() != 1) {
                    err = "Nested insertvalue not supported";
                    return false;
                }
                std::vector<nir_def *> fields(st->getNumElements(), nullptr);
                if (auto it = structs_.find(iv->getAggregateOperand()); it != structs_.end()) {
                    fields = it->second;
                }
                nir_def *elem = get_value(iv->getInsertedValueOperand(), err);
                if (!elem) return false;
                fields[iv->getIndices()[0]] = elem;
                structs_[&inst] = std::move(fields);
            } else if (const auto *ev = llvm::dyn_cast<llvm::ExtractValueInst>(&inst)) {
                auto it = structs_.find(ev->getAggregateOperand());
                if (it == structs_.end() || ev->getNumIndices() != 1) {
                    err = "extractvalue on untracked struct";
                    return false;
                }
                values_[&inst] = it->second[ev->getIndices()[0]];
            } else if (const auto *cast = llvm::dyn_cast<llvm::CastInst>(&inst)) {
                if (cast->getType()->isPointerTy()) {
                    ptrs_[&inst] = resolve_ptr(cast->getOperand(0));
                } else {
                    nir_def *src = get_value(cast->getOperand(0), err);
                    if (!src) return false;
                    unsigned dst_bits = llvm_scalar_bits(cast->getType());
                    switch (cast->getOpcode()) {
                        case llvm::Instruction::SIToFP:  values_[&inst] = nir_i2fN(&b_, src, dst_bits); break;
                        case llvm::Instruction::UIToFP:  values_[&inst] = nir_u2fN(&b_, src, dst_bits); break;
                        case llvm::Instruction::FPToSI:  values_[&inst] = nir_f2iN(&b_, src, dst_bits); break;
                        case llvm::Instruction::FPToUI:  values_[&inst] = nir_f2uN(&b_, src, dst_bits); break;
                        case llvm::Instruction::FPExt:   values_[&inst] = nir_f2fN(&b_, src, dst_bits); break;
                        case llvm::Instruction::FPTrunc: values_[&inst] = nir_f2fN(&b_, src, dst_bits); break;
                        case llvm::Instruction::SExt:    values_[&inst] = nir_i2iN(&b_, src, dst_bits); break;
                        case llvm::Instruction::ZExt:    values_[&inst] = nir_u2uN(&b_, src, dst_bits); break;
                        case llvm::Instruction::Trunc:   values_[&inst] = nir_u2uN(&b_, src, dst_bits); break;
                        case llvm::Instruction::BitCast: values_[&inst] = src; break;
                        default:                         values_[&inst] = src; break;
                    }
                }
            } else if (const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst)) {
                PtrBinding base = resolve_ptr(gep->getPointerOperand());
                if (base.kind == PtrBinding::Kind::Invalid) {
                    err = "GEP on untracked pointer base";
                    return false;
                }
                nir_def *off = base.byte_offset ? base.byte_offset : nir_imm_int(&b_, 0);
                llvm::Type *cur_ty = gep->getSourceElementType();
                for (unsigned idx_i = 0; idx_i < gep->getNumIndices(); ++idx_i) {
                    const llvm::Value *idx_val = gep->getOperand(1 + idx_i);
                    if (idx_i == 0) {
                        uint64_t stride = dl_.getTypeAllocSize(cur_ty);
                        nir_def *idx_d = nir_u2u32(&b_, get_value(idx_val, err));
                        off = nir_iadd(&b_, off, nir_imul_imm(&b_, idx_d, static_cast<uint32_t>(stride)));
                    } else if (auto *st = llvm::dyn_cast<llvm::StructType>(cur_ty)) {
                        const auto *ci = llvm::cast<llvm::ConstantInt>(idx_val);
                        unsigned field = static_cast<unsigned>(ci->getZExtValue());
                        uint64_t f_off = dl_.getStructLayout(st)->getElementOffset(field);
                        off = nir_iadd_imm(&b_, off, static_cast<uint32_t>(f_off));
                        cur_ty = st->getElementType(field);
                    } else if (auto *at = llvm::dyn_cast<llvm::ArrayType>(cur_ty)) {
                        cur_ty = at->getElementType();
                        uint64_t stride = dl_.getTypeAllocSize(cur_ty);
                        nir_def *idx_d = nir_u2u32(&b_, get_value(idx_val, err));
                        off = nir_iadd(&b_, off, nir_imul_imm(&b_, idx_d, static_cast<uint32_t>(stride)));
                    } else if (auto *vt = llvm::dyn_cast<llvm::FixedVectorType>(cur_ty)) {
                        cur_ty = vt->getElementType();
                        uint64_t stride = dl_.getTypeAllocSize(cur_ty);
                        nir_def *idx_d = nir_u2u32(&b_, get_value(idx_val, err));
                        off = nir_iadd(&b_, off, nir_imul_imm(&b_, idx_d, static_cast<uint32_t>(stride)));
                    }
                }
                base.byte_offset = off;
                ptrs_[&inst] = base;
            } else if (const auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst)) {
                nir_variable *lv = nir_local_variable_create(
                    nir_shader_get_entrypoint(shader_), llvm_type_to_glsl(alloca->getAllocatedType()), "local");
                PtrBinding pb;
                pb.kind = PtrBinding::Kind::LocalAlloca;
                pb.local_var = lv;
                ptrs_[&inst] = pb;
            } else if (const auto *li = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
                PtrBinding pb = resolve_ptr(li->getPointerOperand());
                unsigned nc = llvm_num_components(li->getType());
                unsigned bits = llvm_scalar_bits(li->getType());
                if (pb.kind == PtrBinding::Kind::LocalAlloca && pb.local_var) {
                    values_[&inst] = nir_load_var(&b_, pb.local_var);
                } else if (pb.kind == PtrBinding::Kind::ConstantUbo) {
                    nir_def *off = pb.byte_offset ? pb.byte_offset : nir_imm_int(&b_, 0);
                    values_[&inst] = nir_load_ubo(&b_, nc, bits, nir_imm_int(&b_, pb.slot), off,
                                                  .align_mul = 4, .align_offset = 0, .range = ~0u);
                } else if (pb.kind == PtrBinding::Kind::DeviceSsbo) {
                    nir_def *off = pb.byte_offset ? pb.byte_offset : nir_imm_int(&b_, 0);
                    values_[&inst] = nir_load_ssbo(&b_, nc, bits, nir_imm_int(&b_, pb.slot), off,
                                                   .align_mul = 4, .align_offset = 0);
                } else {
                    err = "Load from untracked pointer binding";
                    return false;
                }
            } else if (const auto *si = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
                PtrBinding pb = resolve_ptr(si->getPointerOperand());
                nir_def *val = get_value(si->getValueOperand(), err);
                if (!val) return false;
                if (pb.kind == PtrBinding::Kind::LocalAlloca && pb.local_var) {
                    nir_store_var(&b_, pb.local_var, val, (1u << val->num_components) - 1u);
                } else if (pb.kind == PtrBinding::Kind::DeviceSsbo) {
                    nir_def *off = pb.byte_offset ? pb.byte_offset : nir_imm_int(&b_, 0);
                    nir_store_ssbo(&b_, val, nir_imm_int(&b_, pb.slot), off,
                                   .write_mask = (1u << val->num_components) - 1u,
                                   .align_mul = 4, .align_offset = 0);
                } else {
                    err = "Store to read-only or untracked pointer binding";
                    return false;
                }
            } else if (const auto *ci = llvm::dyn_cast<llvm::CallInst>(&inst)) {
                if (!translate_air_call(*ci, err)) return false;
            } else if (const auto *ri = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
                if (!emit_return_outputs(*ri, err)) return false;
            } else if (llvm::isa<llvm::UncondBrInst>(&inst) || llvm::isa<llvm::CondBrInst>(&inst)) {
                /* Unconditional fallthrough supported in linear blocks */
                continue;
            } else {
                err = std::string("Unsupported LLVM instruction: ") + inst.getOpcodeName();
                return false;
            }
        }
        return true;
    }
};

} // namespace

Air2V3DStatus translate_air_to_nir(const AirEntryPoint &entry,
                                   const Air2V3DCompileOptions &opts,
                                   const nir_shader_compiler_options *nir_opts,
                                   TranslatedNir &out,
                                   std::string &error_out) {
    AirToNirTranslator translator(entry, opts, nir_opts);
    return translator.run(out, error_out);
}

} // namespace air2v3d
