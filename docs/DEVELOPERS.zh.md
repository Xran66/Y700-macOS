# 开发者与 AI Agent 协作指南（`TB322FC` / `elden`）

[English](DEVELOPERS.md) · [中文 README](../README.md) · [安全红线](../SECURITY.md)

本仓库采用 **可执行配置 + 刷前门禁 + 自动化单测** 管理全部硬件约束，避免散文文档过时漂移。二次开发或让 AI Agent 协助时，请直接读取下方单一真源文件。

## 单一真源索引

| 文件 | 用途 |
| --- | --- |
| [`boards/elden/board.toml`](../boards/elden/board.toml) + [`gop.toml`](../boards/elden/gop.toml) | TB322FC 实机硬件定义：CSOT 3K 屏（`1904×3040` / 16:10 HiDPI、`v0.15.0` `gop.toml`）、双 USB-C 热敏电阻（`0x747`/`0x147`）、传感器轴向（`a-x+y-z`）、RTC（`0xb0`）、SIP（`0x86f`）、WCD9395 双麦、前后双摄（`WL2868C`/`GC08A8`/`S5KJNS`） |
| [`config/elden_config.toml`](../config/elden_config.toml) | 分区 LBA（`sda1..sda15` 禁写红线、`sda17..sda19` macOS 布局）、AVB 绿锁校验参数、联想固件 SHA-256 指纹、禁用模块黑名单及构建 Profile |
| [`config/pitfall_registry.toml`](../config/pitfall_registry.toml) | 全部 50 条实机踩坑记录的机器可校验索引，1:1 映射到 `verify_release.py`、`tablet_selfcheck.py`、`elden-pack-boot.sh` 与 `tests/` 中的自动化守卫 |
| [`config/experiments.jsonl`](../config/experiments.jsonl) | 结构化实机试验台账（`#1..#N`、Profile、8 位 SHA-256、状态与实测结果） |
| [`config/roadmap.toml`](../config/roadmap.toml) | 项目路线图规范（`T1_near` / `T2_mid` / `T3_long`）：已完成与待推进轨道、上游参考、安全门禁与验收标准 |
| [`patches/v0.15.0-elden/`](../patches/v0.15.0-elden/series) | 按子系统拆分的纯文本补丁集（8 份补丁、146 个文件、0-fuzz、零二进制占位），基于上游 `v0.15.0`（`c5dee36`，TurnipMetal） |
| [`SECURITY.md`](../SECURITY.md) | 硬件安全红线、禁用驱动清单与无损还原原厂安卓流程 |

## 标准构建、门禁与刷写流程

1. **增量编译单个内核驱动（Linux 构建机）**：
   ```bash
   scripts/builder/elden-compile-driver.sh <Driver> <RelativeCpp> <DescriptorJson>
   ```
   按需核对 `tools/build-support/drivers.py` 与 `drivers/soc/power/compile.py` 中的板级宏（`ERHAI_BOARD=elden`、`ELDEN_POWER_READONLY=1`、`ELDEN_BT_WCN7861=1`、`NATIVE_GOP_IOMFB_ABI=2`）。
2. **重链内核并打包 `BOOT.BIN`**（仅当 `project.img` 负载或显示方向变化时加 `--rebuild-project`，严禁改动 `disk.img`）：
   ```bash
   scripts/builder/elden-pack-boot.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip [--rebuild-project]
   ```
3. **拉回镜像、跑预刷门禁并生成 `esp.fat`（宿主机）**：
   ```bash
   scripts/stage_esp.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip
   ```
4. **更新启动分区 — 推荐机内 OTA，或 6 秒 9008 线刷**：
   ```bash
   scripts/ota_push.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip --reboot
   # 首次安装或救砖使用 9008（彻底关机 -> 仅按住音量+键插长边 USB-C 3~5 秒）：
   scripts/flash_esp.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip
   ```
5. **在 macOS 上编译配套工具**：
   ```bash
   bash tools/EldenOta/build_elden_ota.sh && bash tools/EldenHaptics/build_elden_haptic.sh
   ```
   原地升级 `EldenStatus.app` / `elden-refreshd` / `elden-ota` 时直接覆盖文件并用 `launchctl kickstart -k` 重启，避免删除重装 plist 导致系统重复弹窗。
6. **提交前必跑全部门禁与单测**：
   ```bash
   python3 scripts/check_docs_and_pitfalls.py && python3 -m unittest discover -s tests
   ```

## 新增硬件适配或防坑规则

1. 先在 `scripts/verify_release.py`、`scripts/tablet_selfcheck.py` 或 `tests/test_verify_release.py` 中写可执行守卫；
2. 在 `config/pitfall_registry.toml` 注册对应条目与 `guards` 引用；
3. 实机验证后向 `config/experiments.jsonl` 追加一行 JSON 记录；
4. 严禁向 `boards/elden/`、`config/`、`patches/` 或文档中泄露个人路径、设备序列号、Wi-Fi 名称或局域网 IP。
