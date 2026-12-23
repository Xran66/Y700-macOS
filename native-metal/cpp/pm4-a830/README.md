# `cpp/pm4-a830` — Adreno 830 (`0x44050000`, Gen8 `a8xx_gen1`) Descriptors & PM4 Emitter

Directly `#include`s pinned upstream Mesa `85fda3b36405bcaea8bffc64aa4f2651dc90770d` generated headers
(`a8xx_descriptors.xml.h`, `a8xx_enums.xml.h`, `a6xx-pack.xml.h`, `adreno-pm4-pack.xml.h`, `a6xx.xml.h`,
`adreno_pm4.xml.h`, verified bit-exact by `tools/verify_mesa_pin.py`).

## Phase 1 Gen8 / Adreno 830 Coverage
- **Gen8 64-byte Bindless Descriptors (`descriptors_a830.h`, `descriptors_a830.cpp`)**:
  - Single-plane textures (`A8XX_TEX_MEMOBJ_0..9`, 64B-aligned base VA, bit-unit `TEX_LINE_OFFSET`, `MIN_LINE_OFFSET`, `ARRAY_SLICE_OFFSET`, `MIN_LOD_CLAMP`, `MUTABLEEN`)
  - **UBWC 5.0** textures (`FLAG`, `FLAG_LO`/`FLAG_HI`, `FLAG_BUFFER_PITCH`, `FLAG_ARRAY_PITCH`, `FLAG_BUFFER_LOGW`/`LOGH`, macrotile `TILE6_3`, forced `WZYX` swap)
  - **Multi-plane YCbCr** (`420v` / `420f` / `P010` with `BASE_Y`/`BASE_U`/`BASE_V`, `UV_OFFSET_{H,V}`, `UV_PITCH`, `TILE_ALL` cleared, matching Elden `turnip-r35b`)
  - **SSBO & Typed Texture Buffers (`DESC_BUFFER`)**: `A8XX_TEX_MEMOBJ_2_NUM_ELEMENTS(elements)` (Elden `turnip-r35b` fix)
  - **Typed u8 buffer + null texture**: `nm_a830_pack_buffer_u8_descriptor` (`FMT6_8_UINT`, `NUM_ELEMENTS = size_bytes`) and `nm_a830_pack_null_texture_descriptor` (`FMT6_8_8_8_8_UNORM`, `A6XX_TEX_BUFFER`, `NUM_ELEMENTS = 0`, all-`ZERO` swizzle)
  - **Explicit UBWC 5.0 sub-view / sub-mip**: `NmA830TextureDescParams.explicit_ubwc` + `ubwc_flag_va`/`ubwc_flag_pitch`/`ubwc_flag_array_pitch` (also inferred when `ubwc_flag_va != 0`, matching the A740 packer)
  - **Slot map** aligned with the A740 front-end: 248 slots / 16 KiB table (`SLOT_BUFFER_MAX=31`, `SLOT_BUF_VA_TABLE=31`, `SLOT_TEXTURE_BASE=32`, `SLOT_SAMPLER_BASE=160`, `SLOT_INLINE_SAMP_BASE=176`, `SLOT_FB_FETCH_BASE=192`, `SLOT_ARGBUF_TP_BASE=200`, `SLOT_MIP_WRITE_BASE=232`)
  - **UBO Descriptors**: `A6XX_UBO_0/1`
  - **Gen8 Samplers (`A8XX_TEX_SAMP_0..3`)**: `MIPFILTER_LINEAR_NEAR`, `MIPMAPING_DIS`, `FASTBORDERCOLOREN`
- **Gen8 `<A8XX>` PM4 Emitter (`pm4_a830.hpp`, `pm4_a830.cpp`)**:
  - IB1 preamble with `a8xx_base_raw_magic_regs`, dual-thread `CP_SET_THREAD_BOTH` → `CP_SET_THREAD_BR | CONCURRENT_BIN_DISABLE`, `A8XX_CP_SET_MARKER`
  - `A6XX_SP_CS_BINDLESS_INVALIDATE(1)` / `A6XX_SP_GFX_BINDLESS_INVALIDATE(1)` (drops `SP_UPDATE_CNTL` on A8XX)
  - `CP_ALWAYS_ON_COUNTER(A8XX)` (`0x08e7`), `CP_SCRATCH_PIPE_REG(A8XX)` (`0x0830`), WFI before `CP_REG_RMW` (`turnip-r35b`)
  - Compute pipeline + dispatch (single-wave `THREAD64`, `QCTDD10982019` 2× per-wave pvtmem per-SP sizing, direct & indirect dispatch)
  - A2D Blit / Copy / Clear (UBWC 5.0 + linear, `CP_MEM_TO_MEM`, `CP_MEM_WRITE`, `CP_BLIT`)
  - 3D Pipeline, Sysmem & 12 MiB GMEM / 6-CCU / 3-Slice / VPC (`VPC_POS_BUF_GMEM_*`, `VPC_BV_POS_BUF_GMEM_*`, `TPL1_BIN_SIZE`, `TPL1_A2D_BIN_SIZE`, `SP_BIN_SIZE`, `RB_MRT_GMEM_DIMENSION`, `SP_MRT_BLEND_CNTL`, `RB_PS_CNTL`, `GRAS_RAST_CNTL`, `GRAS_SU_STEREO_CNTL`, `PC_VS_INPUT_CNTL`, `RB_VIEWPORT_ZCLAMP_{MIN,MAX}[0..15]`, `RB_DEPTH_CNTL.O_DEPTH_01_CLAMP_EN`, zeroed `SP_{HS,DS,GS}_BASE`, Gen8 indirect draw chunk splitting)
  - Mesa `.rd` export (`RD_CHIP_ID = 0x44050000`) verified cleanly by `cffdump`.

