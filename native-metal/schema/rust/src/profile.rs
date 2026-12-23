// SPDX-License-Identifier: BSD-2-Clause-Patent
//! Immutable hardware profiles for the Adreno chips NativeMetal knows about.
//!
//! The runtime contract is still `NativeAdrenoAbiDeviceInfo` (chip id, GMEM
//! window, VA aperture, UBWC configuration): a profile here only carries the
//! facts that do not vary per board and lets the planner/PM4 layers switch on
//! the GPU generation instead of assuming one chip.  A chip is not "supported"
//! by the backend until every consumer has been taught its profile; adding a
//! profile entry is deliberately separate from `is_supported_adreno_chip`.

use crate::resource::{ADRENO740_CHIP_ID, ADRENO750_CHIP_ID};

/// Adreno 830 (SM8750, Lenovo Y700 4th gen / Xiaomi Pad 8 Pro).
///
/// The value is the native kernel's `SM8750_GPU_CHIP_ID`
/// (`drivers/soc/gpu/Sm8750Gpu/board/Sm8750GpuInputs.h`), matching the boot
/// DT string `qcom,adreno-44050001`.
pub const ADRENO830_CHIP_ID: u32 = 0x4405_0001;

/// GPU generation, i.e. which register/ISA family the PM4 emitter and IR3
/// compiler target.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum AdrenoGeneration {
    /// a7xx gen2/gen3 (A740, A750).
    A7xx,
    /// a8xx (A830 and later Gen8 parts).
    A8xx,
}

/// Fixed hardware facts of one Adreno part.  Address-space sizing and the
/// per-board BO limit stay in `NativeAdrenoAbiDeviceInfo`/`Query`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct AdrenoProfile {
    pub chip_id: u32,
    pub generation: AdrenoGeneration,
    pub gmem_base: u64,
    pub gmem_bytes: u32,
    /// GMEM bytes left for render bins after VPC/CCU carve-outs (`fd6_calc_gmem_cache_offsets`).
    pub gmem_usable_bytes: u32,
    pub uche_trap_base: u64,
    pub ubwc_version: u32,
    pub highest_bank_bit: u32,
    pub ubwc_swizzle: u32,
    pub macrotile_mode: u32,
    pub page_bytes: u32,
    /// Default client aperture used by the kernel when no per-board override applies.
    pub va_start: u64,
    pub va_size: u64,
    pub va_input_bits: u32,
    pub pa_output_bits: u32,
    /// GMEM bin tile policy from Mesa `freedreno_devices.py` (`tile_align_*`, `tile_max_*`).
    pub tile_align_w: u32,
    pub tile_align_h: u32,
    pub tile_max_w: u32,
    pub tile_max_h: u32,
    pub gmem_align_w: u32,
    pub gmem_align_h: u32,
    pub gmem_max_tiles: u32,
    pub linear_align_bgra8: u32,
    pub linear_align_rgba16f: u32,
    pub max_mip_levels: u32,
    pub num_ccu: u32,
    pub num_slices: u32,
}

pub const ADRENO740_PROFILE: AdrenoProfile = AdrenoProfile {
    chip_id: ADRENO740_CHIP_ID,
    generation: AdrenoGeneration::A7xx,
    gmem_base: 0x0000_0000_0100_0000,
    gmem_bytes: 3_145_728,
    gmem_usable_bytes: 0x002F_4000,
    uche_trap_base: 0x0001_FFFF_FFFF_F000,
    ubwc_version: 4,
    highest_bank_bit: 16,
    ubwc_swizzle: 6,
    macrotile_mode: 1,
    page_bytes: 4096,
    va_start: 0x0000_0001_0000_0000,
    va_size: 0x0000_FFFF_0000_0000,
    va_input_bits: 48,
    pa_output_bits: 40,
    tile_align_w: 96,
    tile_align_h: 32,
    tile_max_w: 2016,
    tile_max_h: 2032,
    gmem_align_w: 16,
    gmem_align_h: 4,
    gmem_max_tiles: 256,
    linear_align_bgra8: 256,
    linear_align_rgba16f: 512,
    max_mip_levels: 15,
    num_ccu: 6,
    num_slices: 1,
};

pub const ADRENO750_PROFILE: AdrenoProfile = AdrenoProfile {
    chip_id: ADRENO750_CHIP_ID,
    ..ADRENO740_PROFILE
};

