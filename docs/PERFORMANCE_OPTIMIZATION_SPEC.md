# Performance & Power Efficiency Optimization Spec (`elden` / `TB322FC`)

> **Target**: Lenovo Legion Y700 Gen 4 (`TB322FC` / `elden`, SM8750P 16 GB + 512 GB, macOS 27.3)
> **Baseline**: `062b5775` (`gpu_touch_wifi_usb_s4b6b_dpuflip`, 27/27 live selfcheck PASS, cold boot to Dock `15.96 s`, `s2idle state=3` `~0.38%/hr`, 60 Hz idle `3.02 W` / 165 Hz `5.78 W`, Adreno 830 Metal `1,757 GFLOPS` / `45.3 GB/s` Triad, AP501U SPI read mean `1008 us`, touch cold-wake reload `357-451 ms`)
> **Machine-Checked Truth**: `config/roadmap.toml` (`perf_refreshd_wakeups` .. `perf_dpu_ubwc_overlay`), `elden_state.toml` (`[[roadmap]]`), `config/experiments.jsonl`, `config/pitfall_registry.toml`.
> **Discipline**: Single-variable A/B validation on hardware, strict compliance with `config/pitfall_registry.toml`, ASan/UBSan host unit tests where applicable, and ledger recording in `config/experiments.jsonl`.

---

## 1. Optimization Backlog & Execution Order

Items are ordered by **ROI (Impact vs. Engineering Risk)** across three tiers and executed sequentially with empirical A/B measurements before promotion.

