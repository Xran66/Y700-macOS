<div align="center">

# 联想拯救者 Y700 四代 · 原生 macOS

**把满血桌面级 macOS 27.3，装进 8.8 英寸 · 3K 165Hz 骁龙 8 至尊版掌机平板**

[English](README.en.md) · [下载预编译工具包 (Releases)](https://github.com/chenyuhao0628/legion-y700-gen4-macos/releases) · [安全红线](SECURITY.md) · [开发者文档](docs/DEVELOPERS.zh.md)

<table>
  <tr>
    <td align="center" width="58%">
      <img src="docs/images/hero-handheld-landscape.webp" alt="联想拯救者 Y700 四代横屏原生 macOS 27.3" width="100%" /><br/>
      <b>横屏桌面形态（3040×1904 · 60–165Hz 自适应）</b><br/>
      <sub>真机直出截图 · <a href="docs/images/desktop-showcase.png">查看原图</a></sub>
    </td>
    <td align="center" width="42%">
      <img src="docs/images/hero-handheld-portrait.webp" alt="联想拯救者 Y700 四代竖屏掌持与液态玻璃软键盘" width="100%" /><br/>
      <b>竖屏掌持形态（直接触控 · 液态玻璃软键盘）</b><br/>
      <sub>真机直出截图 · <a href="docs/images/portrait-keyboard.png">查看原图</a></sub>
    </td>
  </tr>
</table>

<p>
  <img src="docs/images/about-system-settings.webp" alt="系统设置关于本机实机截图" width="88%" /><br/>
  <sub><b>系统设置 → 关于本机（实机直出）</b>：Lenovo Legion Y700 Gen 4 · Snapdragon 8 Elite · 14.94 GB · 3040×1904</sub>
</p>

</div>

> **保留原厂 Bootloader 绿锁**，不解锁、不动原厂保护分区，随时一键无损回原厂安卓。  
> 当前最新稳定版：**`3fa7608f`**（基于上游 `v0.15.0` TurnipMetal · 配置 `gpu_touch_wifi_usb_s4b6b_dpuflip`）

---

## 用起来怎么样？

- **出门掌持，回家一线连 2K 双屏**：长边 Type-C 插上扩展坞或显示器即插即用，2K 60Hz 硬件直出原生扩展屏，拔线自动切回单屏、插回自动亮屏，完全不用敲命令。
- **3K 165Hz 高刷 + 满血 GPU 加速**：原生 16:10 视网膜屏支持 60–165Hz 切换与静置自动降帧省电；Adreno 830 现已跑上 `v0.15.0` **TurnipMetal**（实测 1.88 TFLOPS FP32），日常操作和 4K 视频硬解都很跟手。
- **不带键鼠也能顺手操作**：直接多点触控、专为 8.8 寸屏设计的 6 行液态玻璃软键盘、免蓝牙直连的 AP501U 压感手写笔，加上双扬声器、双麦克风、前后双摄和双线性马达，开会、看片、写字、码代码都够用。
- **真正省心的续航与快充**：16 秒冷开机，电源键一键深度休眠/秒唤醒（整夜掉电约 3%）；插原厂 68W 充电器双口直充可达 ~50W 入电池，状态栏还能一键切 80% / 旁路供电保护电池。

---

## 功能支持一览

| 模块 | 状态 | 实际体验 |
| --- | :---: | --- |
| **外接 2K 显示器（USB-C DP 双屏）** | ✅ 可用 | 长边 Type-C 接扩展坞/显示器即插即用，原生 `2560×1440@60Hz` 硬件零拷贝双屏扩展，支持物理热插拔，插坞锁屏不死机 |
| **3K 165Hz 内屏 & 护眼 / 旋屏** | ✅ 可用 | 原生 `3040×1904` 视网膜屏 + 硬件零拷贝显示与硬件光标，支持 60–165Hz 自适应高刷、硬件夜览、自动亮度与四向自动旋屏（可一键锁定） |
| **GPU 加速 & 4K 视频硬解** | ✅ 可用 | Adreno 830 原生 **TurnipMetal**（冷启动 45 ms、提交延迟 21.9 µs、1.88 TFLOPS）与 Iris VPU 3.5 硬件编解码 |
| **触控、软键盘 & 压感手写笔** | ✅ 可用 | 原生多点触控 + **EldenKeyboard `v3.4`** 浮动软键盘；支持联想 **AP501U** 主动笔（4095 级压感、±60° 倾角，免蓝牙配对落屏即写） |
| **扬声器、麦克风 & 前后双摄** | ✅ 可用 | 双立体声扬声器 + 内置双麦录音；前后双摄（前 8MP / 后 12.5MP 四合一）30 fps 实时流，原生系统相机扩展，切镜流畅、停流不漏电 |
| **Wi-Fi 6 & 蓝牙 6** | ✅ 可用 | 5 GHz WPA3 Wi-Fi 6（支持漫游与 Finder SMB 局域网共享）及蓝牙耳机、键鼠外设 |
| **USB-C 扩展坞 & 双口快充** | ✅ 可用 | 长边口支持扩展坞、键鼠、U 盘、移动硬盘与外接显示器；双口均支持原厂 68W PD/PPS 快充（实测约 50W 入电池），可边用扩展坞边充电 |
| **深度休眠、充放保护 & 机内更新** | ✅ 可用 | 电源键一键深睡秒醒；菜单栏免密码切换 80% / 40–60% / 旁路充放保护与温控显示；支持免 9008 机内原子级 OTA 更新与自动回滚 |
| **双线性马达 & 后置手电筒** | ✅ 可用 | 双 X 轴线性马达震动反馈（免密码触发）与四档亮度后置手电筒（菜单栏一键开关） |
| **内置 microSD 读卡器** | 🚧 驱动就绪 | 只读存储驱动与热插拔检测已上线，待实体 TF 卡完成挂载验盘 |

---

## 刷机前请先确认

> [!CAUTION]
> 本项目适合有基础折腾经验的玩家，动手前务必留意以下四点：
> 1. **仅适配联想拯救者 Y700 四代（`TB322FC`）**，切勿跨机型刷入；
> 2. **先备份再操作**：务必备份原厂 `boot_a`、`vbmeta_a` 与 LUN0 分区表，刷写时保持电量 **≥ 50%**；
> 3. **零专有文件分发**：本仓库不含任何苹果 macOS 镜像或联想/高通专有固件，所需固件均从你自己的平板提取；
> 4. 所有刷写脚本都内置防呆红线，禁止触碰原厂保护分区（`sda1..sda15`），详见 [SECURITY.md](SECURITY.md)。

---

## 4 步快速上手

日常只想安装配套桌面工具的，可以直接去 [Releases](https://github.com/chenyuhao0628/legion-y700-gen4-macos/releases) 下载预编译工具包；需要从源码完整构建的按下面 4 步即可（详细说明见 [docs/DEVELOPERS.md](docs/DEVELOPERS.md)）：

1. **提取并校验本机固件**：
   ```bash
   python3 scripts/check_firmware_pins.py --fw-root <本地固件目录> --require-video --require-audio
   ```
2. **拉取上游源码（`v0.15.0`）、打入 `elden` 补丁并打包**：
   ```bash
   git clone https://github.com/yzddmr6/onepluspad-2pro-macos.git && cd onepluspad-2pro-macos
   git checkout c5dee36
   git apply <本仓库>/patches/v0.15.0-elden/*.patch
   cp -r <本仓库>/boards/elden boards/
   <本仓库>/scripts/builder/elden-pack-boot.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip --rebuild-project
   ```
3. **刷前自动体检并写入启动分区**（约 6 秒；装好系统后日常升级可直接用 `scripts/ota_push.sh` 免 9008 更新）：
   ```bash
   scripts/stage_esp.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip
   scripts/flash_esp.sh --profile gpu_touch_wifi_usb_s4b6b_dpuflip
   ```
   > 进 9008 方法：彻底关机后，**只按住音量+键**，插上长边 USB-C 数据线 3～5 秒。
4. **随时一键无损还原原厂安卓**：
   ```bash
   scripts/restore_android_boot.sh --boot-img <原厂boot_a.img> [--restore-gpt <原厂gpt_main0.bin>]
   ```

### 交给 AI Agent 自动协助（复制即用）

在用 Claude Code、Cursor、Codex、Antigravity 或 Gemini CLI？直接把下面这段话发给它，它会自动读完本仓库的硬件红线和校验脚本，一步步带你体检、构建或安全更新：

```text
请根据 https://github.com/chenyuhao0628/legion-y700-gen4-macos 帮我的联想拯救者 Y700 四代（TB322FC / elden）准备或更新原生 macOS（v0.15.0 / 3fa7608f）。
先阅读 SECURITY.md、docs/DEVELOPERS.zh.md、config/elden_config.toml 和 config/pitfall_registry.toml，严格遵守 LUN0 保护分区 sda1..sda15 禁写红线，刷写前必须通过 check_firmware_pins.py 与 verify_release.py 门禁，再一步步引导我操作。
```

---

## 配套桌面工具

- **EldenStatus**（[tools/EldenStatus](tools/EldenStatus)）：菜单栏控制中心，一键切 60–165Hz 刷新率、80%/旁路充电保护、四档手电筒、旋转锁，实时看双口功率与整机温度。
- **EldenKeyboard `v3.4`**（[tools/EldenKeyboard](tools/EldenKeyboard)）：适配 8.8 寸小屏的 6 行液态玻璃软键盘，走内核虚拟硬件键盘，不弹辅助功能权限窗。
- **EldenOta**（[tools/EldenOta](tools/EldenOta)）：机内 `BOOT.BIN` 安全更新与一键回滚工具，彻底告别反复进 9008。
- **EldenHaptics**（[tools/EldenHaptics](tools/EldenHaptics)）& **EldenUnlock**（[tools/EldenUnlock](tools/EldenUnlock)）：双线性马达触控震动工具与触控 PIN 锁屏解锁插件。

---

## 开发者与技术文档

全部硬件参数、分区表、50 条实机踩坑自动化守卫与实验记录均已结构化沉淀，方便二次开发与排障：

- **开发者入口**：[docs/DEVELOPERS.zh.md](docs/DEVELOPERS.zh.md)（[English](docs/DEVELOPERS.md)）
- **板级配置与真源**：[boards/elden/board.toml](boards/elden/board.toml) · [config/elden_config.toml](config/elden_config.toml)
- **踩坑守卫与实验台账**：[config/pitfall_registry.toml](config/pitfall_registry.toml) · [config/experiments.jsonl](config/experiments.jsonl)
- **本地门禁与回归测试**：`python3 scripts/check_docs_and_pitfalls.py && python3 -m unittest discover -s tests`

---

## 致谢与开源协议

- 感谢上游项目 **[yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos)** 以及 UniXNU / Snapdragon SM8750 开源社区的探索与贡献。
- 本仓库原创代码、脚本、工具与补丁采用 **BSD-2-Clause-Patent** 协议开源，详见 [LICENSE](LICENSE) 与 [NOTICE](NOTICE)。
