// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host smoke test for the production PM4 emitter built for Adreno 830
// (`-DNM_PM4_TARGET_A830=1`, symbols renamed to `nm_pm4_a830_*`).
// Builds a compute + buffer blit batch, emits it through the production CommandBatch
// pipeline, exports a Mesa `.rd` stream (`RD_CHIP_ID = 0x44050000`) and lets cffdump
// validate every packet/register against pinned Mesa 85fda3b36405.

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
    hdr.batch_id = 100;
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
    const uint64_t as_gen = 1;

    std::vector<NmResourceDescriptor> ress = {
        make_res(1, NM_RES_SHADER_BINARY, 0x0000000100100000ULL, 4096, as_gen),
        make_res(2, NM_RES_DESCRIPTOR_POOL, 0x0000000100200000ULL, 65536, as_gen),
        make_res(3, NM_RES_BUFFER, 0x0000000100300000ULL, 4096, as_gen),
        make_res(4, NM_RES_BUFFER, 0x0000000100400000ULL, 4096, as_gen),
        make_res(5, NM_RES_BUFFER, 0x0000000100700000ULL, 4096, as_gen),
    };

    NM_PM4_NS::NmComputePipelineReflection refl{};
    refl.instrlen = 16;
    refl.shared_size_bytes = 4096;
    refl.threadsize_mode = 0;
    refl.flags = NM_PM4_NS::NM_CS_REFLECT_EARLY_PREAMBLE |
                 NM_PM4_NS::NM_CS_REFLECT_BINDLESS_UAV |
                 NM_PM4_NS::NM_CS_REFLECT_WG_Z_FIRST |
                 NM_PM4_NS::NM_CS_REFLECT_WI_TILED;
    refl.local_id_regid = 0;
    refl.linear_local_id_regid = 0xFC;
    refl.wgid_constid = 0xC0;
    refl.wgsize_constid = 0xFC;
    refl.wgoffset_constid = 0xFC;
    refl.wg_tile_width = 4;
    refl.wg_tile_height = 8;

    std::vector<uint8_t> payload(sizeof(refl) + 32, 0);
    std::memcpy(payload.data(), &refl, sizeof(refl));
    uint32_t c0 = 0x3F800000u;
    uint32_t c1 = 256u;
    std::memcpy(payload.data() + sizeof(refl) + 0, &c0, 4);
    std::memcpy(payload.data() + sizeof(refl) + 4, &c1, 4);

    std::vector<NmCommandRecord> cmds;
    std::vector<NmRelocEntry> rels;

    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_BIND_COMPUTE_PIPELINE;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c.resource_start = 0;
        c.resource_count = 1;
        c.payload_offset = 0;
        c.payload_bytes = static_cast<uint32_t>(sizeof(refl));
        c.inline_args[0] = ress[0].gpu_addr.va + 0x80;
        c.inline_args[1] = 4;
        c.inline_args[2] = 8;
        c.inline_args[3] = 2;
        c.inline_args[4] = 1;
        cmds.push_back(c);
        rels.push_back(NmRelocEntry{0, 0, 0x80, ress[0].gpu_addr.va + 0x80, 4, 0});
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_DISPATCH_COMPUTE;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c.resource_start = 1;
        c.resource_count = 1;
        c.payload_offset = static_cast<uint32_t>(sizeof(refl));
        c.payload_bytes = 32;
        c.inline_args[0] = 8ULL | (8ULL << 32);
        c.inline_args[1] = 1ULL;
        c.inline_args[2] = 16ULL | (16ULL << 32);
        c.inline_args[3] = 1ULL;
        c.inline_args[4] = ress[1].gpu_addr.va;
        cmds.push_back(c);
        rels.push_back(NmRelocEntry{1, 1, 0, ress[1].gpu_addr.va, 1, 0});
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_BARRIER;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT | NM_CMD_FLAG_REQUIRES_CACHE_FLUSH |
                  NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        c.inline_args[0] = NM_STAGE_COMPUTE;
        c.inline_args[1] = NM_STAGE_BLIT;
        cmds.push_back(c);
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_BLIT_FILL_BUFFER;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c.resource_start = 2;
        c.resource_count = 1;
        c.inline_args[0] = ress[2].gpu_addr.va;
        c.inline_args[1] = 64;
        c.inline_args[2] = 0xCAFEBABEULL;
        cmds.push_back(c);
        rels.push_back(NmRelocEntry{3, 2, 0, ress[2].gpu_addr.va, 2, 0});
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_BLIT_COPY_BUFFER;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c.inline_args[0] = ress[2].gpu_addr.va;
        c.inline_args[1] = ress[3].gpu_addr.va;
        c.inline_args[2] = 32;
        cmds.push_back(c);
        rels.push_back(NmRelocEntry{4, 2, 0, ress[2].gpu_addr.va, 1, 0});
        rels.push_back(NmRelocEntry{4, 3, 0, ress[3].gpu_addr.va, 2, 0});
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_WRITE_TIMESTAMP;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c.resource_start = 3;
        c.resource_count = 1;
        c.inline_args[0] = ress[4].gpu_addr.va;
        cmds.push_back(c);
        rels.push_back(NmRelocEntry{5, 4, 0, ress[4].gpu_addr.va, 2, 0});
    }

    auto batch = build_batch(as_gen, cmds, ress, rels, payload);
    NmPm4EmitConfig cfg{4096, 256, 1024, 128, NM_ADRENO830_CHIP_ID, 0, 0, 0, 0, nullptr, 0, 0, 0};
    NmPm4SegmentedResult res{};
    NmEmitStatus st = nm_pm4_a830_emit_batch(batch.data(), batch.size(), as_gen, &cfg, &res);
    if (st != NM_EMIT_OK) {
        std::fprintf(stderr, "nm_pm4_a830_emit_batch failed: status=%d detail=%s\n",
                     static_cast<int>(st), nm_pm4_a830_last_error_detail());
        return 1;
    }
    if (res.segment_count != 1 || res.word_count < 80) {
        std::fprintf(stderr, "unexpected result: segments=%u words=%u\n",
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
    std::printf("PASS: A830 production emitter compute+blit: segments=%u words=%u bo_refs=%u relocs=%u\n",
                res.segment_count, res.word_count, res.bo_ref_count, res.reloc_count);
    nm_pm4_a830_result_free(&res);
    return 0;
}
