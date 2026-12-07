#include "air_module.hpp"

#include <llvm/AsmParser/Parser.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Type.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SourceMgr.h>

#include <cstring>

namespace air2v3d {

namespace {

std::string md_string(const llvm::Metadata *md) {
    if (const auto *s = llvm::dyn_cast_or_null<llvm::MDString>(md)) {
        return s->getString().str();
    }
    return {};
}

int64_t md_int(const llvm::Metadata *md, int64_t fallback = -1) {
    if (const auto *cam = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(md)) {
        if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(cam->getValue())) {
            return ci->getSExtValue();
        }
    }
    return fallback;
}

uint32_t type_component_count(const llvm::Type *ty) {
    if (!ty) return 4;
    if (const auto *vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
        return vt->getNumElements();
    }
    if (ty->isFloatingPointTy() || ty->isIntegerTy()) {
        return 1;
    }
    return 4;
}

/* Locate an embedded LLVM bitcode payload inside an Apple .metallib ("MTLB") container. */
bool extract_metallib_bitcode(const uint8_t *data, size_t size, const uint8_t *&out_ptr, size_t &out_len) {
    if (size < 64 || std::memcmp(data, "MTLB", 4) != 0) {
        return false;
    }
    /* Apple MTLB headers store bitcode sections starting with the LLVM bitcode wrapper
     * magic (0x0B17C0DE LE = DE C0 17 0B) or raw bitcode magic ('B','C',0xC0,0xDE). */
    for (size_t i = 16; i + 8 <= size; i += 4) {
        if (data[i] == 0xDE && data[i + 1] == 0xC0 && data[i + 2] == 0x17 && data[i + 3] == 0x0B) {
            uint32_t bc_off = 0, bc_sz = 0;
            std::memcpy(&bc_off, data + i + 8, 4);
            std::memcpy(&bc_sz, data + i + 12, 4);
            if (bc_off >= 20 && i + bc_off + bc_sz <= size && bc_sz > 0) {
                out_ptr = data + i;
                out_len = bc_off + bc_sz;
                return true;
            }
        }
        if (data[i] == 'B' && data[i + 1] == 'C' && data[i + 2] == 0xC0 && data[i + 3] == 0xDE) {
            out_ptr = data + i;
            out_len = size - i;
            return true;
        }
    }
    return false;
}

void parse_param_node(const llvm::MDNode *node, const llvm::Function *fn, AirEntryPoint &entry) {
    if (!node || node->getNumOperands() < 2) return;

    int64_t argno = md_int(node->getOperand(0));
    if (argno < 0 || static_cast<size_t>(argno) >= fn->arg_size()) return;

    unsigned idx = 1;
    std::string kind = md_string(node->getOperand(idx));
    if (kind == "air.function_constant" && node->getNumOperands() >= 4) {
        idx = 3;
        kind = md_string(node->getOperand(idx));
    }

    AirParamBinding param;
    param.arg_index = static_cast<uint32_t>(argno);
    param.components = type_component_count(fn->getArg(param.arg_index)->getType());

    /* Parse optional positional integer index (e.g., [[buffer(n)]], [[texture(n)]]) */
    unsigned kv_start = idx + 1;
    if (kv_start < node->getNumOperands()) {
        int64_t pos_idx = md_int(node->getOperand(kv_start));
        if (pos_idx >= 0) {
            param.metal_index = static_cast<uint32_t>(pos_idx);
            param.location = static_cast<uint32_t>(pos_idx);
            kv_start++;
        }
    }

    /* Parse key/value pairs ("air.location_index", "air.arg_name", etc.) */
    for (unsigned i = kv_start; i < node->getNumOperands(); ++i) {
        std::string key = md_string(node->getOperand(i));
        if (key == "air.location_index" && i + 1 < node->getNumOperands()) {
            int64_t loc = md_int(node->getOperand(++i));
            if (loc >= 0) {
                param.location = static_cast<uint32_t>(loc);
                param.metal_index = static_cast<uint32_t>(loc);
            }
        } else if (key == "air.arg_name" && i + 1 < node->getNumOperands()) {
            param.name = md_string(node->getOperand(++i));
        }
    }

    if (param.name.empty()) {
        param.name = fn->getArg(param.arg_index)->getName().str();
    }

    if (kind == "air.buffer") {
        unsigned addrspace = 0;
        if (const auto *pt = llvm::dyn_cast<llvm::PointerType>(fn->getArg(param.arg_index)->getType())) {
            addrspace = pt->getAddressSpace();
        }
        param.semantic = (addrspace == 2) ? ArgSemantic::BufferConstant : ArgSemantic::BufferDevice;
    } else if (kind == "air.texture") {
        param.semantic = ArgSemantic::Texture2D;
    } else if (kind == "air.sampler") {
        param.semantic = ArgSemantic::Sampler;
    } else if (kind == "air.vertex_input" || kind == "air.fragment_input") {
        param.semantic = ArgSemantic::StageIn;
    } else if (kind == "air.vertex_id") {
        param.semantic = ArgSemantic::VertexId;
    } else if (kind == "air.instance_id") {
        param.semantic = ArgSemantic::InstanceId;
    } else if (kind == "air.position") {
        param.semantic = ArgSemantic::Position;
    } else if (kind == "air.front_facing") {
        param.semantic = ArgSemantic::FrontFacing;
    } else if (kind == "air.sample_id") {
        param.semantic = ArgSemantic::SampleId;
    } else if (kind == "air.thread_position_in_grid") {
        param.semantic = ArgSemantic::ThreadPosInGrid;
    } else if (kind == "air.thread_position_in_threadgroup") {
        param.semantic = ArgSemantic::ThreadPosInThreadgroup;
    } else if (kind == "air.threadgroup_position_in_grid") {
        param.semantic = ArgSemantic::ThreadgroupPosInGrid;
    } else if (kind == "air.thread_index_in_threadgroup") {
        param.semantic = ArgSemantic::ThreadIndexInThreadgroup;
    }

    entry.params.push_back(std::move(param));
}

void parse_output_node(const llvm::MDNode *node, uint32_t ordinal, AirEntryPoint &entry) {
    if (!node || node->getNumOperands() < 1) return;

    unsigned idx = 0;
    std::string kind = md_string(node->getOperand(idx));
    if (kind == "air.function_constant" && node->getNumOperands() >= 3) {
        idx = 2;
        kind = md_string(node->getOperand(idx));
    }

    AirOutputBinding out;
    out.index = ordinal;
    out.location = ordinal;

    if (kind == "air.position") {
        out.is_position = true;
        out.name = "position";
        out.components = 4;
    } else if (kind == "air.point_size") {
        out.is_point_size = true;
        out.name = "point_size";
        out.components = 1;
    } else if (kind == "air.render_target") {
        out.is_render_target = true;
        int64_t rt = (idx + 1 < node->getNumOperands()) ? md_int(node->getOperand(idx + 1), 0) : 0;
        out.index = static_cast<uint32_t>(rt >= 0 ? rt : 0);
        out.location = out.index;
        out.name = "color" + std::to_string(out.index);
        out.components = 4;
    } else if (kind == "air.depth") {
        out.is_depth = true;
        out.name = "depth";
        out.components = 1;
    } else {
        /* Generic user varying output (e.g., "air.vertex_output") */
        for (unsigned i = idx + 1; i < node->getNumOperands(); ++i) {
            std::string key = md_string(node->getOperand(i));
            if (key == "air.location_index" && i + 1 < node->getNumOperands()) {
                int64_t loc = md_int(node->getOperand(++i));
                if (loc >= 0) out.location = static_cast<uint32_t>(loc);
            } else if (key == "air.arg_name" && i + 1 < node->getNumOperands()) {
                out.name = md_string(node->getOperand(++i));
            }
        }
        if (out.name.empty()) {
            out.name = "varying" + std::to_string(out.location);
        }
    }

    entry.outputs.push_back(std::move(out));
}

void collect_stage_entries(const llvm::Module &mod,
                           const char *md_name,
                           Air2V3DStage stage,
                           std::vector<AirEntryPoint> &entries) {
    const llvm::NamedMDNode *nmd = mod.getNamedMetadata(md_name);
    if (!nmd) return;

    for (const llvm::MDNode *fn_md : nmd->operands()) {
        if (!fn_md || fn_md->getNumOperands() < 1) continue;
        const auto *vam = llvm::dyn_cast_or_null<llvm::ValueAsMetadata>(fn_md->getOperand(0));
        auto *fn = vam ? llvm::dyn_cast_or_null<llvm::Function>(vam->getValue()) : nullptr;
        if (!fn || fn->isDeclaration()) continue;

        AirEntryPoint entry;
        entry.stage = stage;
        entry.function = fn;
        entry.name = fn->getName().str();

        /* Operand 1: output metadata list; Operand 2: input parameter metadata list */
        if (fn_md->getNumOperands() >= 2) {
            if (const auto *outs = llvm::dyn_cast_or_null<llvm::MDNode>(fn_md->getOperand(1))) {
                for (unsigned i = 0; i < outs->getNumOperands(); ++i) {
                    parse_output_node(llvm::dyn_cast_or_null<llvm::MDNode>(outs->getOperand(i)), i, entry);
                }
            }
        }
        if (fn_md->getNumOperands() >= 3) {
            if (const auto *ins = llvm::dyn_cast_or_null<llvm::MDNode>(fn_md->getOperand(2))) {
                for (unsigned i = 0; i < ins->getNumOperands(); ++i) {
                    parse_param_node(llvm::dyn_cast_or_null<llvm::MDNode>(ins->getOperand(i)), fn, entry);
                }
            }
        }

        entries.push_back(std::move(entry));
    }
}

} // namespace

