// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host 3D test for the production PM4 emitter built for Adreno 830
// (`-DNM_PM4_TARGET_A830=1`, symbols renamed to `nm_pm4_a830_*`).
// Emits a GMEM UBWC pass (2560x1440, 4 draws, 3 viewports, HW VSC binning pass)
// followed by a SYSMEM TILE6_3 depth pass through the production CommandBatch
// pipeline and exports a Mesa `.rd` stream so cffdump validates the Gen8 3D
// register encodings (RB_VIEWPORT_ZCLAMP_*_REG[0..2] array, A8XX bin-size
// registers, VPC/PC pos+attr GMEM buffers, RB_CCU_CACHE_CNTL offsets,
// GRAS_SU_CNTL / GRAS_SC_CNTL / RB_CNTL / GRAS_SC_BIN_CNTL, VSC_BIN_SIZE /
// VSC_EXPANDED_BIN_CNTL / VSC_PIPE_CONFIG and VSC_BINNING_{START,END}).

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "native_metal/command_batch.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"

extern "C" const char *nm_pm4_a830_last_error_detail(void);

namespace {

std::vector<uint8_t> build_batch(uint64_t as_gen,
                                 const std::vector<NmCommandRecord> &cmds,
                                 const std::vector<NmResourceDescriptor> &ress,
                                 const std::vector<NmRelocEntry> &rels,
                                 const std::vector<uint8_t> &payload) {
    NmCommandBatchHeader hdr{};
    hdr.magic = NM_COMMAND_BATCH_MAGIC;
    hdr.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes = sizeof(NmCommandBatchHeader);
    hdr.feature_bits = 1;
    hdr.backend_kind = NM_BACKEND_LINUX_MSM;
    hdr.flags = NM_BATCH_FLAG_RELEASE_NO_SAMPLING;
    hdr.address_space_generation = as_gen;
    hdr.batch_id = 200;
    hdr.command_count = static_cast<uint32_t>(cmds.size());
    hdr.resource_count = static_cast<uint32_t>(ress.size());
    hdr.reloc_count = static_cast<uint32_t>(rels.size());

    uint32_t off = sizeof(NmCommandBatchHeader);
    hdr.commands_offset = off;
    hdr.commands_bytes = hdr.command_count * static_cast<uint32_t>(sizeof(NmCommandRecord));
    off += hdr.commands_bytes;
    hdr.resources_offset = off;
    hdr.resources_bytes = hdr.resource_count * static_cast<uint32_t>(sizeof(NmResourceDescriptor));
    off += hdr.resources_bytes;
    hdr.relocs_offset = off;
    hdr.relocs_bytes = hdr.reloc_count * static_cast<uint32_t>(sizeof(NmRelocEntry));
    off += hdr.relocs_bytes;
    hdr.payload_offset = off;
    hdr.payload_bytes = static_cast<uint32_t>(payload.size());
    off += hdr.payload_bytes;
    hdr.total_bytes = off;

    std::vector<uint8_t> out(off, 0);
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    if (!cmds.empty()) std::memcpy(out.data() + hdr.commands_offset, cmds.data(), hdr.commands_bytes);
    if (!ress.empty()) std::memcpy(out.data() + hdr.resources_offset, ress.data(), hdr.resources_bytes);
    if (!rels.empty()) std::memcpy(out.data() + hdr.relocs_offset, rels.data(), hdr.relocs_bytes);
    if (!payload.empty()) std::memcpy(out.data() + hdr.payload_offset, payload.data(), hdr.payload_bytes);
    uint32_t crc = nm_command_batch_compute_checksum(out.data(), out.size());
    std::memcpy(out.data() + offsetof(NmCommandBatchHeader, checksum), &crc, sizeof(crc));
    return out;
}

NmResourceDescriptor make_res(uint64_t id, uint16_t kind, uint64_t va, uint64_t size,
                              uint64_t as_gen, uint16_t fmt = NM_FMT_NONE,
                              uint32_t w = 0, uint32_t h = 0, uint32_t stride = 0,
                              uint16_t layout = NM_LAYOUT_LINEAR) {
    NmResourceDescriptor d{};
    d.token.id = id;
    d.token.generation = 1;
    d.token.kind = kind;
    d.gpu_addr.va = va;
    d.gpu_addr.address_space_generation = as_gen;
    d.gpu_addr.size_bytes = size;
    d.gpu_addr.align_bytes = 4096;
    d.visibility.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
    d.visibility.cpu_access_mask = 3;
    d.visibility.gpu_access_mask = 3;
    d.layout = layout;
    d.pixel_format = fmt;
    d.width = w;
    d.height = h;
    d.stride_bytes = stride;
    return d;
}

} // namespace