| ID | Roadmap Track ID | Tier | Subsystem | Target Optimization | Status |
| --- | --- | --- | --- | --- | --- |
| **P1** | `perf_refreshd_wakeups` | T1 (Quick Win) | Userspace (`elden-refreshd`) | Eliminate 10 Hz uncached IOKit lookups & 1.5 s unconditional APFS atomic state rewrites; adapt poll cadence to display/idle state | `done` (`c020ecfe` #79: 4->0 writes/6s, 0.4%->0.0% CPU) |
| **P2** | `perf_gpu_llcc_ifpc` | T1 (Quick Win) | GPU / Memory (`Sm8750Gpu`) | Enable 6 MiB GPU LLCC (`sm8750-gpu-llcc=1`: SCID 9 `LLCC_GPU` 5.5 MiB + SCID 11 `LLCC_GPUHTW` 0.5 MiB) + A/B `sm8750-gpu-ifpc=1` & `sm8750-gpu-cohtest=1` retained | `done` (`50c49c68`/`2c18915d`/`923cbc89` #80/#81/#87: LLCC 348/78 GB/s, IFPC -28.2% idle W, `s2idle state=3` verified & promoted to `KNOWN_GOOD`) |
| **P3** | `perf_boot_readiness` | T1 (Quick Win) | Boot / Bring-Up Readiness | Audit & tighten fixed `sm8750-dpu-delay=10` (remove -> `0`) while preserving `sm8750-power-delay=20` as LLCC-before-ADSP safety fence | `done` (`fb986302` #82: -10.0 s DPU readiness, 27/27 PASS) |
| **P4** | `perf_ufs_sdhc_storage` | T2 (Core Driver) | Storage (`NativeUfs` & `EldenSdhc`) | Baseline UFS 4.1 link gear/lanes (`native-ufs-perf=1`) + throughput; audit `UTRIACR` / WriteBooster / MCQ; scope `EldenSdhc` 3.3V ADMA2 (`no-1-8-v` HW constraint) | `in_progress` (#80/#86 audited: UFS 2.43-2.65 GB/s RD, 1.76-2.00 GB/s WR, 37.9K RW / 112K Q16 RR IOPS; MCQ & SDHC ADMA2 deferred) |
| **P5** | `perf_wifi_msi_eht` | T2 (Core Driver) | Wireless (`Sm8750Wifi`) | Traffic-adaptive WBM/RX/TX polling (`250us`..`6000us`) + `v0.15.0` `WifiIrq` true PCIe0 MSI interrupts & future EHT | `in_progress` (`97a08524` #84 -> `d05d2671` #88: P5a + P5b true MSI DONE — `57,331` IRQs, `irq_lost=0`, `1.361 ms` min RTT, `0` Q6-SFR/SMMU faults; EHT/TSO future) |
| **P6** | `perf_touch_geni_spi` | T2 (Core Driver) | Input (`ErhaiTouch` / `EldenPen`) | Probe SM8750 QUPv3_1 GENI SE4 SPI (`0x00a90000`) + optimize bit-bang MMIO-overlapped pacing (`GeniSpi.h` + `FastSpiOps`) | `in_progress` (`923cbc89` #85: SE4 `ifdis=1` HW-enforced -> GPI DMA needed; MMIO-overlapped pacing cut read mean 1041->826 us, -20.7%) |
| **P7** | `perf_camera_isp_simd` | T2 (Core Driver) | Camera ISP (`ErhaiCameraIsp.h`) | Vectorize scalar CPU ISP hot loops with ARM NEON SIMD and/or offload RAW10->NV12 ISP pipeline to Adreno 830 Metal Compute | `done` (`f6edaafa` #83: 2.02x total / 5.15x denoise, 100% bit-exact, live dual-cam PASS) |
| **P8** | `perf_thermal_sustained` | T3 (Deep Arch) | Thermal & GPU/CPU Sustained Perf | Profile Adreno 830 MHz/thermal/ir3 bottleneck behind `1,757 GFLOPS` & verify 85°C passive ceiling vs 95°C hard-reset fence | `in_progress` (#86 profiled: GPU 46-66°C `cooling=0` -> pure Turnip `ir3` limit; CPU burst hits 91.9°C -> keep 85°C ceiling) |
| **P9** | `perf_dpu_ubwc_overlay` | T3 (Deep Arch) | Display (`Sm8750Dpu`) | GPU UBWC 5.0 -> DPU SSPP compressed scanout (`DpuUbwc.h`) & future multi-plane VIG YUV video hardware overlay | `in_progress` (`d05d2671` #88: P9a UBWC 5.0 DONE — `5,046/5,046` 100% compressed flips, `0` underruns, `s2idle` PASS; VIG NV12 overlay future) |

### Explicitly Audited & Excluded (Already Optimal)
* **`SoftwareAES` (`drivers/common/crypto/NativeAES.cpp`)**: Despite its module name, verified to delegate `IOAESAccelerator` directly to XNU `corecrypto` (`g_crypto_funcs->ccaes_cbc_*`), which uses ARMv8 hardware AES instructions. No custom rewrite needed.

---

## 2. Per-Track Specifications, Safety Gates & A/B Acceptance

### P1 — `elden-refreshd` Wakeup & APFS Write-Amplification Elimination
* **Codebase Baseline**: `tools/EldenStatus/elden-refreshd.swift` sleeps `100 ms` unconditionally (even when display is off), re-opens/releases `NativeGopDisplay` and `IOHIDSystem` IOKit handles every tick, calls `stat()` x2 + `sysctlbyname()` every tick, and unconditionally writes + `chmod` + atomic `rename`s `/Users/Shared/elden-refresh-state.json` every `1.5 s` (~2,400 APFS metadata writes/hour) even when nothing changed.
* **Plan**:
  1. Cache `io_service_t` handles for `IOHIDSystem`, `NativeGopDisplay`, and `AppleSmartBattery` (auto-reopen on lookup error/stale entry).
  2. Write `/Users/Shared/elden-refresh-state.json` **only when semantic state changes** (`active_hz`, `mode_index`, `config_mode`, `reason`, `low_power`, `display_on`) — never on a 1.5 s wall-clock heartbeat.
  3. Adapt poll interval cleanly:
     - Display OFF: `1000 ms` (10x fewer wakeups while dark).
     - Display ON & manual fixed Hz mode (not `"auto"`): `500 ms` (only watching config/display changes).
     - Display ON & `"auto"` active (high Hz, waiting to drop after `idle_sec`): `250 ms` (smooth idle drop, 2.5x fewer wakeups).
     - Display ON & `"auto"` idle at 60 Hz: `100 ms` ONLY for lightweight cached `HIDIdleTime` check so touch/input ramps back to 120 Hz within `<= 100 ms` (skip `stat`/`sysctl`/`NativeGopDisplay` re-lookup on non-transition ticks by checking them at a coarser cadence, e.g. `500 ms`, or on hint/config change).
  4. Preserve full compatibility with `EldenStatus.swift` (same JSON schema, same `/Users/Shared/elden-refresh-state.json` path & `0644` perms, no root-owned sticky-dir atomic rename trap per Pitfall #29).
* **Safety Gates**: Zero regression in 60/90/120/144/165 Hz switching, Low Power Mode 60 Hz lock, or `EldenStatus.app` readout; add host unit test for state-change dirty detection & poll-interval policy.
* **Acceptance**:
  - Steady-state disk writes to `/Users/Shared/elden-refresh-state.json` drop from **~40/min to 0/min** when state is unchanged.
  - Wakeup count (`powermetrics` / `top` / `ps`) and CPU time of `elden-refreshd` drop measurably while keeping `60 -> 120 Hz` touch ramp latency `<= 100 ms`.

### P2 — GPU 6 MiB LLCC (`sm8750-gpu-llcc=1`), IFPC (`sm8750-gpu-ifpc=1`) & Boot Self-Test (`cohtest`)
* **Codebase Baseline**: `Adreno830Board.h` defaults `llcc=0`, `ifpc=0`; `Sm8750GpuBoard.cpp` does not override them; `elden_config.toml` passes `sm8750-gpu-cohtest=1` and omits `sm8750-gpu-llcc=1` / `sm8750-gpu-ifpc=1`.
* **Plan (Strict Single-Variable A/B)**:
  1. **P2a**: Add `sm8750-gpu-llcc=1` (activates `LLCC_GPU` SCID 9 `5632 KiB` + `LLCC_GPUHTW` SCID 11 `512 KiB`). Verify `dmesg`/`ioreg` confirms `llcc_scid=9` active, benchmark Metal FP32/Triad/windowed GPU workload, AND run `s2idle state=3` sleep/wake regression test to verify zero conflict with `LLCC ISLAND1` (SCID 12).
  2. **P2b**: Test `sm8750-gpu-ifpc=1` independently; measure 60 Hz / 120 Hz idle `SystemLoad` (W) and check zero GPU hangs/faults across sleep/wake.
  3. **P2c**: Test `sm8750-gpu-cohtest=0` (or omitting `cohtest=1`) to measure cold-boot speedup while verifying GPU coherence remains active (`sm8750-gpu-coherent`).
* **Safety Gates**: `0` GPU hangs/faults, `0` SMMU faults, `s2idle state=3` CXSD+DDR collapse `>= 90%` with clean DPU C-PHY wake.

### P3 — Cold Boot & Post-Desktop Readiness Delay Reduction (`dpu-delay` / `power-delay`)
* **Codebase Baseline**: `sm8750-dpu-delay=10` and `sm8750-power-delay=20` hold DPU zero-copy/VRR and ADSP/battery bring-up for 10 s / 20 s after driver start.
* **Plan**: Measure actual boot timeline (`kern.boottime`, `WindowServer` launch, `Sm8750Dpu` attach, `Sm8750Adsp` ready, `NativeUfs` root mount); A/B lower `sm8750-dpu-delay` (e.g., `10 -> 2` or `0`) and `sm8750-power-delay` (e.g., `20 -> 5` or event-gated on `NativeUfsRoot`) via safe `elden-ota` (with `BOOT.PREV.BIN` auto-rollback).
* **Safety Gates**: `0` boot-guard trips, `0` ADSP/GLINK/DPU race failures across 3 consecutive cold boots, `27/27` live selfcheck PASS.

### P4 — Storage Stack (`NativeUfs` 4.1 + `EldenSdhc` microSD)
* **Codebase Baseline**: `NativeUfs` uses legacy 32-slot SDB (`UfsSdbQueue`), disables `UTRIACR` (`0x4c = 0`), does not configure WriteBooster, and inherits UEFI UniPro gear; `EldenSdhc` runs 50 MHz High-Speed PIO.
* **Plan**:
  1. **P4a (Telemetry Baseline)**: Boot with `native-ufs-perf=1` to record actual TX/RX Gear, Lanes, HS Series, PWRMODE, AHIT, and run `fio`/`dd` sequential + 4K random Q1/Q32 benchmarks.
  2. **P4b (UFS Quick Wins)**: Evaluate enabling `UTRIACR` interrupt aggregation (adaptive threshold/timeout) and UFS 4.1 WriteBooster (if device supports & disabled), plus verifying HS-Gear5 2-lane link state.
  3. **P4c (Longer-Term)**: Evaluate UFS MCQ backend (`UfsAsyncQueue.h` is already abstracted for SDB vs MCQ) and `EldenSdhc` ADMA2 + UHS-I SDR104 once physical TF card RO/RW reliability is signed off.
* **Safety Gates**: Zero UFS fatal/recovery errors, zero APFS corruption, full `native-ufs-suspend=1` Hibern8 sleep/wake integrity, `sda1..sda15` redlines untouched.

### P5 — Wi-Fi Data Path (`Sm8750Wifi` MSI Interrupts + TSO / EHT)
* **Codebase Baseline**: Single-thread 2 ms timed poll (`Sm8750Wifi.cpp:6555`); `WifiAssoc.h:757` omits EHT rate sets; checksum offload active, no TSO/LRO.
* **Plan**:
  1. Wire GIC PCIe0 MSI interrupt vector to wake the WBM/RX/TX service loop immediately on frame arrival/completion (replacing fixed 2 ms idle poll while keeping bounded NAPI batch budget & safe fallback).
  2. Benchmark ICMP jitter, iperf3 TCP/UDP throughput, and idle Wi-Fi power draw before/after.
  3. Investigate TSO offload and 802.11be (EHT) association against TB322FC WCN7851 `amss20.bin` firmware capabilities.
* **Safety Gates**: `0` Q6-SFR firmware crashes, `0` SMMU bank 81 faults, `awdl0` AirDrop & 5 GHz roaming intact, `sm8750-wifi-sleepoff=2` sleep/wake intact.

### P6 — Touch & Stylus Hardware QUPv3 GENI SE4 SPI (`ErhaiTouch`)
* **Codebase Baseline**: GPIO bit-bang SPI on GPIO 48..51 (`~1008 us` mean per 80 B frame, `357-451 ms` cold-wake FW reload).
* **Plan**: Bring up SM8750 QUPv3 GENI SE4 hardware SPI controller (10–12 MHz FIFO/DMA mode) using verified TB322FC DT clocks/pinctrl (`qupv3_se4_spi`), keeping GPIO bit-bang as runtime fallback on error.
* **Safety Gates**: 100% NT36536 dual-partition hardware CRC-32 pass, 0 finger/AP501U pen range drops, clean `s2idle state=3` cold-wake reload across 10 cycles.

### P7 — Camera ISP Acceleration (`ErhaiCameraIsp.h`: NEON SIMD / Metal Compute)
* **Codebase Baseline**: Multi-threaded via `dispatch_apply_f`, but inner unpack/demosaic/highlight-recovery/CCM/LUT/YUV420 loops are pure scalar C.
* **Plan**:
  1. Benchmark per-frame ISP latency (ms) and CPU% for Front `3264×2448` and Rear `4080×3072` at 30 fps.
  2. Vectorize RAW10 unpack, bilinear demosaic, CCM/highlight recovery, and BT.709 RGB->NV12 with `arm_neon.h` (exact bit/tolerance regression verified against existing `isp_host.c` ASan/UBSan test suite).
  3. Optionally prototype Metal Compute ISP kernel directly targeting `CVPixelBuffer`/`IOSurface` NV12 for near-zero CPU video calls.
* **Safety Gates**: `ISP_HOST_ASAN_PASS` preserved, pink-highlight regression check (`<= 0.02%`) preserved, zero `CMIOExtension` memory leaks.

### P8 — Thermal Curve & Sustained GPU/CPU Performance Profiling
* **Codebase Baseline**: Uniform `85°C` passive ceiling (`hyst 5°C`) on CPU & GPU (`ErhaiThermalBoard.h`), `xoPassive0=52°C`, `1,757 GFLOPS` FP32 FMA.
* **Plan**:
  1. Capture synchronized GPU MHz, CPU cluster MHz, TSENS0/1/2, and XO NTC traces during Metal FMA + sustained multi-core workload to separate thermal throttling from compiler (`ir3`) limits.
  2. Evaluate dual-stage transient die allowance (e.g. short burst headroom while XO skin `< 42°C`) paired with smoother XO/die control, strictly keeping die `< 95°C` hardware-reset ceiling.
  3. Audit upstream Turnip/Mesa `ir3` improvements and GMU `hwsched` readiness.
* **Safety Gates**: Zero thermal hard resets under 10-minute sustained stress (`TSENS < 95°C`, Pitfall #13 & `verify_release.py` guard kept compliant).

### P9 — DPU UBWC 5.0 Compressed Scanout & Multi-Plane Video Overlay
* **Codebase Baseline**: Linear `'BGRA'` / plane-0 `'&BGA'` zero-copy flip (`~3.8 GB/s` DDR read bandwidth at `3040×1904@165Hz`).
* **Plan**: Prototype DPU SSPP UBWC 5.0 metadata/tile programming for `IOSurface` compressed buffers and evaluate VIG plane hardware NV12 video overlay for VideoToolbox playback.
* **Safety Gates**: `0` DPU underruns, `0` seam artifacts across LM0/LM1, instant `machdep.native_gop_flip_lossless` / `copy=2` fallback preserved.

---

## 3. Negative Counterexamples (反例矩阵 — Never Violate)

| ID | Negative Counterexample | Why Dangerous | Guard |
| --- | --- | --- | --- |
| **P-NEG-1** | Disabling `s2idle` LLCC ISLAND1 protection when testing `sm8750-gpu-llcc=1` | Can hard-reset SoC on CX collapse (`s2idle state=3`) | Mandatory `pmset sleepnow` + `CXSD/DDR >= 90%` wake test before promoting P2 |
| **P-NEG-2** | Raising thermal passive ceiling back to OnePlus `118°C` or removing `< 95°C` safety margin | Triggers silent hardware thermal reset on 8.8-inch chassis (~278 s, Pitfall #13) | `verify_release.py::check_thermal_board_source` + 10-min thermal soak |
| **P-NEG-3** | Re-introducing root-owned atomic rename in sticky `/Users/Shared` (`elden-refresh.json`) | Breaks non-root `EldenStatus.app` config writes (`EACCES`, Pitfall #29) | Preserve `0666` config & separate read-only `0644` state file permissions |
| **P-NEG-4** | Enabling UFS WriteBooster / MCQ / `UTRIACR` without `native-ufs-suspend=1` Hibern8 verification | Risks APFS mount hang or I/O timeout after deep sleep | Mandatory sleep/wake + `fsck`/selfcheck verification before promotion |
| **P-NEG-5** | Removing GPIO bit-bang fallback before QUPv3 GENI SPI passes 10/10 cold-wake CRC-32 cycles | Could leave touchscreen dead after deep sleep | Dual-path fallback + hardware CRC-32 check (Pitfall #27) |
| **P-NEG-6** | Breaking highlight-clip saturation recovery (`erhaiIspShadePixelCcmFull`) during ISP SIMD/Metal port | Re-introduces magenta/pink ceiling-light artifacts (99.1% fix regression) | `isp_host.c` ASan/UBSan bit-accuracy & ceiling-light regression test |
| **P-NEG-7** | Batching multiple untuned kernel boot-args (e.g., `llcc + ifpc + delay + ufs`) in a single blind flash | Obscures root cause of hangs/regressions | Strict single-variable A/B experiments logged in `config/experiments.jsonl` |

---

## 4. Empirical Verification Ledger (`#79`–`#86`, Live `923cbc89`)

All changes below were verified single-variable A/B on live TB322FC hardware (`27/27` live selfcheck PASS, `0 FAIL`, `0` GPU/SMMU/Wi-Fi/DPU faults, `138` files 100% byte-identical across the 8 split patches):

* **P1 (`c020ecfe`, Exp `#79`)**: `elden-refreshd` steady-state writes to `/Users/Shared/elden-refresh-state.json` dropped from **4 atomic rewrites / 6 s (~2,400/hr) -> 0 / 6 s**; daemon CPU dropped from **`0.4%` (`12.85 s`) -> `0.0%` (`0.02 s`)**; `165/120/60 Hz` VRR transitions verified live.
* **P2a (`50c49c68`, Exp `#80`)**: `sm8750-gpu-llcc=1` activated `LLCC_GPU` SCID 9 (`5632 KiB`) + `LLCC_GPUHTW` SCID 11 (`512 KiB`) with `ISLAND1` SCID 12 intact (`0x7fffffff`). Single-dispatch Metal sweep: `256 KiB = 218.7 GB/s`, `2 MiB = 197.5–348.2 GB/s`, `4 MiB = 78.4–78.7 GB/s` (**+26%** over `64 MiB` LPDDR5X `62.4 GB/s`). Verified `sm8750-gpu-cohtest=1` **must remain enabled** to prove SMMU IO coherence for GPU-writable shared buffers.
* **P2b (`2c18915d`, Exp `#81` / `#87`)**: `sm8750-gpu-ifpc=1` reduced settled 60 Hz idle `SystemLoad` (plugged bypass `0 mA`) from **`4.26 W` mean / `2.94 W` min -> `3.06 W` mean (-28.2%) / `2.50 W` min (-15.2%)**, active slumbers (`longest wake 5.339 ms`), `0` GPU hangs/recoveries; physical `s2idle state=3` wake/unlock verified in Exp `#87` (`6.255 ms` resume, `0` faults) and promoted to `KNOWN_GOOD.BOOT.BIN` (`923cbc89`).
* **P3 (`fb986302`, Exp `#82`)**: Removed legacy `sm8750-dpu-delay=10` (**-10.0 s** faster DPU zero-copy & 165 Hz VRR readiness on every boot, `underruns=0`, `cursor-ready=Yes`). Retained `sm8750-power-delay=20` intentionally as an ordering fence so `Sm8750Gpu` configures LLCC SCID 9/11 *before* ADSP `auth_and_reset`.
* **P4 (Exp `#80` / `#86`, Audited)**: `NativeUfs` already runs zero-copy coherent 32-slot async DMA (`WB-RWA ISH`, GIC SPI 265), measuring **`2,435–2,650 MB/s` seq read**, **`1,761–1,998 MB/s` seq write**, **`11.6–12.7K` Q1 / `84–112K` Q16 4K rand read**, and **`37.9K` 4K rand write IOPS**. Static `UTRIACR` (`>= 40 us`) would regress Q1 latency (`~78 -> 118 us`, `-33%`); future work is UFS MCQ. For `EldenSdhc`, upstream TB322FC Linux evidence documents silent filesystem write corruption under 1.8V UHS-I SDR104 (`no-1-8-v`), so the safe future upgrade after physical TF card validation is 3.3V High-Speed ADMA2.
* **P5a (`97a08524`, Exp `#84`)**: `WifiPollAdapt.h` (`poll_adapt_host.cpp` ASan/UBSan PASS) + `machdep.sm8750_wifi_poll_adapt` (default `1`) adapts WBM/RX poll cadence from `250 us` (burst / TX-blocked) to `6000 us` (deep idle, `-67%` idle wakeups) with `0 us` TX wake. Same-boot A/B (`ps=0`): gateway ping min RTT **`2.26–2.49 -> 1.85–1.90 ms` (-20% floor)**; 32 MiB TCP upload **`67.2 -> 82.7 Mbps` (+23%)** via 8x faster WBM completion reclaim during TX stalls; `0` Q6-SFR / SMMU bank 81 faults. **P5b** true GIC SPI 141 MSI deferred (WCN7851 currently targets a DMA sink page with unprogrammed SRNG MSI vectors; changing WLFW QMI MSI config risks Q6-SFR crashes).
* **P6a (`923cbc89`, Exp `#85`)**: `GeniSpi.h` (`geni_spi_host.cpp` ASan/UBSan PASS) cleanly probed SM8750 QUPv3_1 SE4 (`0x00a90000`) via GCC `0x52008` + RCG `0x183dc` DFS and proved firsthand: `ver=40000000 fw=00000102 proto=1 ifdis=1 fifo=16x32b clk=100000000/10(dfs=1,l=6)`. Empirical test (`c99a6b4d`) proved `ifdis=1` (`FIFO_IF_DISABLE=1`) is hardware-enforced by TZ (all CPU FIFO commands time out at 25 ms), so true HW SPI requires `gpi_dma1 @ 0xac0000` (future **P6b**). Restoring 0 ms `ifdis=1` fast-skip and adding MMIO-overlapped bit-bang pacing (`highStart` before `setClk(true)` + `dsb nshst` + `fastHalfCycleTicks`, auto-fallback on any bad checksum) cut `TouchSpiReadMeanUs` from **`1,008–1,041 us -> 826 us` (-18% to -21%)**, `TouchLastReloadMs = 437 ms`, `0` bad checksums.
* **P7 (`f6edaafa`, Exp `#83`)**: Full `aarch64` NEON vectorization of `ErhaiCameraIsp.h` (overlapped 20B->16px RAW10 unpack, row-hoisted Malvar-He-Cutler demosaic + LUT highlight recovery + 4px NEON AWB/CCM shading, 16px-wide 13-tap 5x5 diamond Sigma Y/UV denoise). SM8750P A/B: Front 8MP->720p `8.59 -> 4.48 ms` (**1.92x**), Front 8MP->1080p `14.60 -> 7.14 ms` (**2.04x**), Rear 12.5MP->1080p `15.80 -> 7.83 ms` (**2.02x**), denoise pass `6.95 -> 1.35 ms` (**5.15x**), **100% bit-for-bit identical 64-bit checksums**, live Front + Rear CMIO cameras verified under AMFI `graphics.trustcache`.
* **P8 (Exp `#86`, Profiled)**: Adreno 830 Metal measured `1,073.5 GFLOPS` (`float4` dynamic operands) vs `383.8 GFLOPS` (`scalar` const operands) while `gpu-temp-deci-c` remained `45.9–66.4°C` (`gpu-cooling-state=0`, `gpu-ceiling-khz=0`) -> confirms compute ceiling is Turnip `ir3` instruction scheduling, not thermal throttling. Simultaneously, brief CPU bursts reached `hottest-cpu = 91.9°C` under `cpuPassive = 85°C` (`3.1°C` below the `95°C` redline), confirming `ErhaiThermalBoard.h`'s `85°C / 85°C / 52°C` thresholds must NOT be raised (`P-NEG-2`).
* **P9 (Exp `#86`, Audited)**: Adreno 830 kernel already programs UBWC 5.0 internally (`A830Cp.cpp`), but UBWC compressed scanout requires a coordinated `NativeAdrenoMetal` <-> `NativeGopDisplay` <-> `Sm8750Dpu` `IOSurface` contract (without breaking CPU/ScreenCaptureKit linear `'BGRA'`/`'&BGA'` reads), and multi-plane VIG NV12 video overlay requires extending beyond `AppleParavirtDisplay`'s 2-layer (`main` + `cursor`) `IOMFBSwapIORequest` ABI.
* **P-NEG-1 & Pitfall #42 (Exp `#87`, DONE — `923cbc89` promoted to `KNOWN_GOOD`)**: Verified 2 physical `s2idle state=3` sleep/wake + unlock cycles (`43.8 s` + `26.8 s`, `cxsd 61 / 67.6 s`, `ddr 61 / 67.6 s`; GPU LLCC+IFPC resume `6.255 ms`, `GBIF valid=3`, `0` lost/recoveries/failures; DPU `0` underruns). Root-caused initial post-unlock black screen & tiny 1x lockscreen to stale `DisplaySets` (`Hz=120`) / root `ByHost` (`1904x3040 1x`) forcing Mode `2 <-> 7` reconfig across FUS unlock; added zero-hardcoding `syncLockscreenDisplayConfigIfNeeded()` to `elden-refreshd.swift` (live `IOMFBUUID` + `CFPreferences` XPC mirroring `DisplayAnyUserSets`, verified bidirectional `1520x952 <-> 1351x846`, `0` steady-state disk writes, `0.0%` CPU).
* **Upstream `v0.15.0` TurnipMetal Rebase — P5b + P9a + TurnipMetal (Exp `#88`, DONE — `d05d2671` promoted to `KNOWN_GOOD`)**: Rebased all 138 files onto upstream `v0.15.0` (`c5dee36`, `0`-fuzz `patches/v0.15.0-elden/`, `137.9 MB` `BOOT.BIN`, `-30 MB` vs `v0.14.1`): TurnipMetal cold GPU open **`45.08 ms`** (`-90.6%`), submit+wait **`21.9 us` min / `23.1 us` avg** (`-88.7%`), FP32 `float4` FMA **`1,879.9 GFLOPS`** (`+75.1%` vs `1,073.5 GFLOPS` on `v0.14.1` #86); DPU UBWC 5.0 **`5,046 / 5,046` (100%)** compressed flips with `0` underruns & pixel-perfect `gop-shot`; Wi-Fi PCIe0 MSI (`WifiIrq`) **`57,331` IRQs** (`irq_lost=0`, `1.361 ms` min gateway RTT, `0` Q6-SFR/SMMU faults); Dual Cameras GC08A8+S5KJNS PASS (`ZeroLeak=Yes`); physical `s2idle state=3` wake/unlock PASS (`7.68 ms` GPU resume, `lost 0`, `60 Hz` idle `3.13 W`, `thermal-state=0`, `29/29` live selfcheck PASS). Codified Pitfalls `#46–#48`.