Air2V3DStatus parse_air_module(const void *bytes,
                               size_t size,
                               ParsedAirModule &out,
                               std::string &error_out) {
    if (!bytes || size < 4) {
        error_out = "Input AIR buffer is empty or truncated";
        return AIR2V3D_ERR_INVALID_ARG;
    }

    const auto *raw = static_cast<const uint8_t *>(bytes);
    const uint8_t *payload = raw;
    size_t payload_len = size;

    /* Unwrap Apple .metallib container if present */
    extract_metallib_bitcode(raw, size, payload, payload_len);

    out.llvm_ctx = std::make_unique<llvm::LLVMContext>();
    llvm::StringRef ref(reinterpret_cast<const char *>(payload), payload_len);
    auto mem_buf = llvm::MemoryBuffer::getMemBuffer(ref, "air_input", /*RequiresNullTerminator=*/false);

    const bool is_bitcode =
        (payload_len >= 4 && payload[0] == 'B' && payload[1] == 'C' && payload[2] == 0xC0 && payload[3] == 0xDE) ||
        (payload_len >= 4 && payload[0] == 0xDE && payload[1] == 0xC0 && payload[2] == 0x17 && payload[3] == 0x0B);

    if (is_bitcode) {
        auto parsed = llvm::parseBitcodeFile(mem_buf->getMemBufferRef(), *out.llvm_ctx);
        if (!parsed) {
            error_out = "LLVM bitcode parse failed: " + llvm::toString(parsed.takeError());
            return AIR2V3D_ERR_PARSE_FAILED;
        }
        out.module = std::move(*parsed);
    } else {
        /* Parse human-readable LLVM IR (.ll) — great for unit tests and CLI inspection */
        llvm::SMDiagnostic diag;
        auto nt_buf = llvm::MemoryBuffer::getMemBufferCopy(ref, "air_input.ll");
        out.module = llvm::parseAssembly(nt_buf->getMemBufferRef(), diag, *out.llvm_ctx);
        if (!out.module) {
            error_out = "LLVM IR assembly parse failed at line " + std::to_string(diag.getLineNo()) +
                        ": " + diag.getMessage().str();
            return AIR2V3D_ERR_PARSE_FAILED;
        }
    }

    collect_stage_entries(*out.module, "air.vertex", AIR2V3D_STAGE_VERTEX, out.entries);
    collect_stage_entries(*out.module, "air.fragment", AIR2V3D_STAGE_FRAGMENT, out.entries);
    collect_stage_entries(*out.module, "air.kernel", AIR2V3D_STAGE_COMPUTE, out.entries);

    /* Fallback if IR lacks !air.* metadata: synthesize entry points from defined functions */
    if (out.entries.empty()) {
        for (llvm::Function &fn : *out.module) {
            if (fn.isDeclaration()) continue;
            AirEntryPoint entry;
            entry.stage = AIR2V3D_STAGE_FRAGMENT;
            entry.function = &fn;
            entry.name = fn.getName().str();
            out.entries.push_back(std::move(entry));
        }
    }

    return AIR2V3D_OK;
}

const AirEntryPoint *select_entry_point(const ParsedAirModule &parsed,
                                        Air2V3DStage requested_stage,
                                        const char *requested_name) {
    for (const auto &e : parsed.entries) {
        if (requested_name && requested_name[0] != '\0' && e.name != requested_name) {
            continue;
        }
        if (requested_stage != AIR2V3D_STAGE_AUTO && e.stage != requested_stage) {
            continue;
        }
        return &e;
    }
    return nullptr;
}

} // namespace air2v3d
