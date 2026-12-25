# Contributing / 贡献指南 (`legion-y700-gen4-macos`)

Thank you for helping bring up native macOS 27.3 on the Lenovo Legion Y700 Gen 4 (`TB322FC` / `elden`)!  
感谢参与联想拯救者 Y700 四代（`TB322FC` / `elden`）原生 macOS 27.3 的适配与改进！

---

## Current Baseline & Open Tracks / 当前基线与开放方向

Full machine-readable track specs, safety gates, and acceptance criteria live in [`config/roadmap.toml`](config/roadmap.toml).  
完整的路线图、安全门禁与验收标准见 [`config/roadmap.toml`](config/roadmap.toml)。

- **Verified `KNOWN_GOOD` baseline (`3fa7608f`, upstream `v0.15.0` `c5dee36` TurnipMetal)**:
  - USB-C DisplayPort Alt-Mode native 2K 60Hz dual-display (`elden-dp-mode=6`, 100% hardware UBWC 5.0 zero-copy, physical hotplug, `Sm8750Policy` docked sleep guard)
  - 3K 60–165 Hz DPU UBWC 5.0 zero-copy flip + 2-LM `singlePair` HW cursor, Adreno 830 TurnipMetal + 6 MiB LLCC/IFPC, Wi-Fi 6 PCIe0 MSI, Bluetooth 6, Iris VPU 3.5
  - Front `GC08A8` + Rear `S5KJNS` dual 30 fps CMIO cameras, dual `AW88461` speakers + `WCD9395` dual mics, `AP501U` active stylus, dual `AW86937` haptics, 2-ch rear torch, ~50 W dual-port PD/PPS charging & telemetry, atomic `elden-ota`, and `s2idle state=3` deep sleep.
- **Open for contribution / 欢迎参与的方向**:
  - **Built-in microSD / TF card live mount test (`SDCC2`)**：`EldenSdhcDisk` 只读驱动已上线，欢迎持有实体 TF 卡的玩家补充读盘实测与后续安全写路径评估。
  - **TB322FC 12GB+256GB / 不同 ZUXOS 版本分区模板**：详见 [Issue #1](https://github.com/chenyuhao0628/legion-y700-gen4-macos/issues/1)，无需解锁 BL，仅需提交只读分区体检报告。
  - **External Display Mirror Scaling (`VIG2` + QSEED)**：目前外接 DP 扩展模式完美，若需“镜像并优化内建显示器”的硬件缩放可探索切换外接通道至 `VIG2`。
  - **Wi-Fi TSO/LRO / 802.11be (EHT)** 与 **多系统启动切换器**。

---

## Hard Rules for Every PR / 提交 PR 必守红线

1. **Source & Text Only / 严禁上传专有二进制**：Never commit `.img`, `.bin`, `.mbn`, `.elf`, `.dmg`, `BOOT.BIN`, or secrets (CI blocks them automatically).
2. **Preserve Safety Gates / 保持门禁同步**：Any new boot-arg, firmware pin, or profile must be updated in `config/elden_config.toml` and covered by `scripts/verify_release.py` and `tests/`.
3. **Hardware Evidence & Privacy / 实机证据与隐私脱敏**：Hardware claims should append one sanitized JSON line to `config/experiments.jsonl` and register new pitfalls + automated guards in `config/pitfall_registry.toml` (zero personal paths, serials, SSIDs, or LAN IPs).
4. **License / 协议与归属**：Add `SPDX-License-Identifier: BSD-2-Clause-Patent` (or matching upstream SPDX header) to new files and update `NOTICE` when referencing third-party work.

---

## Local Checks Before Opening a PR / 提交前本地自检

```bash
python3 scripts/check_docs_and_pitfalls.py
python3 -m unittest discover -s tests -v
bash -n scripts/*.sh scripts/builder/*.sh
python3 scripts/verify_release.py --xml templates/qdl/flash_esp.xml
```