/// Adreno 830 facts transcribed from the Y700's native kernel:
/// `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Regs.h` (GMEM window, UBWC 5.0
/// hbb16 configuration, UCHE trap address) and `A830HwInit.h`.
pub const ADRENO830_PROFILE: AdrenoProfile = AdrenoProfile {
    chip_id: ADRENO830_CHIP_ID,
    generation: AdrenoGeneration::A8xx,
    gmem_base: 0x0000_0000_0400_0000,
    gmem_bytes: 0x00C0_0000,
    // 12 MiB minus 6 CCUs * (vpc_bv_pos 32K + attr 48K + pos 24K + color 16K + depth 256K)
    // = 0xC00000 - 6 * 0x5E000 = 0x9CC000 (`fd6_gmem_cache.h` / `a8xx_vpc_cache_lg`).
    gmem_usable_bytes: 0x009C_C000,
    uche_trap_base: 0x0001_FFFF_FFFF_F000,
    ubwc_version: 5,
    highest_bank_bit: 16,
    ubwc_swizzle: 6,
    macrotile_mode: 1,
    page_bytes: 4096,
    // A830 kernel `Adreno830Start.cpp`: client aperture starts at 0x20000000; default
    // `pagani-gpu-va=4` fallback is 4 GiB, encoded as 32-bit input / 36-bit output.
    va_start: 0x0000_0000_2000_0000,
    va_size: 0x0000_0000_E000_0000,
    va_input_bits: 32,
    pa_output_bits: 36,
    tile_align_w: 96,
    tile_align_h: 32,
    tile_max_w: 16416,
    tile_max_h: 16384,
    gmem_align_w: 16,
    gmem_align_h: 4,
    gmem_max_tiles: 256,
    linear_align_bgra8: 256,
    linear_align_rgba16f: 512,
    max_mip_levels: 15,
    num_ccu: 6,
    num_slices: 3,
};

/// Look up a profile by chip id; `None` means this tree does not know the part.
pub const fn adreno_profile(chip_id: u32) -> Option<&'static AdrenoProfile> {
    match chip_id {
        ADRENO740_CHIP_ID => Some(&ADRENO740_PROFILE),
        ADRENO750_CHIP_ID => Some(&ADRENO750_PROFILE),
        ADRENO830_CHIP_ID => Some(&ADRENO830_PROFILE),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a830_profile_matches_sm8750_kernel_facts() {
        let p = adreno_profile(ADRENO830_CHIP_ID).expect("A830 profile");
        assert_eq!(p.generation, AdrenoGeneration::A8xx);
        assert_eq!(p.chip_id, 0x4405_0001);
        assert_eq!(p.gmem_base, 0x0400_0000);
        assert_eq!(p.gmem_bytes, 12 * 1024 * 1024);
        assert_eq!(p.ubwc_version, 5);
        assert_eq!(p.highest_bank_bit, 16);
        assert_eq!(p.ubwc_swizzle, 6);
        assert_eq!(p.macrotile_mode, 1);
        assert_eq!(p.page_bytes, 4096);
        assert_eq!(p.uche_trap_base, 0x0001_FFFF_FFFF_F000);
        assert_eq!(p.gmem_usable_bytes, 0x9CC000);
        assert_eq!(p.va_start, 0x2000_0000);
        assert_eq!(p.va_size, 0xE000_0000);
        assert_eq!(p.va_input_bits, 32);
        assert_eq!(p.pa_output_bits, 36);
        assert_eq!(p.tile_align_w, 96);
        assert_eq!(p.tile_align_h, 32);
        assert_eq!(p.tile_max_w, 16416);
        assert_eq!(p.tile_max_h, 16384);
        assert_eq!(p.num_ccu, 6);
        assert_eq!(p.num_slices, 3);
    }

    #[test]
    fn a740_profile_is_unchanged() {
        let p = adreno_profile(ADRENO740_CHIP_ID).expect("A740 profile");
        assert_eq!(p.generation, AdrenoGeneration::A7xx);
        assert_eq!(p.gmem_base, 0x0100_0000);
        assert_eq!(p.gmem_bytes, 3_145_728);
        assert_eq!(p.ubwc_version, 4);
        assert_eq!(p.gmem_usable_bytes, 0x2F4000);
        assert_eq!(p.va_start, 0x1_0000_0000);
        assert_eq!(p.va_size, 0xFFFF_0000_0000);
    }
}