## Production Emitter Integration (A830 variant of `cpp/pm4-a740`)
The production runtime emitter lives in `cpp/pm4-a740/src/*.cpp` and is compiled a second time with
`-DNM_PM4_TARGET_A830=1` (namespace `nm::pm4_gen8`, C ABI `nm_pm4_a830_*`, pack tokens switched to
A8XX via `NM_PM4_VARIANT`). The default A740 build is byte-identical.

- **3D A8XX register differences fixed (cross-checked with Mesa 85fda3b Turnip)**:
  - `RB_VIEWPORT_ZCLAMP_MIN_REG/MAX_REG[0..15]` per-viewport arrays (replaces scalar `0x88c0/0x88c1`)
  - `TPL1_MSAA_SAMPLE_POS_CNTL`, `VPC_VS_CLIP_CULL_CNTL_V2`, `VPC_VS_SIV_CNTL_V2`, `VPC_RAST_STREAM_CNTL_V2` skipped on A830
  - `RB_CCU_CACHE_CNTL` Gen8 4 KiB-unit offsets (GMEM depth `0x9CC000` FULL + color `0xB4C000` EIGHTH; SYSMEM depth `0x870000` FULL + color `0x9F0000` FULL)
  - `GRAS_SC_CNTL`, `GRAS_SC_BIN_CNTL`, `RB_CNTL`, `GRAS_SU_CNTL`, `SP_PS_WAVE_CNTL`, `TPL1_A2D_BLT_CNTL` field removals handled; `RB_DEPTH_CNTL.o_depth_01_clamp_en` set
  - New Gen8 3D registers: `RB_PS_CNTL`, `PC_VS_INPUT_CNTL` (`instr_cnt` = VS attributes, `sideband_cnt` = vertex/instance sysvals), `GRAS_RAST_CNTL`, `GRAS_SU_STEREO_CNTL`, `SP_MRT_BLEND_CNTL_REG[i]`
  - Gen8 bin-size block (`emit_a830_bin_size`: `TPL1_BIN_SIZE`, `TPL1_A2D_BIN_SIZE`, `SP_BIN_SIZE`, `RB_MRT_GMEM_DIMENSION[0..7]`, `RB_DEPTH/STENCIL_GMEM_DIMENSION`) and VPC/PC GMEM buffer block (`emit_a830_vpc_gmem_bufs`: `VPC_ATTR_BUF_GMEM_SIZE/BASE`, `VPC_POS_BUF_GMEM_SIZE/BASE`, `VPC_BV_POS_BUF_GMEM_BASE/SIZE`, `PC_*_BUF_GMEM_SIZE`)
  - Threadsize semantics (`supports_double_threadsize=False, has_dual_wave_dispatch=True`): compute state encodes `THREAD128` (dual-wave), FS forces `THREAD64`; `SP_PS_WAVE_CNTL` only writes `varyings`
- **Descriptor packing dispatch in the ObjC++ front-end** (`objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm`):
  - `nm_v2_pack_{texture_descriptor_ex,sampler_descriptor,ubo_descriptor,buffer_descriptor,buffer_u8_descriptor,null_texture_descriptor}`
    select `nm_a830_pack_*` for chip ids `0x44050001` / `0x44050000` and `nm_a740_pack_*` otherwise; all 29
    call sites use the wrappers.
  - `tools/run_objc_tests.py` compiles and links `cpp/pm4-a830/src/descriptors_a830.cpp`.
- **Tests**:
  - `python3 cpp/pm4-a830/tools/run_pm4_a830_tests.py` — 112/112 descriptor/emitter checks, cffdump 69/69 tokens
  - `python3 cpp/pm4-a830/tools/run_a830_prod_emitter_test.py` — compute+blit, 11 cffdump tokens
  - `python3 cpp/pm4-a830/tools/run_a830_3d_emitter_test.py` — GMEM UBWC4 (2560x1440, 4 draws,
    3 viewports) + SYSMEM TILE6_3 depth passes with HW VSC binning pass (`VSC_BIN_SIZE`,
    `VSC_EXPANDED_BIN_CNTL`, `VSC_PIPE_CONFIG`, `VSC_BINNING_START/END`), 39 cffdump tokens
