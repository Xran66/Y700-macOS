# Dual Camera (`GC08A8` 8 MP Front + `S5KJNS` 50 MP / 12.5 MP Rear) Bring-Up Spec, Safety Gates & Counterexamples

> **Target**: Lenovo Legion Y700 Gen 4 (`TB322FC` / `elden`, SM8750P)
> **Status**: **DONE & Verified on Hardware** (`2241dacd`, Front GC08A8 C0–C3 + Rear S5KJNS R1–R3 + ISP Highlight-Clip Recovery + Dual-Camera Lenovo `CMIOExtension`)
> **Machine-Checked Truth**: `boards/elden/board.toml` (`[camera]`, `[camera.wl2868c]`, `[camera.front]`, `[camera.rear]`), `config/pitfall_registry.toml` (Pitfalls #33, #38), `scripts/verify_release.py`, `tests/test_verify_release.py`.

---

## 1. Verified Hardware Contract (Primary Sources)

Upstream `onepluspad-2pro-macos v0.14.1` (`drivers/soc/camera/`) targets OnePlus Pad 2 Pro's RPMh-powered SmartSens `SC820CS`/`SC1300CS` sensors. On `TB322FC`, **~85% of the SM8750 CAMSS stack** (CAMCC/GCC/TITAN_TOP GDSC, MXC/MMCX votes, CSIPHY/CSID/TFE0 RAW10 double-buffered DMA, SMMU SID `0x1c00`, userspace ISP & `CMIOExtension`) is reusable, while **board-specific contracts differ**:

| Subsystem | OnePlus Pad 2 Pro (BANNED on `elden`) | Lenovo Y700 Gen 4 (`TB322FC` Verified Truth) |
| --- | --- | --- |
| **Sensor PMIC** | PMIC RPMh LDOs (`ldob4`, `ldoi1`, `ldob11`, `ldob16`) | External **WL2868C `@0x2f`** on shared **`i2c10` / SE2** (same bus as AW99706 backlight; Chip ID `0x00 -> 0x82` verified live on `c7af8daa`) |
| **Front Sensor Rails** | RPMh `ldob4`/`ldob11`/`ldob16` | WL2868C `DOVDD=LDO7` (`0x09`, sel `37`, 1.8 V), `DVDD=LDO2` (`0x04`, sel `99`, 1.2 V), `AVDD=LDO3` (`0x05`, sel `164`, 2.8 V); `LDO_ENABLE` reg `0x0e` (bit 7 = `SYS_ENABLE`, bits `6:0` = LDO1..7) |
| **Rear Sensor Rails** | RPMh OnePlus rear rails | WL2868C `DOVDD=LDO7` (`0x09`, sel `37`, 1.8 V), `DVDD=LDO1` (`0x03`, sel `79`, 1.128 V), `AVDD=LDO4` (`0x06`, sel `165`, 2.816 V); `GT9764` VCM (`LDO5`) kept OFF (infinity/hyperfocal, zero coil draw) |
| **Front Sensor IC** | SmartSens `SC820CS` (`0x10`, ID `0xd154`, BGGR) | GalaxyCore **GC08A8** (`0x31` = `0x62>>1`, reg `0x03f0` 2B BE -> **`0x08a8`**, `3264×2448` RAW10 **RGGB**, physical rotation `270°`, `rotate180=1`) |
| **Rear Sensor IC** | SmartSens `SC1300CS` / `SC1320CS` | Samsung **S5KJNS** (`0x56`, reg `0x0000` 2B BE -> **`0x38ee`**, 4-in-1 `4080×3072` RAW10 **GRBG**, EOL-aligned `stride=5104`, `15,679,488 B/frame`, physical rotation `90°`, `rotate180=0`) |
| **Front Bus / Clock / PHY** | SW I2C GPIO 4/5, `MCLK4` 24 MHz, `csiphy5` | **CCI1 Master 1** (`GPIO 117/118`), **`MCLK4`** (`GPIO 93`, **19.2 MHz**), **`Reset GPIO 7`**, **`csiphy4`** (4-lane, `link_hz=336 MHz`, `settle=31`) |
| **Rear Bus / Clock / PHY** | OnePlus rear CCI / CSIPHY | **CCI0 Master 0** (`GPIO 113/114`), **`MCLK3`** (`GPIO 92`, **19.2 MHz**), **`Reset GPIO 11`**, **`csiphy3`** (`0x0adaf000`, 4-lane, `link_hz=672 MHz`, `settle=29`, shared `ldof1` **ON-only**) |

**Pin Isolation Guarantee**: Dedicated camera GPIOs `{7, 11, 92, 93, 113, 114, 117, 118}` have **zero overlap** with audio (`4, 5, 101`), touch SPI (`48..51, 162`), DP FSA4480 (`52, 53`), haptics (`56, 57`), LCD bias/reset (`72, 73, 98`), or AW99706 backlight `HWEN` (`88`).

**Shared PHY Rail Safety (`ON-Only` Contract)**: CSIPHY3's 0.88 V rail `vreg_l1f_0p88` (`ldof1`) is shared with `pcie0` / `pcie0_phy` (WCN7851 Wi-Fi 6), just as `ldoi3` / `ldog3` are shared with DSI/PCIe. All three MUST remain strictly **ON-only** (never disabled on camera teardown).

---

## 2. Phased Bring-Up Plan & Hardware Acceptance Results

| Phase | Scope | Boot-Arg / Gate | Hardware Acceptance (Verified) |
| --- | --- | --- | --- |
| **C0 (✅ Done `c7af8daa`)** | Read-only 2-byte WL2868C `@0x2f` probe inside `ErhaiBacklight` under `hwLock` | `elden-cam-probe=1` + `EldenCameraC0:` | `EldenCamWl2868cOk=Yes`, `ChipID=0x82`, `LdoEnable=0x80` (`ZeroLeak=Yes`), `elden-aw99706-error=0` |
| **C1 (✅ Done `be3245ca`)** | Locked `ErhaiBacklight` `EldenCameraPower` WL2868C front LDO7/2/3 sequencing + clean-room `Gc08a8.h`/`EldenCamera.cpp` (`MXC`/`MMCX` + `TITAN_TOP` GDSC + `MCLK4` 19.2 MHz `hid=1`/`HW_CLK_CTRL=0` + `EGPIO_ENABLE` + `GPIO 117/118` I2C + `Reset GPIO 7`) | `elden-cam=1` + `EldenCameraGC08A8:` + zero SmartSens markers in `MH_FILESET` | Verified `0x08a8` (`2216`) across **10/10** cycles (`EldenCamC1Error=none`), `EndEnable=0x80` (`ZeroLeak=Yes`), `elden-aw99706-error=0` |
| **C2 (✅ Done `8c301986`)** | `csiphy4` 4-lane 336 MHz + `csid-lite0` + `tfe-lite0` WM0 + SMMU `0x1c00` + `Gc08a8Regs.h` full `3264×2448` RAW10 30 fps DMA + 64 KiB `0xa5` tail guard & quarantine fence | Same + ASan/UBSan `elden_camera_c2_host` | `3/3` frames at exact 30 fps (`IntervalMs=33`, `GuardOk=Yes`, `CleanOff=Yes`, `SMMU=0`, `EndEnable=0x80`, `ZeroLeak=Yes`) |
| **C3 (✅ Done `386d7802` → `6f08843a`)** | Continuous 30 fps ping-pong DMA + non-spinning `msleep(1)` + smooth AE / 50·60 Hz anti-banding + ABI v2 `Sm8750CameraUserClient` + `ErhaiCameraIsp.h` per-channel saturated highlight recovery (`erhaiIspShadePixelCcmFull`, pink ceiling-light pixels cut **99.1%**) + Apple-signed arm64e Lenovo `ErhaiCameraExtension.systemextension` in `graphics.trustcache` | Same + `ISP_HOST_ASAN_PASS` + `tablet_selfcheck --live` | Photo Booth live 30 fps `Front Camera` (`Lenovo Legion Y700 Gen 4`), 0 XNU spin warnings, crisp neutral white highlights, clean `s2idle` sleep/wake with 0 rail leak |
| **Rear R1–R3 (✅ Done `2241dacd`)** | WL2868C `powerOnRear()` (LDO7/1/4) + `S5kjns.h` / `S5kjnsRegs.h` + parameterized `EldenCamssC2.h` (`csiphy3`, `MCLK3`, `GPIO 11`, `CCI0 0x56`, `ldof1` ON-only, 36 MiB SMMU ping-pong, `stride=5104`, GRBG10, 50 Hz 957-line AE) + dual-device `ErhaiCameraExtension.m` (`Front Camera` + `Rear Camera`) | `elden-cam=1` + `EldenCameraS5KJNS:` + `EldenCameraGC08A8:` + 0 SmartSens markers | Boot R1 `ChipID=0x38ee` (`3/3`, `ZeroLeak=Yes`); `system_profiler SPCameraDataType` lists both `Rear Camera` (`...0002`) & `Front Camera` (`...0001`); crisp 12.5 MP `4080×3072` capture + seamless `Rear -> Front` back-to-back switch (`clean=1 guard=0 smmu=00000000 end=0x80 leak=1`, `AW99706 err=0`, 0 Wi-Fi/PCIe0 faults) |

---

## 3. Mandatory Safety Gates (Machine-Enforced)

1. **Binary Gate (`verify_release.py` & `elden-ota.swift`)**:
   - `elden-cam-probe` must be `0` or `1`; `1` requires `b"EldenCameraC0:"`.
   - `elden-cam` must be `0` or `1` (dual-sensor ABI v2 selects front/rear at runtime under `elden-cam=1`; invalid/unqualified values like `2` are rejected); `1` requires BOTH `org.erhai.driver.Sm8750Camera` AND `b"EldenCameraGC08A8:"`.
   - Whenever `org.erhai.driver.Sm8750Camera` is linked in `BOOT.BIN`, **forbid OnePlus SmartSens markers** (`sc820cs`, `sc1300cs`, `SC820CS`, `SC1300CS`, `SmartSens`) and require `b"EldenCameraGC08A8:"`.
2. **Board Contract & Patch Invariants (`test_verify_release.py`)**:
   - Validates `boards/elden/board.toml` `[camera]` / `[camera.wl2868c]` / `[camera.front]` / `[camera.rear]` constants, zero OnePlus PMIC rails, and zero GPIO collision with other subsystems.
   - Verifies Front GC08A8 + Rear S5KJNS ABI v2, 36 MiB SMMU ping-pong window, `ldof1` ON-only handling, `erhaiIspShadePixelCcmFull` highlight recovery, `powerOnRear`, and Lenovo-branded dual-camera CMIO extension invariants (`test_elden_camera_c2_invariants`, `test_elden_camera_c3_cmio_invariants`).
3. **WL2868C Shared-`i2c10` & `s2idle` Zero-Leak Protocol**:
   - All WL2868C I2C accesses MUST serialize through `ErhaiBacklight`'s `hwLock` (never map TLMM `i2c10` concurrently from a second driver).
   - Writable register allowlist: ONLY `{0x03..0x09, 0x0e}` (never write `0x00`..`0x02` or unknown regs).
   - Never clear `SYS_ENABLE` (bit 7 of `0x0e`) while any LDO bit `[6:0]` is enabled (`(en & 0x7f) != 0 && (en & 0x80) == 0` is an illegal fault state).
   - Mandatory forced power-off on probe error, client close, driver `stop()`, and `kIOMessageSystemWillSleep`, verified by readback `(LDO_ENABLE & 0x7f) == 0`.

---

## 4. Negative Counterexamples (反例矩阵 — All Must FAIL Gates / Tests)

| ID | Negative Counterexample (反例) | Why Dangerous | Guard / Test |
| --- | --- | --- | --- |
| **C-NEG-1** | Linking upstream `Sm8750Camera` without `EldenCameraGC08A8:` marker | Runs OnePlus SmartSens/RPMh code on TB322FC | `verify_release.py` + `test_elden_camera_gc08a8_binary_gates_and_counterexamples` |
| **C-NEG-2** | Leaked OnePlus `SC820CS`/`SC1300CS`/`SmartSens` strings inside `Sm8750Camera` | Touches GPIO 4/5 (AW88461 speaker bus!) and OnePlus PMIC LDOs | `verify_release.py` + `test_elden_camera_gc08a8_binary_gates_and_counterexamples` + `test_elden_camera_c3_cmio_invariants` |
| **C-NEG-3** | Enabling `elden-cam=1` without linking `Sm8750Camera` or marker | Silent misconfiguration / broken expectation | `verify_release.py` + `test_elden_camera_gc08a8_binary_gates_and_counterexamples` |
| **C-NEG-4** | Setting out-of-contract `elden-cam=2` boot-arg | Dual-sensor ABI v2 is gated by `elden-cam=1`; unknown boot-arg values must stay rejected | `verify_release.py` + `test_elden_camera_gc08a8_binary_gates_and_counterexamples` |
| **C-NEG-5** | `board.toml` `[camera]` contains OnePlus PMIC sensor rail (`ldob4`/`ldoi1`/`ldob11`/`ldob16`) | Over-voltages or conflicts with unrelated TB322FC PMIC rails | `test_elden_camera_gc08a8_board_contract_and_pin_isolation` |
| **C-NEG-6** | Camera GPIO list overlaps audio/touch/DP/haptics/LCD-bias/backlight pins | Can corrupt AW88461 audio, NT36536 touch, or LCD bias VSP/VSN | `test_elden_camera_gc08a8_board_contract_and_pin_isolation` |
| **C-NEG-7** | WL2868C `LDO_ENABLE` has `(en & 0x7f) != 0` at idle/sleep, or `en == 0x46` (`SYS_ENABLE=0` with LDOs on) | Breaks `0.38%/hr` `s2idle` standby or corrupts PMIC state | `test_elden_camera_gc08a8_binary_gates_and_counterexamples` (WL2868C invariant helper) |
| **C-NEG-8** | Writing WL2868C register outside `{0x03..0x09, 0x0e}` (e.g. `0x00` ID or `0x01` DISCHARGE/OCP) | Unintended PMIC configuration or brownout on shared `i2c10` | `test_elden_camera_gc08a8_binary_gates_and_counterexamples` (WL2868C allowlist) |
| **C-NEG-9** | Disabling shared `ldof1` (`vreg_l1f_0p88`) on rear S5KJNS teardown | Cuts power to `pcie0` / `pcie0_phy`, crashing WCN7851 Wi-Fi 6 | `EldenCamera.cpp` `voteCsiphyRailsOn` (ON-only) + `test_elden_camera_c3_cmio_invariants` |
