# 社区 Y700 仓库评估（2026-12-24）

基线：`Xran66/Y700-macOS` main（v0.14.0 + NativeMetal，HEAD `f86fd08`）。
本文只做评估与合并清单，**尚无社区代码进入 main**。

## 1. 两个仓库是什么

| 仓库 | 定位 | 结论 |
| --- | --- | --- |
| `miaoyu114514-coder/Y700-macOS` | 只有 3 个提交 `e1020c3` / `b938cc8` / `917f843` | 这 3 个提交是我们 fork 的祖先（已包含）。**没有新内容可合并**。其 README 是旧版板级说明。 |
| `chenyuhao0628/legion-y700-gen4-macos` | 独立重构，基于上游 **v0.15.0 TurnipMetal**（README 记 `c5dee36`，稳定版 `d05d2671`） | 有价值的增量主要在**驱动/用户态功能**，不是 NativeMetal 路线。 |

`chenyuhao0628` 许可证 BSD-2-Clause-Patent，作者 chenyuhao0628 and contributors，
部分来自 onepluspad-2pro-macos（yzddMr6）。任何并入都要带 NOTICE 归属与原始许可证。

仓库结构：`boards/elden/`、`patches/v0.15.0-elden/`（8 个补丁、138 个不同文件、约 2 万行 diff）、
`config/pitfall_registry.toml`（48 条踩坑）、`config/elden_config.toml` + `experiments.jsonl`、
`scripts/`（构建/校验/刷机）、`tools/Elden*`（键盘/状态/OTA/解锁/触感）、`tests/`（安全门禁单测）。

## 2. 他们的增量（我们 fork 没有或不同的）

对照 `patches/v0.15.0-elden/*.patch` 的 138 个文件：103 个路径我们也有（内容已分叉），
35 个文件我们**完全没有**。按子系统：

### 2.1 完全没有的（35 个新文件）

- **握持/触觉**：`EldenHaptics.h`（`tools/EldenHaptics/elden-haptic.c`）——双 AW86937 线性马达。
- **手写笔**：`EldenPen.h`、`EldenPenHost` —— AP501U 主动笔 SPI HID（19040×30400 / 4095 级压感 / ±60°）。
- **相机**：`EldenCamera.cpp`/`Gc08a8*`/`S5kjns*`/`ErhaiCameraIsp.h`/`EldenWl2868c.h`/`EldenFsa4480.h` ——
  前摄 GC08A8 8MP、后摄 S5KJNS 12.5MP、ISP NEON、WL2868C 供电、CMIO 扩展。
- **充电保护**：`EldenChargeLimit`（80% / 旁路 40–60% / 45°C 滞回）。
- **传感器/旋转**：`GopRotate.h`、`rotate-tile.cpp`、`VirtualKbdHid.h` —— 四向旋转、竖屏软键盘；
  pitfall 28 说 sensors 需 `mount_matrix [[0,-1,0],[1,0,0],[0,0,-1]]` 与 `/vendor/.../config/json.lst` 垫片。
- **SDHC/TF**：`EldenSdhc.h`（SDHCI-MSM v5，0x7202，默认只读 `elden-sdhc=1`，双边缘热插拔，
  3.3V-only，禁止 1.8V UHS-I 切换）。注意：**我们已有** `y700_sdhc/sdhc.cpp`（另一路 SDCC2 实现）。
- **WiFi 轮询**：`WifiPollAdapt.h`（250..6000 µs 自适应，sysctl `sm8750_wifi_poll_adapt`）。
- **构建/签名**：`scripts/elden-sign-boot.py`、`tools/elden-sign-boot.py`（boot AVB 签名）。

### 2.2 修改了我们也有路径的文件（103 个）中最值得看的

- `02-display-dpu-backlight.patch`：AW99706 背光白名单、awake floor clamp（pitfall 17）、
  DPU 2-LM `singlePair` 光标（pitfall 34）、息屏/睡眠连接（pitfall 2/19/32）。
- `06-wifi-bt-usb-dp-gpu.patch`：WCN7861 BT `capturePeri` IBS ack 与 6 个 `_BCM_ByteStreamEventParser`
  VSC >=2B 回复（pitfall 18）；WiFi `decodeLinkCookie`（pitfall 21）；GPU LLCC/IFPC（pitfall 43）。
- `03-touch-pen-vkbd.patch`：GENI SE4 `ifdis` fast-skip、FastSpiOps 回退（pitfall 44）、
  触控 6x 冷唤醒优化（pitfall 40）。
- `04-audio-aw88461-mic.patch`：双 AW88461 外放 + WCD9395 双麦（pitfall 31/37）。
- `05-power-charge-thermal.patch`：电源键/息屏（pitfall 19/32）、83→85°C 热限幅（pitfall 13）。
- `08-build-tools-and-signing.patch`：`drivers.py`/`collection.py`/`rotate.py` 的 board 化与签名步骤。

