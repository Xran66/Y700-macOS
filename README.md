# macOS on Lenovo Legion Y700 Gen 4

联想拯救者 Y700 第四代（**TB322FU / elden / Snapdragon 8 Elite**）的实验性 macOS 移植。这里发布板级适配、驱动构建脚本、独立横屏键盘和实机测试数据。测试基线为上游 v0.14.0。

**特别感谢 GitHub 项目 [yzddmr6/onepluspad-2-pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) 及所有贡献者。** 本项目基于其原生 macOS 移植工作，沿用启动链、驱动框架、构建工具与测试方法。[上游源码版本](https://github.com/yzddmr6/onepluspad-2pro-macos/tree/190aa67ffd3069f0e4b33e0123f2e9b8c246e615) · [版权与来源](NOTICE) · [许可证](LICENSE)

> **仅发布源码。** 仓库没有 macOS 镜像、原厂固件、签名私钥、分区备份或可直接刷入的安装包。只在 TB322FU 上进行过实机验证。请勿把一加平板的安装器、分区地址或其他设备的刷机 XML 用在 Y700 上。

## 最近更新

最新组合构建入口是 [y700_sdhc/build.py](y700_sdhc/build.py)。本次同步了 v5 使用的双麦克风、传感器、旋转服务和手电筒改动。自行构建时请按[传感器配置说明](BUILD.md#传感器配置)准备本机文件。

| 模块 | 变化 | 验证范围 |
| --- | --- | --- |
| [内置双麦克风](y700_sdhc/build.py) | 调整 SoundWire 采集通路、偏置和增益，使用 AMIC1 和 AMIC4 | 已检查驱动对象和最终内核，未评估不同场景下的录音质量 |
| [自动旋转](y700_builtin/service.py) | 按 Y700 面板方向映射四个角度，自动旋转时继续跟踪原生键盘区域 | 已验证[配置生成工具](y700_sdhc/make_y700_sensor_pack.py)在测试机备份上的输出，其他设备需使用自己的校准 |
| [手电筒](y700_sdhc/torch_priv.cpp) | 菜单栏提供关、低、中、高四档，允许管理员或本机当前登录用户控制 | 主机模拟测试覆盖访问判断，未测持续照明时长 |
| [TF 卡](y700_sdhc/sdhc.cpp) | 接入 SDCC2，处理插拔、读写、弹出和唤醒后重新识别 | 主机测试覆盖时钟、引脚配置、卡容量和 CID 解析 |
| [休眠](y700_sdhc/build.py) | 接入 s2idle，保留电源键唤醒，跳过原机型面板的冷启动流程 | 编译与启动参数检查，长期待机功耗仍需实测 |
| [刷新率](y700_refresh/) | 提供 60、90、120、165 Hz 四档，默认 120 Hz | 已检查四档时序。下方的拖窗数据来自 120 Hz 模式 |
| [双 USB-C](y700_dual/dual.c) | 纯供电的 PD/PPS 充电器不再占用共享数据通道，另一口可供外设使用 | 模拟充电器与鼠标同时连接、重复通知和拔插 |
| [菜单栏](y700-macos/userland/menubar/) | 新增旋转锁定和手电筒控制，更新 Y700 项目链接和中英文界面，保留 PD/PPS 功率跳零修复 | 充电问题经过双口实测和 453 组读数回放 |
| [原生键盘](y700_builtin/builtin.h) | 桌面和锁屏共用触控区域判断，锁屏保持当前方向。关闭键盘后恢复原区域的多点触控 | 桌面关闭及重开已实测。横屏锁屏需与不同缩放模式分别验证 |
| [小组件](y700_sdhc/aks_unlock.cpp) | 处理空密码账号首次登录后仍显示占位内容的问题 | 模拟测试覆盖空密码与受密码保护的账号。尚未逐个验证小组件 |

**充电功率怎么看**　菜单栏带 `+` 的数值表示电池净充功率。输入电压或电流读数异常时，面板会切换到这个数值。USB 电流表还会计入平板自身耗电和转换损耗。没有可信读数时显示 `--`。详见[采样和验证说明](y700_status/README.md)。

## 既有实机记录

| 功能 | 在测试机上的表现 | 实现 |
| --- | --- | --- |
| 显示 | 1904 × 3040 原生面板，横屏 270°，2 倍缩放，物理刷新约 120 Hz。硬件同步翻页后，手动拖窗未再观察到撕裂 | [显示适配](y700_display/) |
| 触摸 | 统一按下和移动的坐标换算，修正物理尺寸。重复点击和拖动通过实测 | [触控适配](patch_y700_touch.py) · [坐标验证](analysis_y700/verify_touch.py) |
| 双 USB-C | 两个接口分别接键鼠均可用。两口共用控制器，长边连电脑调试时先拔下数据线再测试外设 | [角色切换](y700_dual/) |
| 背光 | 可从系统调节亮度，滑块最低档仍可见，关屏独立处理 | [AW99706A](y700_av/backlight.cpp) |
| 内置扬声器 | 两颗 AW88461，经第二路 MI2S 的 SD1 播放 48 kHz 双声道。保留额外衰减 | [音频适配](y700_av/) |
| 实体按键 | 修正音量加减反向。关闭整机睡眠时，短按电源键熄屏，再按唤醒 | [按键映射](y700_input/build_input.py) · [电源策略](y700_power/) |
| 横屏键盘 | Y700 Keyboard 1.3.1 支持简体拼音和 ABC，处理重新聚焦后才能组词的问题，菜单栏仅显示键盘图标 | [源码与使用说明](Y700Keyboard/) |

## 拖窗帧率

相同的 AppKit 窗口移动测试中，更新前测得 **43.0 FPS**，启用硬件垂直同步和翻页后三轮平均 **109.3 FPS**。三轮记录到的 1,332 帧均由显示控制器翻页，未回退到 CPU 复制。

| 更新前 | 第 1 轮 | 第 2 轮 | 第 3 轮 |
| ---: | ---: | ---: | ---: |
| 43.0 FPS | 103.2 FPS | 110.1 FPS | 114.6 FPS |

面板扫描频率和应用交付新帧的速率是两项不同的指标。结果来自单台设备的短时测试，不能保证每个应用持续达到 120 FPS。[测试方法、原始数据与限制](y700_display/README.md)

## 从哪里开始

- **只想使用横屏键盘**，可单独构建 [Y700 Keyboard](Y700Keyboard/README.md)，不需要重建系统。
- **检查代码**，在 Linux 或 WSL 安装 Python 3.11+、Clang、GCC 和 G++，运行 `bash check.sh`。这组测试无需连接平板。
- **研究完整移植**，先读 [构建说明](BUILD.md)。板级差异在 [板级配置](y700-macos/boards/erhai/)，入口按功能组合列在构建说明中。保留的 `erhai` 路径和名称来自上游。
- **切换 NativeMetal 图形栈**，见 [NativeMetal 集成说明](y700_nativemetal/README.md) 与 [native-metal/](native-metal/)：用原生 `AIR -> NIR -> IR3 -> PM4` 替换 `metal2vulkan` + Turnip，arm64e `NativeAdrenoMetal.bundle` 由 GitHub Actions（`.github/workflows/native-metal.yml`）或本机容器交叉编译构建，`y700_nativemetal/build_image.py` 负责打包 `BOOT.BIN`、ESP sparse 和 elden-v4 格式的 `boot_a/boot_b` 镜像。
- **接手 NativeMetal A830 调试**，先读 [阶段总结与交接（2026-12-24）](HANDOFF.md)：当前状态、已修问题、编译配方（含内核 kext 重编 [`y700_nativemetal/kext/`](y700_nativemetal/kext/README.md)）、踩坑与未解决项。
- **查看原始工程**，[y700-macos/](y700-macos/) 目录保留上游源码和本地适配。该目录中的安装说明针对原机型。

## 限制与调试环境

- 当前为开发版本。调试构建可开启 USB Shell 和 HID 输入，连接的电脑可控制设备。只连接可信电脑，勿在这类测试配置上处理敏感数据。
- 原生键盘触控适配面向单内屏、270° 横屏、1520 × 952 点、2 倍缩放。键盘区和误触区采用单指指针，其他区域保留多点触控。启用手写笔时暂停转换。
- TF 卡热插拔及休眠恢复仍需更多实体卡验证，请先备份并在拔卡前使用系统弹出功能。
- 不同版本、容量和分区布局可能不兼容。测试结果只覆盖上表项目。刷写前请单独备份自己的设备，并确认有可用的恢复路径。

## 致谢与许可

上游仓库的实际地址是 [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos)。感谢 yzddmr6、上游贡献者及 [NOTICE](NOTICE) 中列出的相关项目。Y700 适配由本仓库独立维护。

保留上游版权、许可证和来源记录。各文件采用其标明的 SPDX 许可证，第三方条款见 [LICENSES](y700-macos/LICENSES/)。上游文档中提到的原厂固件未随本仓库发布。独立键盘使用 [MIT 许可证](Y700Keyboard/LICENSE)。本项目与 Apple、Lenovo、Qualcomm 和 OnePlus 无官方关联。
