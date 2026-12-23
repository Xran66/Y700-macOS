/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Compile-time target selection for the Adreno PM4 emitter (A740/A750 vs A830/Gen8).
 *
 * The same emitter sources (the `cpp/pm4-a740/src` sources) are compiled a second time with
 * `-DNM_PM4_TARGET_A830=1`:
 *   - register/PM4 pack builders come from the pinned Mesa A8XX generated headers,
 *     and every pack call's variant token becomes `NM_PM4_VARIANT` (A8XX instead of A7XX);
 *   - internal C++ symbols move to namespace `nm::pm4_a830` and the public C ABI is
 *     renamed to the `nm_pm4_a830_*` prefix, so the A740 and A830 emitters link into
 *     one binary without symbol clashes;
 *   - the handful of register offset / bit-layout / packet differences that are not
 *     expressed by the variant pack templates are applied below and behind
 *     `#if NM_PM4_IS_A830` in the sources.
 *
 * Default build (no macro) is byte-for-byte the existing Adreno 740/750 emitter.
 */
#pragma once

#include <stdint.h>

#if defined(NM_PM4_TARGET_A830)
#define NM_PM4_IS_A830 1
#define NM_PM4_CHIP_ID NM_ADRENO830_CHIP_ID
#define NM_PM4_CHIP_ID_RD NM_ADRENO830_CHIP_ID_RAW
#define NM_PM4_GMEM_BASE NM_ADRENO830_GMEM_BASE
#ifdef __cplusplus
#include "native_metal/resource_contract.h"
#include "pm4_a830/mesa_a830_regs.hpp"
#define NM_PM4_NS nm::pm4_gen8
#define NM_PM4_VARIANT A8XX
/* A8XX moved CP_ALWAYS_ON_COUNTER 0x0980 -> 0x08e7. */
#undef REG_A6XX_CP_ALWAYS_ON_COUNTER
#define REG_A6XX_CP_ALWAYS_ON_COUNTER REG_A8XX_CP_ALWAYS_ON_COUNTER
/* A8XX CP_SET_MARKER_0: MODE is 7 bits, USES_GMEM moved from bit 4 to bit 7. */
#define A6XX_CP_SET_MARKER_0_MODE A8XX_CP_SET_MARKER_0_MODE
#undef A6XX_CP_SET_MARKER_0_USES_GMEM
#define A6XX_CP_SET_MARKER_0_USES_GMEM A8XX_CP_SET_MARKER_0_USES_GMEM
#endif
/* Public C ABI / helper symbol isolation (C and C++). */
#define nm_a740_compute_d32s8_stencil_plane nm_pm4_a830_compute_d32s8_stencil_plane
#define nm_a740_compute_d32s8_stencil_plane_ubwc nm_pm4_a830_compute_d32s8_stencil_plane_ubwc
#define nm_a740_compute_linear_mip_layout nm_pm4_a830_compute_linear_mip_layout
#define nm_a740_compute_linear_mip_layout_ex nm_pm4_a830_compute_linear_mip_layout_ex
#define nm_a740_compute_tiled63_layout nm_pm4_a830_compute_tiled63_layout
#define nm_a740_compute_tiled63_mip_layout nm_pm4_a830_compute_tiled63_mip_layout
#define nm_a740_compute_tiled63_mip_layout_ex nm_pm4_a830_compute_tiled63_mip_layout_ex
#define nm_a740_compute_ubwc4_layout nm_pm4_a830_compute_ubwc4_layout
#define nm_a740_compute_ubwc4_mip_layout nm_pm4_a830_compute_ubwc4_mip_layout
#define nm_a740_gmem_blit_can_resolve nm_pm4_a830_gmem_blit_can_resolve
#define nm_a740_gmem_color_store_uses_cp_blit nm_pm4_a830_gmem_color_store_uses_cp_blit
#define nm_a740_pack_buffer_descriptor nm_pm4_a830_pack_buffer_descriptor
#define nm_a740_pack_buffer_u8_descriptor nm_pm4_a830_pack_buffer_u8_descriptor
#define nm_a740_pack_null_texture_descriptor nm_pm4_a830_pack_null_texture_descriptor
#define nm_a740_pack_resolve_clear_color nm_pm4_a830_pack_resolve_clear_color
#define nm_a740_pack_sampler_descriptor nm_pm4_a830_pack_sampler_descriptor
#define nm_a740_pack_texture_descriptor nm_pm4_a830_pack_texture_descriptor
#define nm_a740_pack_texture_descriptor_ex nm_pm4_a830_pack_texture_descriptor_ex
#define nm_a740_pack_ubo_descriptor nm_pm4_a830_pack_ubo_descriptor
#define nm_a740_plan_gmem_tiles nm_pm4_a830_plan_gmem_tiles
#define nm_a740_plan_gmem_tiles_ex nm_pm4_a830_plan_gmem_tiles_ex
#define nm_a740_plan_gmem_tiles_mrt nm_pm4_a830_plan_gmem_tiles_mrt
#define nm_a740_plan_gmem_tiles_mrt_for_chip nm_pm4_a830_plan_gmem_tiles_mrt_for_chip
#define nm_a740_plan_gmem_tiles_mrt_for_chip_ex nm_pm4_a830_plan_gmem_tiles_mrt_for_chip_ex
#define nm_a740_resolve_att_ubwc4 nm_pm4_a830_resolve_att_ubwc4
#define nm_a740_ubwc4_format_info nm_pm4_a830_ubwc4_format_info
#define nm_a740_validate_tiled63_surface nm_pm4_a830_validate_tiled63_surface
#define nm_a740_validate_ubwc4_surface nm_pm4_a830_validate_ubwc4_surface
#define nm_pm4_a740_compile_pso_draw_state nm_pm4_a830_compile_pso_draw_state
#define nm_pm4_a740_compile_pso_draw_state_binning nm_pm4_a830_compile_pso_draw_state_binning
#define nm_pm4_a740_emit_batch nm_pm4_a830_emit_batch
#define nm_pm4_a740_emit_batch_inprocess nm_pm4_a830_emit_batch_inprocess
#define nm_pm4_a740_emit_batch_inprocess_borrowed nm_pm4_a830_emit_batch_inprocess_borrowed
#define nm_pm4_a740_emit_batch_inprocess_borrowed_with_oq nm_pm4_a830_emit_batch_inprocess_borrowed_with_oq
#define nm_pm4_a740_emit_batch_inprocess_with_oq nm_pm4_a830_emit_batch_inprocess_with_oq
#define nm_pm4_a740_emit_batch_with_oq nm_pm4_a830_emit_batch_with_oq
#define nm_pm4_a740_get_fb_guard_stats nm_pm4_a830_get_fb_guard_stats
#define nm_pm4_a740_get_msaa_gmem_emitted nm_pm4_a830_get_msaa_gmem_emitted
#define nm_pm4_a740_get_pass_emit_stats nm_pm4_a830_get_pass_emit_stats
#define nm_pm4_a740_last_error_detail nm_pm4_a830_last_error_detail
#define nm_pm4_a740_linear_fb_adapt_arm nm_pm4_a830_linear_fb_adapt_arm
#define nm_pm4_a740_linear_fb_adapt_take nm_pm4_a830_linear_fb_adapt_take
#define nm_pm4_a740_profile_arm nm_pm4_a830_profile_arm
#define nm_pm4_a740_profile_take nm_pm4_a830_profile_take
#define nm_pm4_a740_release_borrowed nm_pm4_a830_release_borrowed
#define nm_pm4_a740_reset_pass_emit_stats nm_pm4_a830_reset_pass_emit_stats
#define nm_pm4_a740_result_free nm_pm4_a830_result_free
#define nm_pm4_a740_set_a740_3d_sysmem_1x_override nm_pm4_a830_set_a740_3d_sysmem_1x_override
#define nm_pm4_a740_set_a740_gmem_clear_ubwc_override nm_pm4_a830_set_a740_gmem_clear_ubwc_override
#define nm_pm4_a740_set_a740_prefer_sysmem_1x_override nm_pm4_a830_set_a740_prefer_sysmem_1x_override
#define nm_pm4_a740_take_last_failure nm_pm4_a830_take_last_failure
#define nm_pm4_a740_write_rd nm_pm4_a830_write_rd
#else
#define NM_PM4_IS_A830 0
#define NM_PM4_CHIP_ID NM_ADRENO740_CHIP_ID
#define NM_PM4_CHIP_ID_RD NM_ADRENO740_CHIP_ID
#define NM_PM4_GMEM_BASE NM_ADRENO740_GMEM_BASE
#ifdef __cplusplus
#include "native_metal/resource_contract.h"
#include "pm4_a740/mesa_a740_regs.hpp"
#define NM_PM4_NS nm::pm4
#define NM_PM4_VARIANT A7XX
#endif
#endif