### 2.3 关键踩坑（pitfall_registry，48 条，逐条可检索）

最相关十条：2（息屏黑屏）、3（boot-guard 时限）、9（autoLoginUserScreenLocked）、13（热限幅）、
17（背光保护）、18（BT VSC/IBS）、28（sensors 配置）、32（息屏 Broadcast 时序）、
42（锁屏分辨率/旋转同步）、43（GPU LLCC）、46/47（v0.15.0 预构建 userland/kernel 与板子不匹配）。

## 3. 为什么不能直接合并

1. 我们的主线是 **NativeMetal（AIR→NIR→IR3→PM4）**，他们是 **v0.15.0 TurnipMetal**。
   两者替换不同的图形用户态与内核接口，补丁不能整份套用。
2. 他们 8 个补丁是对 **上游 v0.15.0 源码**的 diff；我们的 `y700-macos/` 是 v0.14.0 + 自己 fork 的
   众多本地补丁（NativeMetal 接口、Y700 二进制补丁等），文件已分叉。
3. 他们的构建链是 `patches → boards/elden → scripts/builder/*`，我们是 `y700_av/y700_display/
   y700_sdhc/...` 的**二进制对象补丁 + 重新链接**，不能混用构建根。
4. 他们 48 条 pitfall 里有多条是对自己架构的约束（如 `ERHAI_BOARD=elden`、`elden-sdhc=1` 等新命名），
   照搬会产生悬空开关。

## 4. 合并策略（待执行，按优先级）

| 优先级 | 子系统 | 动作 | 依赖 |
| --- | --- | --- | --- |
| P0 | 息屏背光常亮 | 取 pitfall 17 的 AW99706 白名单 + clamp，并对照我们 `y700_av/backlight.cpp` | 需重编 `Backlight/ErhaiBacklight`、`NativeGopDisplay` |
| P0 | 横屏/旋转退化 | 恢复 `y700_display` DPU 补丁 + `sm8750-rotate=3` 参数；研究 pitfall 28/42 | 我们自己的 DPU 对象 |
| P1 | BT 键盘 | 对照 pitfall 18 的 VSC/IBS 修补；先确保 `patch_y700_gpu_bt.py` 的 brhb 改名生效 | 蓝牙对象 |
| P1 | TF 卡 | 比较 `EldenSdhc.h` 与我们的 `y700_sdhc/sdhc.cpp`，取只读/热插拔/3.3V 约束 | 我们已有 SDHC，先评估 |
| P1 | 触控/笔 | pitfall 40/44（GENI fast skip、FastSpiOps 回退）、AP501U HID | 触控对象、用户态 |
| P1 | 相机 | GC08A8/S5KJNS/ISP NEON/WL2868C（大块工作） | 驱动 + CMIO |
| P2 | 握持/触感、充电保护、OTA、解锁、EldenStatus | 决定是否纳入产品范围后再评估 | 用户态 |
| 暂不 | GPU TurnipMetal、v0.15.0 整套 | 与我们 NativeMetal 路线冲突；只提取 pitfall | — |

实施规则：
- 每个合并项先写一条 pitfall/回归测试，再改代码；拿不准的放 `analysis_y700/` 讨论稿，不进 main。
- 保留 `BSD-2-Clause-Patent` 头与 NOTICE 归属；不要复制他们的固件/镜像（仓库本身也不含）。
- 不能改坏已实测的 Y700 二进制补丁链路：**每次重链接后要保留**
  `Sm8750Bluetooth` 的 `brhb` 改名、`ErhaiBacklight/Backlight`、`NativeGopDisplay`、`Sm8750Dpu`、
  `ErhaiAudio/ErhaiAudioOutput` 这 4 个专属集合条目与 28 个已打补丁对象（见 HANDOFF §10.2）。

## 5. 下一步（按顺序）

1. **正确重建带 Y700 补丁的构建根**：以上游预构建为底，跑 `y700_av/build.py`、`y700_display/build_display.py`、
   `y700_sdhc/build.py` 等覆盖层（需要 `/root/y700-build`、`/root/y700-combined`、`root/y700-av/stock.*` 等本地输入），
   不要直接把上游 `collection.py` 的 22 个 MODULES 链接结果刷上机（已证实会丢 4 个专属驱动，导致蓝牙/旋转/背光退化）。
2. 在完整基线上只合入 `1fcae1b` 的 watchdog 源码改动，重编 55 个 GPU 对象（`.c` 用 clang，`.cpp` 用 clang++，
   `-fno-stack-check` 处理 `___chkstk_darwin`），重链接并刷 `macos_esp`。
3. 用 `sm8750-gpu-hang-ms=60000` 诊断过：recoveries 可稳定在 1，说明 mediaanalysisd 的 dispatch 合法地超过 10s。
   默认值是否改大需再评估（现无 active 60s 实验内核，设备已回退原版）。
4. 再按第 4 节逐项合并社区修复；先做 P0（息屏背光），再做 P1。