int main(int argc, char **argv) {
    const char *rd_path = (argc > 1) ? argv[1] : nullptr;
    const uint64_t as_gen = 3;

    // Enable HW VSC binning for this host test process so the GMEM pass exercises
    // emit_gmem_binning_pass_begin() on A830 (runtime default gates VSC to A750).
    setenv("NATIVE_METAL_DISABLE_HW_VSC", "0", 1);
    constexpr uint32_t kGmemW = 2560;
    constexpr uint32_t kGmemH = 1440;
    NmA740Ubwc4Layout c_ubwc{};
    NmA740Ubwc4Layout d_ubwc{};
    if (nm_a740_compute_ubwc4_layout(kGmemW, kGmemH, NM_FMT_BGRA8_UNORM, 1, 1, 1, &c_ubwc) != NM_EMIT_OK ||
        nm_a740_compute_ubwc4_layout(kGmemW, kGmemH, NM_FMT_DEPTH32_FLOAT, 1, 1, 1, &d_ubwc) != NM_EMIT_OK) {
        std::fprintf(stderr, "UBWC4 layout computation failed\n");
        return 1;
    }
    NmA740Tiled63Layout d_tiled{};
    if (nm_a740_compute_tiled63_layout(512, 512, NM_FMT_DEPTH32_FLOAT, 1, 1, &d_tiled) != NM_EMIT_OK) {
        std::fprintf(stderr, "TILE6_3 layout computation failed\n");
        return 1;
    }

    std::vector<NmResourceDescriptor> ress = {
        make_res(100, NM_RES_TEXTURE_2D, 0x0000000110000000ULL, c_ubwc.total_bo_bytes, as_gen,
                 NM_FMT_BGRA8_UNORM, kGmemW, kGmemH, c_ubwc.pixel_pitch, NM_LAYOUT_UBWC_4),
        make_res(101, NM_RES_TEXTURE_2D, 0x0000000114000000ULL, d_ubwc.total_bo_bytes, as_gen,
                 NM_FMT_DEPTH32_FLOAT, kGmemW, kGmemH, d_ubwc.pixel_pitch, NM_LAYOUT_UBWC_4),
        make_res(102, NM_RES_SHADER_BINARY, 0x0000000110800000ULL, 4096, as_gen),
        make_res(103, NM_RES_SHADER_BINARY, 0x0000000110804000ULL, 4096, as_gen),
        make_res(104, NM_RES_TEXTURE_2D, 0x0000000110900000ULL, 512ULL * 512ULL * 4ULL, as_gen,
                 NM_FMT_BGRA8_UNORM, 512, 512, 2048, NM_LAYOUT_LINEAR),
        make_res(105, NM_RES_TEXTURE_2D, 0x0000000110A00000ULL, d_tiled.total_bo_bytes, as_gen,
                 NM_FMT_DEPTH32_FLOAT, 512, 512, d_tiled.pixel_pitch, NM_LAYOUT_TILED_6_3),
        make_res(106, NM_RES_BUFFER, 0x0000000110B00000ULL, 4096, as_gen),
    };

    std::vector<uint8_t> payload;
    auto push_pod = [&](const auto &v) -> std::pair<uint32_t, uint32_t> {
        const uint32_t off = static_cast<uint32_t>(payload.size());
        const uint32_t sz = static_cast<uint32_t>(sizeof(v));
        payload.resize(off + sz);
        std::memcpy(payload.data() + off, &v, sz);
        return {off, sz};
    };

    NmRenderPassBeginPayload rp_gmem{};
    rp_gmem.render_mode = NM_RENDER_MODE_GMEM;
    rp_gmem.color_count = 1;
    rp_gmem.has_depth_stencil = 1;
    rp_gmem.sample_count = 1;
    rp_gmem.render_width = kGmemW;
    rp_gmem.render_height = kGmemH;
    rp_gmem.colors[0].va = ress[0].gpu_addr.va;
    rp_gmem.colors[0].size_bytes = ress[0].gpu_addr.size_bytes;
    rp_gmem.colors[0].width = kGmemW;
    rp_gmem.colors[0].height = kGmemH;
    rp_gmem.colors[0].stride_bytes = c_ubwc.pixel_pitch;
    rp_gmem.colors[0].array_pitch_bytes = c_ubwc.pixel_layer_size;
    rp_gmem.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp_gmem.colors[0].layout = NM_LAYOUT_UBWC_4;
    rp_gmem.colors[0].load_action = NM_LOAD_ACTION_LOAD;
    rp_gmem.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp_gmem.depth_stencil.va = ress[1].gpu_addr.va;
    rp_gmem.depth_stencil.size_bytes = ress[1].gpu_addr.size_bytes;
    rp_gmem.depth_stencil.width = kGmemW;
    rp_gmem.depth_stencil.height = kGmemH;
    rp_gmem.depth_stencil.stride_bytes = d_ubwc.pixel_pitch;
    rp_gmem.depth_stencil.array_pitch_bytes = d_ubwc.pixel_layer_size;
    rp_gmem.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
    rp_gmem.depth_stencil.layout = NM_LAYOUT_UBWC_4;
    rp_gmem.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
    rp_gmem.depth_stencil.store_action = NM_STORE_ACTION_STORE;
    rp_gmem.depth_stencil.clear_value[0] = 0x3F800000u;
    auto [rpg_off, rpg_sz] = push_pod(rp_gmem);

    NmRenderPassBeginPayload rp_sys{};
    rp_sys.render_mode = NM_RENDER_MODE_SYSMEM;
    rp_sys.color_count = 1;
    rp_sys.has_depth_stencil = 1;
    rp_sys.sample_count = 1;
    rp_sys.render_width = 512;
    rp_sys.render_height = 512;
    rp_sys.colors[0].va = ress[4].gpu_addr.va;
    rp_sys.colors[0].size_bytes = ress[4].gpu_addr.size_bytes;
    rp_sys.colors[0].width = 512;
    rp_sys.colors[0].height = 512;
    rp_sys.colors[0].stride_bytes = 2048;
    rp_sys.colors[0].array_pitch_bytes = 512ULL * 512ULL * 4ULL;
    rp_sys.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp_sys.colors[0].layout = NM_LAYOUT_LINEAR;
    rp_sys.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp_sys.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp_sys.colors[0].clear_value[0] = 0x3F000000u;
    rp_sys.colors[0].clear_value[3] = 0x3F800000u;
    rp_sys.depth_stencil.va = ress[5].gpu_addr.va;
    rp_sys.depth_stencil.size_bytes = ress[5].gpu_addr.size_bytes;
    rp_sys.depth_stencil.width = 512;
    rp_sys.depth_stencil.height = 512;
    rp_sys.depth_stencil.stride_bytes = d_tiled.pixel_pitch;
    rp_sys.depth_stencil.array_pitch_bytes = d_tiled.layer_size;
    rp_sys.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
    rp_sys.depth_stencil.layout = NM_LAYOUT_TILED_6_3;
    rp_sys.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
    rp_sys.depth_stencil.store_action = NM_STORE_ACTION_STORE;
    rp_sys.depth_stencil.clear_value[0] = 0x3F800000u;
    auto [rps_off, rps_sz] = push_pod(rp_sys);

    NmRenderPipelinePayload pso{};
    pso.vs_va = ress[2].gpu_addr.va;
    pso.fs_va = ress[3].gpu_addr.va;
    pso.vs_instrlen = 4;
    pso.fs_instrlen = 4;
    pso.vs_full_regs = 4;
    pso.fs_full_regs = 4;
    pso.vpc_stride = 4;
    pso.pos_loc = 0;
    pso.psize_loc = 255;
    pso.vs_out_count = 1;
    pso.ps_ij_persp_pixel_regid = 0xFC;
    pso.vfd_vertex_regid = 0;
    pso.vfd_instance_regid = 0xFC;
    pso.mrt0_format = NM_FMT_BGRA8_UNORM;
    pso.cull_mode = NM_CULL_BACK;
    pso.color_write_mask = 0xFu;
    auto [pso_off, pso_sz] = push_pod(pso);

    NmVertexInputPayload vi{};
    vi.binding_count = 1;
    vi.attr_count = 2;
    vi.bindings[0].va = ress[6].gpu_addr.va;
    vi.bindings[0].size_bytes = 4096;
    vi.bindings[0].stride = 28;
    vi.attrs[0].buffer_index = 0;
    vi.attrs[0].offset = 0;
    vi.attrs[0].vertex_format = NM_VTX_FMT_FLOAT3;
    vi.attrs[0].dst_regid = 0;
    vi.attrs[1].buffer_index = 0;
    vi.attrs[1].offset = 12;
    vi.attrs[1].vertex_format = NM_VTX_FMT_FLOAT4;
    vi.attrs[1].dst_regid = 4;
    auto [vi_off, vi_sz] = push_pod(vi);

    // A830/Gen8: per-viewport 16-slot RB_VIEWPORT_ZCLAMP_{MIN,MAX}_REG array. Emit 3 viewports
    // with distinct depth ranges so cffdump verifies slots [0], [1] and [2] are all programmed.
    NmViewportScissorPayload vp_gmem[3]{};
    for (uint32_t vi = 0; vi < 3u; ++vi) {
        vp_gmem[vi].origin_x = 0.0f;
        vp_gmem[vi].origin_y = 0.0f;
        vp_gmem[vi].width = (float)kGmemW;
        vp_gmem[vi].height = (float)kGmemH;
        vp_gmem[vi].znear = (vi == 0u) ? 0.0f : 0.125f * (float)vi;
        vp_gmem[vi].zfar = (vi == 0u) ? 1.0f : 0.75f + 0.125f * (float)vi;
        vp_gmem[vi].scissor_x = 0;
        vp_gmem[vi].scissor_y = 0;
        vp_gmem[vi].scissor_w = kGmemW;
        vp_gmem[vi].scissor_h = kGmemH;
        vp_gmem[vi].viewport_index = vi;
        vp_gmem[vi].viewport_count = 3;
        vp_gmem[vi].guardband_horz = 446;
        vp_gmem[vi].guardband_vert = 446;
    }
    auto [vpg_off, vpg_sz] = push_pod(vp_gmem);

    NmViewportScissorPayload vp_sys{};
    vp_sys.origin_x = 0.0f;
    vp_sys.origin_y = 0.0f;
    vp_sys.width = 512.0f;
    vp_sys.height = 512.0f;
    vp_sys.znear = 0.0f;
    vp_sys.zfar = 1.0f;
    vp_sys.scissor_x = 0;
    vp_sys.scissor_y = 0;
    vp_sys.scissor_w = 512;
    vp_sys.scissor_h = 512;
    vp_sys.viewport_index = 0;
    vp_sys.guardband_horz = 446;
    vp_sys.guardband_vert = 446;
    auto [vps_off, vps_sz] = push_pod(vp_sys);

    NmDepthStencilPayload ds{};
    ds.depth_test_enable = 1;
    ds.depth_write_enable = 1;
    ds.depth_compare_func = NM_COMPARE_LESS;
    auto [ds_off, ds_sz] = push_pod(ds);

    std::vector<NmCommandRecord> cmds;
    std::vector<NmRelocEntry> rels;

    auto add_pass = [&](uint32_t pass_id, uint32_t res0, uint32_t res1,
                        uint32_t rp_off, uint32_t rp_sz,
                        uint32_t vp_off, uint32_t vp_sz, uint32_t draw_count) {
        const uint32_t first_cmd = static_cast<uint32_t>(cmds.size());
        NmCommandRecord bp{};
        bp.opcode = NM_CMD_BEGIN_PASS;
        bp.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        bp.pass_id = pass_id;
        bp.resource_start = res0;
        bp.resource_count = 2;
        bp.payload_offset = rp_off;
        bp.payload_bytes = rp_sz;
        bp.inline_args[0] = pass_id;
        bp.inline_args[1] = 1;
        cmds.push_back(bp);
        rels.push_back(NmRelocEntry{first_cmd, res0, 0, ress[res0].gpu_addr.va, 2, 0});
        rels.push_back(NmRelocEntry{first_cmd, res1, 0, ress[res1].gpu_addr.va, 2, 0});

        NmCommandRecord bind{};
        bind.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        bind.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        bind.pass_id = pass_id;
        bind.resource_start = 2;
        bind.resource_count = 2;
        bind.payload_offset = pso_off;
        bind.payload_bytes = pso_sz;
        cmds.push_back(bind);
        const uint32_t bind_idx = static_cast<uint32_t>(cmds.size() - 1);
        rels.push_back(NmRelocEntry{bind_idx, 2, 0, ress[2].gpu_addr.va, 4, 0});
        rels.push_back(NmRelocEntry{bind_idx, 3, 0, ress[3].gpu_addr.va, 4, 0});

        NmCommandRecord vb{};
        vb.opcode = NM_CMD_SET_VERTEX_BUFFERS;
        vb.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        vb.pass_id = pass_id;
        vb.resource_start = 6;
        vb.resource_count = 1;
        vb.payload_offset = vi_off;
        vb.payload_bytes = vi_sz;
        cmds.push_back(vb);
        const uint32_t vb_idx = static_cast<uint32_t>(cmds.size() - 1);
        rels.push_back(NmRelocEntry{vb_idx, 6, 0, ress[6].gpu_addr.va, 1, 0});

        NmCommandRecord vp{};
        vp.opcode = NM_CMD_SET_VIEWPORT_SCISSOR;
        vp.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        vp.pass_id = pass_id;
        vp.payload_offset = vp_off;
        vp.payload_bytes = vp_sz;
        cmds.push_back(vp);

        NmCommandRecord dsc{};
        dsc.opcode = NM_CMD_SET_DEPTH_STENCIL_STATE;
        dsc.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        dsc.pass_id = pass_id;
        dsc.payload_offset = ds_off;
        dsc.payload_bytes = ds_sz;
        cmds.push_back(dsc);

        for (uint32_t di = 0; di < draw_count; ++di) {
            NmCommandRecord dr{};
            dr.opcode = NM_CMD_DRAW_PRIMITIVES;
            dr.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
            dr.pass_id = pass_id;
            dr.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
            dr.inline_args[1] = 3ULL << 32;
            dr.inline_args[2] = 1ULL;
            cmds.push_back(dr);
        }

        NmCommandRecord ep{};
        ep.opcode = NM_CMD_END_PASS;
        ep.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        ep.pass_id = pass_id;
        ep.inline_args[0] = pass_id;
        cmds.push_back(ep);
    };

    // 4 draws on the multi-tile GMEM pass so HW VSC binning is eligible on A830.
    add_pass(1, 0, 1, rpg_off, rpg_sz, vpg_off, vpg_sz, 4);
    add_pass(2, 4, 5, rps_off, rps_sz, vps_off, vps_sz, 1);

    auto batch = build_batch(as_gen, cmds, ress, rels, payload);
    NmPm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 4096;
    cfg.max_bo_refs_per_ib = 256;
    cfg.max_relocs_per_ib = 1024;
    cfg.max_segments = 128;
    cfg.chip_id = NM_ADRENO830_CHIP_ID;
    cfg.flags = NM_PM4_EMIT_FLAG_GMEM_IB2;
    cfg.vsc_bo_va = 0x0000000120000000ULL;
    cfg.vsc_bo_bytes = 0x00800000u;
    NmPm4SegmentedResult res{};
    NmEmitStatus st = nm_pm4_a830_emit_batch(batch.data(), batch.size(), as_gen, &cfg, &res);
    if (st != NM_EMIT_OK) {
        std::fprintf(stderr, "nm_pm4_a830_emit_batch(3D) failed: status=%d detail=%s\n",
                     static_cast<int>(st), nm_pm4_a830_last_error_detail());
        return 1;
    }
    if (res.segment_count < 1u || res.word_count < 400u) {
        std::fprintf(stderr, "unexpected 3D result: segments=%u words=%u\n",
                     res.segment_count, res.word_count);
        return 1;
    }
    if (rd_path) {
        st = nm_pm4_a830_write_rd(&res, 0x0000000105000000ULL, rd_path);
        if (st != NM_EMIT_OK) {
            std::fprintf(stderr, "write_rd failed: %d\n", static_cast<int>(st));
            return 1;
        }
    }
    std::printf("PASS: A830 production emitter 3D gmem+sysmem: segments=%u words=%u bo_refs=%u relocs=%u\n",
                res.segment_count, res.word_count, res.bo_ref_count, res.reloc_count);
    nm_pm4_a830_result_free(&res);
    return 0;
}
