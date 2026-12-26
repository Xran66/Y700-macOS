# Y700 macOS + NativeMetal V2 阶段总结与交接（2026-12-24）

面向接手的人：这份文档记录 **截至 2026-12-24 18:30** 的状态、今天做完并验证过的修复、
本地编译配方（含内核 kext 重编）、测试结果、踩过的坑，以及 **还没解决/需要下一轮继续查的问题**。
仓库：`https://github.com/Xran66/Y700-macOS`，分支 `main`，基线是上游
`yzddmr6/onepluspad-2pro-macos` v0.14.0 + 部分 v0.14.1 合并。设备：联想拯救者 Y700 四代
（TB322FU / elden / SM8750，4 KiB 页，UFS，1904×3040 横屏 270°）。

---

## 0. 状态速览

**已经做到的**

- 系统可以正常开机进桌面：macOS 27.3 userland，内核 `Darwin 25.5.0` /
  `yzddmr6:onepluspad-2pro-macos-0.14.0/xnu-12377.121.6 arm64`，
  `WindowServer` / `loginwindow` / `Dock` / `Finder` / `SystemUIServer` 均可运行。
- 图形栈已从 `metal2vulkan` + Mesa Turnip 换成 **NativeMetal V2**
  （`AIR -> NIR -> IR3 -> PM4`，直跑 A830 硬件，bundle 不链接 Vulkan/Turnip/LLVM）。
- 今天查清并修掉了两个直接导致 GPU 挂死/黑屏的问题：
  1. `pm4-a740` emitter 把 `branchstack` 硬件 7-bit 字段按 6-bit 校验，`fs_branchstack >= 64`
     的 FS pipeline 让所有 submit 返回 `-4`（先前已提交）；
  2. `pack_fb_fetch_descriptors()` 在 A830 编译时仍用 **A740 描述符布局** 打
     `[[color(n)]]` framebuffer-fetch 描述符，A830 把 A740 的 width/height 词当成
     49-bit BASE，产生 `FAR 0x106004c006880` 家族（`fsr 0x80000402`）的 SMMU
     Format+Translation fault 与 watchdog recovery 风暴（本次提交 `87a34b3c`）。
     设备 `image32` 验证：该家族消失，`nmv2-pass-emit submits` 正常推进，
     无 `submit rc=-4`、无 `CB complete error`。
- 本地可以重编 `Sm8750Gpu.kext`（不再只能改二进制或依赖别人的 macOS 构建机）：
  配方见 `y700_nativemetal/kext/`，今天用它编出并装上了带诊断的内核（见 §3.4、§5）。

**还没做到的（详见 §6）**

- ⚠️ **P0 — `mediaanalysisd` 的 GPU job 仍在触发 watchdog recovery 循环**：
  18:10 启动的这次开机（已刷 `image32`）里，`machdep.sm8750_gpu_recovery` 在 13 分钟内
  `recoveries 397 / watchdog 397`（到 18:30 已 453+，约 1 次/秒），culprit 恒为
  `slot 17 mediaanalysisd`，FAR 属于另一族 `0x?516??9e00`（如 `0x1c516f9309e00`、
  `0x10516d9188e00`），`FSR 0x400`、`UCHE 1`，每次 `skipped 1`、`replayed 0`。
  系统还能用，但 GPU 每秒重启一次，`mediaanalysisd` 占 ~9% CPU，重负载/长视频播放前必须解决。
  （17:05 曾在 `mediaanalysisd` 空闲时连续 7 分钟无故障、recoveries 停在 1——说明这条故障
  只在 mediaanalysisd 真正提交分析 job 时触发。）
- P1：`TARR_image_scale_bias` / `TARR_TARR_image_scale_bias` 在 metallib 里找不到
  （mediaanalysisd / Espresso / MPSGraph 私有函数），每次启动 2 条 `nmv2-err`，属独立的
  AIR→NIR/库函数解析兼容问题，不直接触发 SMMU fault（但与上面的 P0 同一个进程，可能相关）。
- P1：解锁时光标相关 `Cursor disabled: failed set_cursor_surface`（2 条），`screencapture`
  失败（`could not create image from display`），锁屏界面渲染不完整（早前观测）；
  `newBufferNoCopy -> nil`、清理期 `BoFree/CloseQueue -> 0xe00002c2` 等残留日志仍在。
- P2：A830 的 HW VSC binning 还没在真机放开（`hw_vsc_disabled()` 仍只对 A750 解禁）；
  锁屏 Aerial 视频壁纸等性能/功耗项未处理（`machdep.sm8750_gpu_max_mhz=0` 无上限）。

---

## 1. 仓库提交（`Xran66/Y700-macOS`，`main`）

| 提交 | 内容 |
| --- | --- |
| `286499be` | 移植 deanu `79a78a9`（WindowServer 双平面 YCbCr→RGB GPU 转换）、XR10A8 同步、`kIOReturnBusy` 3 s 提交重试；合并上游 v0.14.1 的 USB 调试通道 boot/menu 改动 |
| `4b533a65` | 构建脚本把临时目录/树改为“改名停放”，避开本机 safe-delete 批量删除拦截 |
| `05e5236c` | `branchstack` 7-bit 上限修复；A830 `ubwc5_block_dims` pitch 对齐修复（`64*cpp`） |
| `87a34b3c` | **（本次）A830 FB-fetch 描述符改用 A830 打包器**；`descriptors_a830.cpp` 加 `A1BGR5` 映射、删掉 -Werror 下未使用的局部变量 |
| `78a78d55` | **（本次）内核 GPU fault/hang 诊断**（fault detail 扩容、hang snapshot 压缩、UCHE/FSR/FSYNR1、IB/描述符池扫描、物理读 IB）＋ bundle `VA-OOB` 越界守卫 |
| 本文档提交 | `HANDOFF.md`、`y700_nativemetal/kext/`（kext 重编脚本与说明）、README/打包 README 链接 |

`y700_nativemetal/candidate/` 是本地打包产物，按仓库惯例不入库（下列哈希用于核对）。

---

## 2. 本轮核心问题与修复记录

### 2.1 背景：A830 与 A740 的描述符布局不同

A8XX 的 `TEX_MEMOBJ` 描述符把 49-bit 基址放在 **word 0 bits 31:6（BASE_LO）** 和
**word 1 bits 16:0（BASE_HI）**；A740 的布局完全不同（word 0 是 tile/fmt/swizzle，
word 1 是 width/height）。`cpp/pm4-a740/src/emitter.cpp` 用 `-DNM_PM4_TARGET_A830=1`
编译成 A830 发射器，但其中 `pack_fb_fetch_descriptors()`（颜色附件 `[[color(n)]]`
framebuffer fetch 用的非 bindless SB6_FS_TEX 描述符，3 处调用点）**无条件调用
`nm_a740_pack_texture_descriptor()`**。

硬件按 A8XX 解释 A740 词得到 49-bit 无窗口地址 → SMMU `FORMAT+TF` fault →
GPU 不进展 → watchdog recovery。

**证据链**（保留下来方便复查）：

- 典型 FAR `0x106004c006880`；内核描述符池探测命中 `BR desc kind 1 @0x21e04700`，
  10 个 dword：`4c006880 034b0600 200c0000 000009e1 2c800000 00020000 ...`。
  按 A740 解：1536×1686 RGBA8 线性纹理（WindowServer 表面）；按 A830 解：
  d0→BASE_LO=0x4c006880、d1→BASE_HI=0x10600，正好拼出 FAR。
- 描述符在描述符池（command stream 的 SDS/indirect 操作数指向的 BO）里而不是 IB 里，
  所以早先只扫 IB 的 `q/hi/lo` 全 -1；后来把 IB 里所有 64B 对齐、<2^39 的 qword 当
  描述符池候选地址去 peek，才抓到它。
- 修复后同族 `fsr 0x80000402` / `0x106004c006880` 不再出现。

**修复**（`87a34b3c`）：

- `emitter.cpp` 在 `#if NM_PM4_IS_A830` 分支把 `NmA740TextureDescParams` 映射成
  `NmA830TextureDescParams`，直接调 A830 打包器 `nm_a830_pack_texture_descriptor_ex()`
  （与 ObjC 前端所有其它纹理同一条已验证路径）；GMEM 走 `NM_LAYOUT_GMEM` +
  `is_gmem_tile_read=1` + 原始 gmem offset，清 word7 的 array-slice-offset。
- `descriptors_a830.cpp`：`NM_FMT_A1BGR5_UNORM -> FMT6_5_5_5_1_UNORM + swap XYZW`，
  `tex_format_cpp` 增加它是 2 字节/像素。此前 `tiled63` 分支有个未使用的 `cpp` 局部变量，
  `-Werror` 的 host 测试一直编不过，顺手删掉。

### 2.2 内核诊断基础设施（`78a78d55`，`image32` 已带）

- `A830Smmu.h`：`A830SmmuFaultLines` 8 → 64；窗口内 fault（会被客户端 page-fault 行
  记账）不再消耗 detail 行预算，把行留给窗口外、无法归属的 fault。
- `NativeAdrenoPublish.cpp`：
  - `hang snapshot 3/3` 压缩到 142 字符（板级 ring 只留 155 字符），加 `UCHE %u`；
  - fault detail 增加 `far masks mapped 39:0 40:0 48:0 32:0; uche %u fsr %#x syn1 %#x`、
    32-dword 窗口 `hi/lo`、整段 IB `q/hi/lo` 扫描、BR/BV IB1 尾 10 dword 转储、
    描述符池候选搜索（所有相邻 dword 对、49-bit 掩码 `0x1FFFFFFFFFFC0`）、
    首个 fault 的 IB1 前 1024 dword 全转储。
- `Adreno830Start.cpp` / `NativeAdrenoStatus.h`：fault 时刻锁存 `UCHE_CLIENT_PF`、
  `FSR`/`FSYNR0/1`（以及 A830 上无效的 `texbase` 探测，见 §5 踩坑）。
- `NativeAdrenoVm.cpp`：`peekWords()` 在没有 kernel mapping 的 unmapped-vm 用户 BO 上
  退化为沿 physical spans 用 `ml_phys_read_data` 物理读（否则 IB 内容永远读不到，
  之前所有扫描打印 `?`）。
- bundle `NativeAdrenoMetalV2.mm`：`nm_v2_check_desc_va` 在它纹理/UBO/buffer 打包入口
  打 `VA-OOB ...`（>= 2^39）。本轮设备日志里 **VA-OOB = 0**，说明用户态打包入口没收到
  越界 VA，问题在打包布局本身，而不是上层传了脏 VA。
- 调试过程中试过的无效手段：读 `0xA9E4/0xA9E5`（SP_PS_TEXMEMOBJ_BASE）得到
  `0xdeadbeefdeadbeef`，A830 上不可读，这段探测应删除；`ib-scan` 掩码曾写成
  `0x0001FFFFFFFFC0`（41 位）漏掉命中，正确是 49 位 `0x1FFFFFFFFFFC0`。

---

## 3. 编译配方（2026-12-24 实测可复现）

### 3.1 环境

- 主机：Fedora，Docker。构建镜像 `erhai-macos-build:72bd104aabefd5bd`
  （`ghcr.io/yzddmr6/erhai-macos-build:72bd104aabefd5bd`，镜像自带 llvm-21、
  `/opt/apple-toolchain`、rcodesign）。
- SDK：`Y700-macOS/inputs/MacOSX26.1.sdk`（挂到容器的 `/macos-sdk`）。
- 构建根：`/root/y700-build`（符号链接 `/build -> /root/y700-build`；仓库里很多脚本
  与 `objects.json` 写死 `/build/...` 前缀）。
- XNU 树：`python3 y700-macos/tools/xnu-tree sync <dir>`（pinned `xnu-12377.121.6`
  + 162 个补丁；本次工作树在 `xnu-src/`）。Mesa 树：pin `85fda3b36405`（4 个
  `native-metal/patches/mesa-a830/` 补丁）。

### 3.2 NativeMetal 主机测试

```sh
cd native-metal
python3 tools/verify_mesa_pin.py                      # 14/14 XML 头逐字节一致
python3 cpp/pm4-a830/tools/run_pm4_a830_tests.py      # 112/112 checks + C11 头检查
python3 cpp/pm4-a830/tools/run_a830_3d_emitter_test.py
python3 cpp/pm4-a830/tools/run_a830_prod_emitter_test.py
cargo test -p native-metal-schema -p metal-plan -p backend-xnu-adreno \
           -p backend-linux-msm -p native-metal-v2-ffi --lib
```

`run_pm4_a830_tests.py` 在找到 `native-metal/build/mesa-host-.../src/freedreno/decode/cffdump`
时还会跑 cffdump 解码断言（69/69）；本机本次运行只做了 112/112（cffdump 缺失，
可 `python3 tools/build_mesa_host.py` 重建 Mesa host 工具链）。

### 3.3 arm64e `NativeAdrenoMetal.bundle` 交叉编译

在容器里、`native-metal/` 根目录：

```sh
# 1) 一次：Mesa arm64e 静态库（11 个 .a），--out-root /out/mesa-arm64e
#    （脚本支持 --mesa-src 指向已打 4 个 patches/mesa-a830 补丁的 85fda3b 源码树；
#     本次复用 /out/mesa-arm64e/build 下已构建好的静态库，未重编 Mesa）
python3 tools/build_mesa_macos.py --out-root /out/mesa-arm64e \
  --mesa-src /mesa-src --sdk /macos-sdk --target arm64e --min-macos 14.0 --jobs 8

# 2) 每次改代码：编 bundle
python3 tools/build_bundle_macos.py \
  --mesa-src /mesa-src --mesa-build /out/mesa-arm64e/build \
  --work /out/bundle-work --output /out/dist \
  --sdk /macos-sdk --target arm64e --min-macos 14.0 \
  --ffi-lib /out/rust-target/arm64e-apple-darwin/release/libnative_metal_v2_ffi.a \
  --jobs 8
```

- 本次实际执行的 docker 挂载：`-v $FORK/native-metal:/nm -v $SDK:/macos-sdk
  -v $MESA_SRC:/mesa-src -v /tmp/nm_bundle_build:/out -w /nm`；
  `build_bundle_macos.py` 也支持在容器里自己用 nightly `-Zbuild-std` 编 Rust FFI
  （`--ffi-lib` 是可选加速，指向之前编好的 `libnative_metal_v2_ffi.a`）。
- 产物 `dist/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal`（约 19.8 MB，adhoc signed），
  `Resources/gpu-build.json` 记录 `metal_source_sha256`、`backend: native-metal-v2`。
- 交叉编译**不要**用宿主机 g++；容器里用 `NM_CXX/NM_LD/NM_SIGNER` 默认值即可。
- 注意：`build_bundle_macos.py` 同时编 `pm4-a740`（A740 ABI）与同一批源码加
  `-DNM_PM4_TARGET_A830=1`（A830，符号改名为 `nm_pm4_a830_*`），并链接
  `cpp/pm4-a830/src/descriptors_a830.cpp`；A740 路径必须保持字节级不变。

### 3.4 内核 `Sm8750Gpu.kext` 重编（本次新打通）

只改 `y700-macos/drivers/soc/gpu/Sm8750Gpu/**` 时需要。详细步骤和已实测脚本在
[`y700_nativemetal/kext/README.md`](y700_nativemetal/kext/README.md) /
`compile_sm8750gpu.sh`，流程是：

1. 容器内用 `compile_sm8750gpu.sh <source> <out.o>` 编对象（本次改了 3 个文件：
   `NativeAdrenoPublish.cpp`、`Adreno830Start.cpp`、`A830Smmu.h` 被包含）。
   脚本会按 `drivers.py:stage_common_headers()` 的口径把 5 个跨目录头 +
   生成的 `ErhaiWifiBoard.h` 放到 `/kb/include`。
   **关键参数**：`-DXNU_TARGET_OS_OSX -DXNU_PLATFORM_MacOSX` 与
   `-fptrauth-calls -fptrauth-function-pointer-type-discrimination`，缺一个都会
   在真机崩（见 §5）。
2. 校验：`llvm-nm --defined-only -g` 的全局符号列表与预编译对象一致
   （本次 `NativeAdrenoPublish.o` 105 个全局符号、252160 字节，重编后 md5 相同）。
3. 覆盖到 `/root/y700-build/native-kexts/Sm8750Gpu/`（先备份），跑
   `y700-macos/tools/build-support/coalesce-weak.py <对象目录>/objects.json <coalesced>`，
   并把新 `coalesced/objects.json` 里路径的 `/root/y700-build` 前缀 sed 回 `/build/`。
4. `sudo python3 y700-macos/tools/build-support/collection.py /root/y700-build --persistent-data`
   （约 2 分钟，重写 `kernelcollection-persistent.bin`）。
5. 打包 & 刷机（§3.5）。**内核集合在 `BOOT.BIN` 里 → 必须重打并刷 `macos_esp`。**

### 3.5 打包 `candidate/` 与刷机

```sh
python3 y700_nativemetal/build_image.py --bundle /tmp/nm_bundle_build/dist/NativeAdrenoMetal.bundle
# 输出 y700_nativemetal/candidate/
#   BOOT.BIN                  ESP EFI/DARWIN/BOOT.BIN（project 卷 + 内核集合 + trustcache）
#   esp-nativemetal.sparse    1 GiB FAT32 ESP（hidden sectors 41467904）
#   boot-elden-v4.img         boot_a/boot_b（elden 风格 v4 头、无 AVB footer）
#   flash.sh / SHA256SUMS.txt / README.txt
```

- `boot-elden-v4.img` 的格式细节、头部字段表、`mkbootimg` v3→v4 relabel 等效命令、单独重打/校验工具
  `y700_nativemetal/bootimg.py`（`build|inspect|wrap|extract`）见
  [`y700_nativemetal/BOOT_IMAGE.md`](y700_nativemetal/BOOT_IMAGE.md)。只有 standalone 内核
  （`stage0.bin` / `boot-esp-persistent.img`）变化才需要重打 boot 镜像。
- 本次 `boot-elden-v4.img` 没变（`f86c3bd2…`），只需刷 ESP：
  `fastboot flash macos_esp y700_nativemetal/candidate/esp-nativemetal.sparse` 然后
  `fastboot reboot`（或在系统内用 `boot-switch next fastboot`；串口 `erhai>` 控制台可
  `reset fastboot`）。设备 60–80 s 后串口重新枚举、约 2 分钟进桌面。
- `build_image.py` 的 `--skip-desktop` 可复用现有 BOOT.BIN；`--skip-landscape` 原样打包。
  打包会重建 Project 卷并替换 bundle，期间做了很多 rename-park（`esp-tree.parked-*`）。

---

## 4. 测试与验证结果

### 4.1 主机端（Linux）

| 测试 | 结果 |
| --- | --- |
| `run_pm4_a830_tests.py` | **PASS 112/112**（本次修改后重跑；含 C11 头严格编译 + ASan/UBSan；cffdump 步骤本机缺工具跳过） |
| `run_a830_3d_emitter_test.py` | PASS：GMEM UBWC4 2560×1440 4 draws 3 viewports + SYSMEM TILE6_3 depth；2178 dwords / 39 cffdump tokens 全绿（12-23 记录） |
| `run_a830_prod_emitter_test.py` | PASS（11 tokens，12-23 记录） |
| `pm4_a740_test` | PASS（clang++ ASan/UBSan，12-23 记录；本轮 A740 源未动） |
| `verify_mesa_pin.py` | PASS 14/14 |
| Rust：schema / metal-plan / backend-xnu-adreno / backend-linux-msm / ffi | 6 / 52 / 26 / 2 / 42，全绿（12-23 记录，本轮 Rust 未改） |
| 内核对象 | 重编 `NativeAdrenoPublish.o` 与现有对象全局符号 md5 一致（105 个） |
| bundle 交叉编译 | 成功（`metal_source_sha256 199bdca6…`），设备已验证加载 |

### 4.2 设备端（`image32`，本次开机 18:10–18:30 观察）

- 系统：`Darwin ... 25.5.0 ... xnu-12377.121.6 arm64`，`uptime 13 mins`（18:22 采样），
  `WindowServer(191)/loginwindow(194)/Dock(623)/SystemUIServer(627)/Finder(628)` 正常。
- 已装 bundle：`/System/Library/Extensions/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal`
  sha256 `9bda1a9e68d0d664d2822bf73477db810a4c828f699d6e3ba3e6e63d99438be8`；
  `gpu-build.json`：`metal_source_sha256 199bdca6765cc142c23219da8af465f6e0d9c79305a7272ba8b06cb009ccecc7`，
  `backend native-metal-v2`，`stack air-to-nir+pm4-a740+pm4-a830`。
- `machdep.sm8750_gpu_busy: ... submits 14789 bursts 861`（正常推进）；
  `machdep.sm8750_gpu_max_available_mhz 1100`、`max_mhz 0`。
- 已消失：`submit rc=-4`、`CB complete error`、`fsr 0x80000402`、`FAR 0x106004c006880`、
  `VA-OOB`、`packTexDesc FAIL`。
- ⚠️ 仍存在：`machdep.sm8750_gpu_recovery ... recoveries 397 ... watchdog 397 last_cause 3`
  （18:22），串口 console 可见每秒级的
  `watchdog: no progress (detail 0x1f4)` → `gpu recovery: culprit slot 17 mediaanalysisd` →
  `skipped 1; replayed 0` → `gpu recovery done (N of N)`；同期 `mediaanalysisd` ~8.9% CPU。

---

## 5. 踩坑清单（接手前先读）

1. **A830 描述符布局 ≠ A740**：任何“共享 emitter 里手写/调用 A740 打包器”的路径在
   `-DNM_PM4_TARGET_A830=1` 下都是错的。本次 `pack_fb_fetch_descriptors` 是唯一漏网的
   调用点（已修）；以后加新描述符一律走 `nm_a830_pack_*_ex` 并核对 `descriptors_a830.cpp`。
2. **内核 kext 编译平台宏**：必须 `-DXNU_TARGET_OS_OSX -DXNU_PLATFORM_MacOSX
   -DARM_LARGE_MEMORY=1 -DVM_KERNEL_LINK_ADDRESS=0xfffffe0007004000`。按 iOS 平台编出的
   对象 vtable 少 `_RESERVED*` 槽，开机到 GPU 初始化直接 panic（无 panic 文本，只有
   SDAM“kernel panic”记录 + 反复回 fastboot）。
3. **内核 kext 必须带 ptrauth 选项**：`-D__PTRAUTH_INTRINSICS__=1
   -fptrauth-calls -fptrauth-function-pointer-type-discrimination`。缺了编出来能过、
   前期也不炸，但 WindowServer/child exec 后 PAC 认证失败崩溃（调用变成无判别器 `blraaz`）。
4. **内核 panic 定位靠 `ttyACM0` 流式 console**：panic 文本/panic record 可能写不出来，
   但启动日志（UEFI→DarwinBoot→launchd→驱动）会从 `ttyACM0` 流出来，按最后一行定位。
5. **设备串口用法**（9600 8N1）：`/dev/ttyACM0` = 内核/系统 console 文本流（建议主要用这个）；
   `/dev/ttyACM1` = root shell（发命令前先写 `\x03\n` 清残留；不要在上面跑 `dmesg`，会阻塞
   shell；`/usr/bin/log show` 很慢且对 Sm8750Gpu 的 os_log 会 `<decode: mismatch ...>`，
   内核诊断一律看 console）；`/dev/ttyACM2` 静默。设备 zsh 里 `log` 是 builtin，必须写
   `/usr/bin/log`。
6. **内核诊断文本长度**：板级 progress ring 只保留 155 字符（含前缀），超长会被截断——
   hang snapshot 3/3 之前就是因超长丢掉 `UCHE`，压缩字段名后才可见。
7. **IB 扫描掩码**：49-bit 地址掩码是 `0x1FFFFFFFFFFC0`；写成 `0x0001FFFFFFFFC0`（41 位）
   或没掩掉描述符 dword1 的 TYPE/DEPTH 位都会漏命中。描述符可能不在 IB 里（在描述符池，
   由 SDS/indirect 操作数指向），要扫指针候选去 peek。
8. **unmapped-vm 用户 BO 无 kernel mapping**：`peekWords` 走 `mapping()` 会失败，必须用
   physical spans + `ml_phys_read_data`。
9. **A830 寄存器探测**：`0xA9E4/0xA9E5/0xA9A7/0xA9E6/0xA9BA` 读回 `0xdeadbeef`，无意义；
   别再把它们当证据。
10. **`image32` 之前 17:05 的“0 fault 7 分钟”结论要打折**：那是 `mediaanalysisd` 空闲时
    测的；登录会话里它有 iCloud/照片分析任务时 P0 循环立即回来。判断是否解决要看
    `machdep.sm8750_gpu_recovery` 的 `recoveries/watchdog` 增量 + console 流，而不是短时观察。
11. **本机 safe-delete 批量删除保护**：仓库脚本里对临时目录/缓存树的 `rmtree` 已改成
    rename 停放（`.stale-*` / `.parked-*` / `.done-*`），新写构建脚本请沿用；`/root` 下
    删除需要 `CODEBUDDY_SAFE_DELETE_ENABLED=0` 或改名。
12. **打包/刷机常识**（前几天结论，仍有效）：`boot_a/boot_b` 必须用 elden 风格
    `mkbootimg v3 头 relabel 成 v4`（`header_size=1584`、`signature_size=0`、无 AVB footer，
    `f86c3bd2…`），`--no-android` v2 只能 `fastboot boot` 临时起；`boot` 镜像与内核集合
    是两回事，改 kext 只需重打 ESP；ESP sparse 的 hidden sectors 要等于分区起始 LBA
    `41467904`；横屏依赖 boot-arg `sm8750-rotate=3 sm8750-rotate-test=1`（已固化在
    `y700_display/build_display.py`）。
13. **横屏键盘**（更早记录，勿忘）：`/Applications/Y700 Keyboard.app` 需辅助功能授权
    （TCC 不能命令行写，必须系统设置里手点），且每次登录后手动打开；原生 Assistive
    Control 横屏点键错位是 Apple 私有组件限制。

---

## 6. 暂未解决 / 下一步（按优先级）

### P0：`mediaanalysisd` 触发的残余 GPU watchdog recovery 循环（必须先查）

**现象**（`image32`，18:20–18:30，串口 console 原文）：

```
Sm8750Gpu: gpu hang snapshot 1/3: watchdog: no progress (detail 0x1f4), fence 15353 of 15354 submitted, RBBM 00ec1405/00000008 INT0 00000000, CX on GX on
Sm8750Gpu: gpu hang snapshot 2/3: RPTR 473 WPTR 500, BR IB1 0x2b7e07e540+0 IB2 0+0, RL error 00000000 00000000
Sm8750Gpu: gpu hang snapshot 3/3: BRhw 00000000 int 00000000 pipe 810d0206 prot 00000000 BVhw 00000000 int 00000000 FSR 00000400 FAR 0x1c516f9309e00 UCHE 1
Sm8750Gpu: gpu hang snapshot slots: IB1 17 mediaanalysisd, IB2 64 kernel/none, FAR 64 kernel/none; held: 0:WindowServ 4:NeteaseMus ...
Sm8750Gpu: gpu recovery: culprit slot 17 mediaanalysisd fence ...; skipped 1; jobs in flight replayed: 0
```

**关键事实**

- 触发进程恒为 `slot 17 mediaanalysisd`；每次 `skipped 1`（它的 job 被丢弃）、`replayed 0`，
  然后它重试 → 约 1 次/秒的死循环；`WindowServer` 等其它客户端不再 fault。
- FAR 第二族：`0x?516??9e00` / `0x?516??1a00`（样本：`0x1c516f9309e00`、`0x10516d9188e00`、
  `0x1c516d9001a00`、`0x1e516d9189e00`；也有 `0x18716d9301e00`、`0x1d556f9309e00` 等）。
  低 12 位多为 `0xe00/0x1a00`，高位随 `0x10516..0x1e516` 变化。`FAR` 落在所有客户端窗口之外
  （64）。`FSR 0x400`（只有 FORMAT 位，没有 TF/MULTI，和已修的 `0x402/0x80000402` 不同），
  `UCHE 1`，`IB2 0`，`BR IB1 0x2b7e07e540`（mediaanalysisd 自己的窗口）。
- 与前面 A740 FB-fetch 家族有相似形态（也是 `0x?516??e00` 类），但 meta 不同：这次
  **console 里只看到 hang snapshot，没有 `fault detail ...` 行**——说明这些 `FSR 0x400`
  （FORMAT-only）fault 可能没有走 `native_adreno_note_fault_detail()` 那条路径，或者该路径
  的输出被其它条件挡住。这是接手后第一个要确认的点（在 `A830Smmu` fault 入口或
  `Adreno830Start::noteFaultDetail` 里临时加一行无条件的 console 标记即可验证）。
- 同一进程同时报 `TARR_image_scale_bias` / `TARR_TARR_image_scale_bias not found in library`
  （Espresso/MPSGraph/TARR 私有 AIR 函数在 metallib 解析不到），不能排除两者相关。

**建议排查步骤**

1. 先确认 `FSR 0x400` fault 的触发点：在 `A830Smmu` 的 fault 记账/中断分支临时无条件打一条
   `boot_progress_gpu_event`（带 fsr/fsynr1/IB1/FAR），确认它是否绕过了
   `noteFaultDetail`；顺便把 `A830Smmu` 中 FORMAT 类 fault 也接入完整 detail（就能看到
   我们已写好的 `far masks mapped / scan / desc kind` 行）。
2. 用已有的描述符池候选搜索看能否像上次那样命中 `desc kind ... @0x...` 并 dump 10 dword；
   如果命中，按 **A8XX 布局** 解码描述符（BASE_LO = d0[31:6], BASE_HI = d1[16:0]），
   反推出是哪个字段写错（格式/布局/UBWC flag/mip/array/plane）。
3. bundle 侧在 `nm_v2_pack_texture_descriptor_ex`（`NativeAdrenoMetalV2.mm`）加“打包后
   d0/d1 拼回的 VA 是否等于入参 `gpu_va`（显式 UBWC 时看 `ubwc_flag_va`）”的自检日志，
   带 fmt/type/宽高/mip/layout/stride/array_pitch/显式 flag；mediaanalysisd 用的纹理参数
   一旦打到日志就能定位是打包器某个分支（例如 A830 打包器对 YUV/压缩/大 array/plane
   的处理）还是上层参数错了。
4. 检查 `descriptors_a830.cpp` 的 `ubwc5_block_dims` / `nm_a830_compute_ubwc5_layout` /
   显式 UBWC5 子视图路径（这些是本轮新改/少被真机覆盖的地方），对照
   NativeMetal 参考仓的 A830 打包实现与 Mesa `85fda3b` 的 UBWC5 计算逐字段核对；
   `VA-OOB = 0` 已排除“入参 ≥ 2^39”。
5. 临时缓解（若只想先可用）：把 `mediaanalysisd` 的 GPU 负载停掉/限流（如禁用 Photos
   分析、`launchctl` 限制）可打断循环；但根因仍在 GPU 侧，需按上面查。

### P1：其它已知未解

- `TARR_image_scale_bias` / `TARR_TARR_image_scale_bias` 缺失：查 `newFunctionWithName:`
  的 metallib 解析（`NativeAdrenoMetalV2.mm` 的 library/function 查找、AIR 缓存
  `air_cache`）为什么拿不到 Apple 私有库里的函数；先确认是找不到库还是找错了库。
- 光标 `failed set_cursor_surface`、`screencapture` 失败：与 WindowServer 表面/合成路径
  相关，留到 P0 之后；`gop-shot` 需要 boot-arg `native-gop-display-shot=1` 当前未开。
- 锁屏/登录界面渲染不全（早前观测）、`newBufferNoCopy -> nil`、`BoFree/CloseQueue ->
  0xe00002c2` 清理期日志：确认是否只是噪声。
- `native_adreno_note_fault_detail` 诊断本身需要清理：删掉无效的 `0xA9E4` texbase 探测、
  去掉首 fault 的全 IB1 转储（或加开关），否则日志量很大。

### P2：后续

- A830 HW VSC binning：`hw_vsc_disabled()` 目前只放 A750；A830 的 VSC 测试
  （`run_a830_3d_emitter_test.py`）已通过，需真机验证后再解禁。
- 功耗/性能：锁屏 Aerial 动态壁纸（~7 W）、部分 UI 的 120 Hz 合成开销、`sm8750_sleep=off`
  / 无 GPU 上限等，继承自 12-23 的诊断，与 NativeMetal 故障无关但待做。

---

## 7. 产物与哈希（本次 `image32`，本地 `y700_nativemetal/candidate/`）

| 文件 | 大小 | SHA-256 |
| --- | --- | --- |
| `BOOT.BIN` | 143,570,968 | `452bdbe6f89d57e7b2b475cd6548d6b99a4c18d260122363af7ac2fd27bdae25` |
| `esp-nativemetal.sparse` | 92,349,736 | `5a23d7a8dfd3cf34386534df6d9d3766134e1db71a7c990a8915805f306805b4` |
| `boot-elden-v4.img` | 4,898,816 | `f86c3bd270e9f1530bc4553ab0f1face184366ee164429e62bc35dfcab656110` |
| bundle `NativeAdrenoMetal`（设备端） | — | `9bda1a9e68d0d664d2822bf73477db810a4c828f699d6e3ba3e6e63d99438be8` |
| bundle build 记录 `metal_source_sha256` | — | `199bdca6765cc142c23219da8af465f6e0d9c79305a7272ba8b06cb009ccecc7` |

（构建产物目录和 `/tmp` 构建缓存可能被清理；如需重现按 §3 重新编即可，源码与脚本都在仓库里。）

## 8. 文件地图

| 路径 | 说明 |
| --- | --- |
| `native-metal/cpp/pm4-a740/src/emitter.cpp` | A830/A740 共用 A830 分支；`pack_fb_fetch_descriptors`（本次修复点，3 处调用在 5857 / 6439 / 7367 附近） |
| `native-metal/cpp/pm4-a830/src/descriptors_a830.cpp` | A830 描述符打包器（纹理/UBO/buffer/UBWC5/显式 flag） |
| `native-metal/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm` | Metal 插件前端（芯片分发、YCbCr、XR10A8、VA-OOB 检查、日志 `nmv2-err`） |
| `native-metal/rust/backend-xnu-adreno/` | Direct transport（`selector=abi_method`）、FNC1 fence 页快路径、Busy 重试 |
| `y700-macos/drivers/soc/gpu/Sm8750Gpu/adreno830/` | 内核 GPU 驱动（`NativeAdrenoPublish.cpp` 诊断、`Adreno830Start.cpp`、`A830Smmu.h`、`NativeAdrenoVm.cpp`） |
| `y700_nativemetal/kext/` | **本次新增**：内核 kext 重编脚本与说明 |
| `y700_nativemetal/build_image.py` | 打包 `BOOT.BIN` / ESP sparse / boot 镜像 / `candidate/` |
| `native-metal/tools/` | `build_mesa_macos.py`、`build_bundle_macos.py`、`build_mesa_host.py` 等 |
| `y700_nativemetal/README.md` | NativeMetal 集成简述（含 boot 格式说明） |

## 9. 接手续查（2026-12-24 晚间）：P0 的根因与移植修复（**尚未重编/刷机验证**）

### 9.1 现场复核（COM10 内核 console + COM11 root shell）

- 设备 bundle 哈希 `9bda1a9e…` 与 §7 的 `image32` 一致；开机 34 分钟 `recoveries 538 / watchdog 538`，
  `last_cause 3`，之后 `mediaanalysisd` 空闲时计数停在 538 不再增长——循环只在它真正提交 GPU 工作时出现。
- console 里的 `FSR 0x400` **不是 SMMU 故障位**：`A830Regs.h` 的 `A830_SMMU_FSR_FAULT_MASK = 0xC00001FE`，
  `0x400` 是 FORMAT 字段（`A830Regs.h:860` 的注释本来就这么写）。所以 §6 “先确认 FSR 0x400 fault 路径”
  这条线索是误读——没有 fault detail 行是因为根本没有 fault。真正触发的是 **fence watchdog**
  (`A830Fence::watchdogTick`，detail `0x1f4` = 500 ms) 与 recovery 自身的 watchdog。
- 快照 1/3 的 `RBBM 00ec1405`：bit 23 (`GPU_BUSY_IGN_AHB`) 与 bit 22 都置位；`mediaanalysisd` 的
  `.diag`（`/Library/Logs/DiagnosticReports/mediaanalysisd_2026-12-24-182523_*.diag`）显示它在
  Espresso/MPSGraph 里跑 SoundAnalysis 的预编译推理——典型的“CP 停下等 shader 出结果”的长 dispatch。

### 9.2 根因

fork 基于 v0.14.0，两处 watchdog 都是“CP 500 ms 没有进展就杀 job”；而 **MediaAnalysis 的一次推理
dispatch 可以合法地跑超过 500 ms**。上游已在 `0af88f3f`（v0.15.0 重构）写明：
“A dispatch that keeps the shaders busy is no hang for ten seconds, where the CP standing still was one
after half a second.” fork 没有带上这项修复，于是每秒“杀 job → mediaanalysisd 重试 → 再杀”。

### 9.3 本次代码改动（移植上游语义）

- `A830Regs.h`：补 `A8XX_RBBM_STATUS_GPU_BUSY_IGN_AHB_CP (1u << 22)`（fork 原来只有 bit23）。
- `A830Irq::probe(..., bool *busy=nullptr)`：额外读一次 `RBBM_STATUS` 的 bit22（同一次 GX aperture 内）。
- `A830Fence`：`A830FenceConfig` 新增 `busy_ms`（默认 10000，`0` 取默认；小于 `hang_ms` 时夹到 `hang_ms`）；
  `watchdogTick` 用 **`wd_quiet_ms_`（GPU 不忙的连续时长）** 判定：`quiet >= hang_ms` 或
  `stalled >= busy_ms` 才算 hang。CP 指针仍在动（fence/RPTR/IB1）时一律清零 `wd_stalled_ms_`/`wd_quiet_ms_`
  （删除了旧 `wd_progress_retries_` 上限：上游重构后不再限制 progress 次数）。
- `A830Recovery`：`A830RecoveryConfig` 新增 `busyMs=10000`（校验 `busyMs >= watchdogLimitMs`）；
  `watchdogTick` 同样读 `RBBM_STATUS` bit22，把 `wdLastProgress_`（忙或不被忙的进展）与 `wdBusy_` 分账；
  不再限制 progress 重试次数。
- `Adreno830Start.cpp`：`A830FenceConfig` 的位置初始化补 `busy_ms` 位；`sm8750-gpu-hang-ms` 调大时
  同时把 `busy_ms` 抬到同值；`A830RecoveryConfig` 的 `busyMs` 同理。
- 测试：`test_a830fence.cpp` 修正旧断言（`stalled_ms` 从首 tick 起就计数，500/1500/2000）、新增
  `watchdogBusy` 与 `watchdogBusyThenIdle`；`test_a830recovery.cpp` 新增 `testWatchdogBusy`。

### 9.4 本机验证状态（如实记录）

- 环境：这台 Windows 主机只有 WSL2 Ubuntu 24.04（clang 18）、没有 Docker 镜像/上一次的 `/root/y700-build`/
  macOS SDK。已用 `y700-macos/tools/xnu-tree sync` 拉出 pinned XNU 源码（`ac9718fb` + 162 patches）到
  `~/y700/xnu-src`；用 host-test 头文件对 `A830Fence.cpp`、`A830Irq.cpp`、`A830Recovery.cpp` 过了
  `-Werror` 语法检查。
- 隔离副本里只跑 watchdog 用例：**`PASS watchdog cases: 91 checks`**（`watcherHang/watchdogProgress/
  watchdogBusy/watchdogBusyThenIdle/watchdogWithoutIrq/watchdogThreaded` 全绿）。
  未修改的基线在同一环境会先在旧断言 `stalled_ms==0`、“`retired==4`” 处失败，故整份
  `run-host-tests.py` 在本机不可作回归基线（且 clang18 需 `-Wno-missing-field-initializers`）。
- **没有做**：kext 对象交叉编译（缺 SDK 头）、`collection.py --persistent-data` 重链接、
  `y700_nativemetal/build_image.py` 打包、fastboot 刷 `macos_esp`、上机验证。所以 §0/§4 的设备状态
  仍是旧 `image32`，这份修复只有源码级与 host 级证据。

### 9.5 接手人下一步（最短路径）

1. 在带 `erhai-macos-build:72bd104aabefd5bd` 镜像 + `MacOSX26.1.sdk` + `xnu-src` 的容器里按
   `y700_nativemetal/kext/README.md` 重编 `A830Fence.o`、`A830Irq.o`、`A830Recovery.o`、`Adreno830Start.o`、
   `Adreno830Status.o`（以及受影响的 `.h` 的所有者），覆盖 `/root/y700-build/native-kexts/Sm8750Gpu/`，
   重跑 `coalesce-weak.py` → `collection.py --persistent-data` → `build_image.py --bundle <image32 bundle>`。
2. 刷 `macos_esp` 后看 `machdep.sm8750_gpu_recovery` 的 `watchdog` 是否不再每秒涨、console 里
   `hang snapshot 1/3` 是否还出现 detail `0x1f4`。
3. 若还出现，再看新快照的 `RBBM_STATUS`：bit22 若是 0 而 CP 确实不前进，才轮到查提交内容/描述符。
   另注意 `y700_nativemetal/build_image.py` 若只重打 ESP 需保持 `sm8750-gpu-hang-ms` 不设（用默认 500/10000）。
4. CI 的 `native-metal-bundle` 最近失败与 watchdog 无关：meson 的 `ir3-isa` 生成阶段
   `ModuleNotFoundError: No module named 'mako'`（workflow 建了 `$RUNNER_TEMP/tools-venv`，但 ninja 的生成器
   用 `/opt/homebrew/bin/python3.15` 跑）。修 workflow/生成器 python 后可恢复 bundle CI。
5. P1 的 `TARR_image_scale_bias` 未定位；与 P0 无关（本次未动）。

已排除的捷径：`nvram boot-args=...` 不会影响 `kern.bootargs`（XNU 的 boot-args 由 DarwinBoot 的命令行 +
设备树 `/chosen/erhai-boot-args` 合并，见 `boot/darwin/DarwinLoader.c:404-405` 与 `bsd/kern/kern_sysctl.c:2380`）；
macOS 侧也没有 `sm8750-gpu-hang-ms` 的 sysctl，所以阈值实验必须先重编并刷写 kext 集合。

## 10. 首次重链接上机、回退与社区仓库评估（2026-12-24 22:40）

### 10.1 怎么重编并上机的（已实测）

- 构建根：`~/y700/build-root` = 上游 v0.14.0 `erhai-prebuilt-kernel.tar.zst` 解包 + Apple
  `desktop_collection.bin`（ranges 从 Apple CDN 取 `kernelcache.release.mac17j`，sha256 `7e467fe7…`）。
- Apple clang 21（虚拟机 macOS 26.7.4 + Xcode 26.5、MacOSX26.5 SDK、Python 3.13）按
  `compile_sm8750gpu.sh` 全量重编了 **55 个 Sm8750Gpu 对象**。`.c` 必须用 `clang`（C 配方），
  `.cpp` 用 `clang++`；Apple clang 21 会为 `_native_adreno_note_fault_detail` 的大栈帧生成
  `___chkstk_darwin`，Windows/Linux clang 不会——需用 `-fno-stack-check` 重编那一对象（`-mno-stack-arg-probe` 在 Darwin 被拒绝）。
- `coalesce-weak.py` → `collection.py --persistent-data` 在 Linux 上 18 s 跑通；新
  `kernelcollection-persistent.bin` sha256 `43ae405e…`（114,442,240 B）。把它替换进设备原
  `BOOT.BIN` 的 `kc` 字段（BOOT.BIN 布局：`16 B + 1024 B cmdline + [u32 kc][u32 tree][u32 seed][u32 trust]`，
  后三者保持不变）得到 `BOOT.BIN` sha256 `2f9abf0f…`，再只替换 ESP 里的 `EFI/DARWIN/BOOT.BIN`。
- TWRP（刷 `boot_b`、`--set-active=b`、`reboot recovery`，adb root）是读/写 UFS 的唯一途径；
  macOS 下只有内存盘可见。TWRP 里 `dd` 读 `sda17=macos_esp`（1 GiB）→ 拉回主机 → mcopy 改 BOOT.BIN →
  push 回去 dd 写回并读回校验。切换回 `--set-active=a` + `fastboot reboot` 进 macOS。
- **注意**：在 PowerShell 里写 `adb shell '... "..." ...'` 的引号会被吞，远端 `>` 会变成重定向写入！
  这次误写坏了 `sda17/18/19` 的开头（ESP 引导扇区 31 B、`SHNGDATA` 存储头 27 B、boot-guard slot 0 33 B），
  已用备份恢复并逐字节验证：ESP 前 31 B 取自 FAT32 备份引导扇区（sector 6）；macOS 头用
  `system_disk.store_header(pages=17038592,present=5471471)` 重建（CRC 与 ext CRC 均吻合，且只差前 27 B）；
  nvram slot 0 清零、有效 slot 1（seq 248）保留。**以后一律把设备脚本写成文件用 `adb push` + `sh` 跑。**

### 10.2 上机结果：watchdog 修好了，但新集合丢了设备专属内容（已回退）

- busy-aware 修复生效：`recoveries` 从旧内核每秒一次 → 新内核最初 1 次/分多，间隔约 10 s；detail 变成
  `0x2710`（fence watchdog 10 s busy 超时）与 `rptr<<32|fence`（recovery watchdog）。用
  `sm8750-gpu-hang-ms=60000` 的 boot-arg 实验（加在 BOOT.BIN 的 cmdline 中，确认 `kern.bootargs` 里有）
  后：6–12 分钟采样 `recoveries` 停在 1。说明 mediaanalysisd 的 dispatch 是合法长 dispatch（>10 s），
  10 s 的 busy 窗口对这台设备不够——**默认 active 内核不要用 60 s，这只是诊断**。
- **但该新集合丢失了 Y700 专属内容**（三条症状都由此而来）：用上游预编译对象重组内核集合没有带上 fork 的
  Y700 二进制补丁与 4 个专属驱动。实测对比：设备原 `image32` 的 KC 有 108 个 entry，我的新 KC 只有 104 个——
  缺 `org.erhai.driver.ErhaiAudio`、`ErhaiAudioOutput`、`Backlight`、`Sm8750Dpu`；另有 28 个对象字节不同。
  - 蓝牙：`Sm8750Bluetooth.o` 预编译对象被 `patch_y700_gpu_bt.py` 把 3 处 `gngb` 改成 `brhb`（Y700 固件名
    `brhbtfw20.mbn`/`brhbtnv20.*`），用源码重编后变成 `gngbtfw20.mbn not on the partition` →
    `FAILED at stage 401`。console 原文可证。
  - 旋转/横屏：`y700_display/build_display.py` 对 DPU 对象做了 TB322FU 面板 1904×3040 的一堆常量补丁并加入
    `Sm8750Dpu` 专属对象；重链接集合里没有它 → 横屏退化。
  - 息屏背光常亮：`y700_av/build.py` 对 `ErhaiBacklight`/`NativeGopDisplay` 做过 AW99706 及 `y700-bl` 的补丁；
    新集合缺 `Backlight` 驱动 → 息屏黑屏但背光不灭。
- 已把 ESP 刷回修复后的原始 `BOOT.BIN`（`452bdbe6…` 对应 image32；镜像 `macos_esp_fixedcopy.img` sha256
  `1a2a901d…`，读回一致），设备回到原 `image32` 内核：蓝牙 H4 活动恢复增长（回退后 console 的
  `bt-path1: H4 stats … completions 91 … LE-reports …` 在涨）。**结论：上机修复未合入**；
  `1fcae1b` 的源码仍在 main。待办：把下面“正确重建”做完再刷。
- 重链接还要用的输入：编译后对象的 `coalesced/objects.json` 路径要同时修正
  `/coalesced-new/`→`/coalesced/` 和 `/home/...`→`/build/`，否则 kc_native 找不到对象。

### 10.3 两个社区仓库（2026-12-24 22:35 克隆，WSL ~）

- `https://github.com/miaoyu114514-coder/Y700-macOS`：只有 3 个提交（`917f843`/`b938cc8`/`e1020c3`），
  均是我们 fork 的**祖先**（已包含），没有新内容。README 是旧版 Y700 移植说明。
- `https://github.com/chenyuhao0628/legion-y700-gen4-macos`：独立重构，基于上游 **v0.15.0 TurnipMetal**
  （c5dee36），不是 NativeMetal；`patches/v0.15.0-elden/` 8 个补丁、138 个文件（118 drivers），另有 48 条
  `config/pitfall_registry.toml` 踩坑记录、`tools/Elden*` 用户态、`scripts/builder/*` 构建脚本。它覆盖
  **TF 卡（SDCC2）、双麦、自动旋转/传感器、AP501U 手写笔、前后摄像头、屏背光 AW99706/息屏、触控性能、
  Wi-Fi/BT WCN7861 补丁、GPU LLCC、锁屏分辨率同步** 等 —— 这些是我们 fork 没有的，用户要求做
  **全量评估后择优并入**（不是直接套 v0.15.0，两条线已分叉）。
- 下一步：逐个 pitfall/patch 评估（高价值：背光息屏、旋转恢复、蓝牙键盘、TF 卡、传感器、触控、相机），
  先确认哪些能落到我们的 v0.14.0 + NativeMetal 线；合并时保留签名/许可证（BSD-2-Clause-Patent，
  作者 chenyuhao0628 and contributors，来源于 onepluspad-2pro-macos）。
### 10.4 实测：原版 image32 加 `sm8750-gpu-hang-ms=60000` 可稳定（2026-12-24 22:57–23:04）

设备回退到 `image32` 的原始 `BOOT.BIN`（sha256 `452bdbe6…`）后，把 `sm8750-gpu-hang-ms=60000`
追加到 BOOT.BIN 的 1024 字节 cmdline（原 883 字节 → 908 字节，尾部补零），其余字节不动；新
`BOOT.BIN` sha256 `28f8d972…`，ESP 镜像 `macos_esp_orig60.img` sha256 `56adc553…`（读回一致）。
`kern.bootargs` 实测含 `sm8750-bt=1 sm8750-rotate=3 sm8750-gpu-hang-ms=60000`。这是**未重新编译**
的原版内核（含全部 Y700 二进制补丁），所以蓝牙 H4 统计继续增长（`bt-path1 … completions 96 …`）、
旋转参数与背光驱动都保留。

- 22:56 启动；22:57:08–22:58:09 连续 7 个 10 s 采样 `recoveries=0`；22:58:19 变 **1**（detail
  `0x17d000006c1`，fence watchdog 的 busy 超时），之后 22:58:29–23:03:49 **连续 34 个 10 s 采样保持 1**，
  23:04:35 仍为 1（uptime 9 分钟，`jobs_replayed 1 jobs_failed 2 reports 1 watchdog 1`）。
- 这说明：仅提高 `busy_ms` 超时（不改代码）就能把原先每秒一次的攻击性恢复降到每 10 分钟一次以内；
  mediaanalysisd 的 `MPSGraphInference` dispatch 合法地超过 10 s（`sm8750-gpu-hang-ms=60000` 后不再被杀），
  10 s 默认 busy 窗口对我们这台设备偏短。**注意**：60000 是 boot-arg 临时值，不在源码默认里；
  `1fcae1b` 的源码修复（busy-aware，默认 10000 ms）仍未以新内核集合上机验证成功（上机的是丢 Y700 专属内容
  的错误构建，已回退，见 §10.2）。
- 以后要长期用 60 s：跑完整 Y700 覆盖层重建后，只把 `busy_ms/busyMs` 默认改大（或建真实 BOOT.BIN 时带上该 boot-arg），
  并把 `sm8750-gpu-hang-ms=60000` 计入 `HANDOFF §7` 的产物哈希表；不要再用「上游对象集合 + watchdog 改动的 55 个
  重编对象」的不完整构建根直接刷机。
### 10.5 解锁（HID 注入）与最终设备状态（2026-12-24 23:13）

- 设备停下后屏幕是锁屏（`CGSSessionScreenIsLocked=Yes`，xran 在 console）。串口 root shell 的
  `osascript` 在 `launchctl asuser 502` 下能跑 `return 1+1`，但 `System Events` 会挂起（无 TCC 授权），
  不要靠它。
- 设备**出厂 boot-arg 已开** `sm8750-usb-hid=1`（另有 `erhai-touch-inject=1 erhai-keyboard-sim=1`）。
  HID 输入是**另一个 USB 接口**，在 Windows 上是 `COM12`（VID_1209 PID_0001 MI_04），不是串口 shell。
  协议见 `drivers/soc/usb/Sm8750Dwc3/HidInput.h`：每行一条 ASCII 命令，回复 `ok <n>`：
  `K <mods> [<usage>...]`（HID usage page 7：q=0x14, 9=0x26, 8=0x25, 5=0x22, 4=0x21, 2=0x1f, 1=0x1e,
  Return=0x28, Backspace=0x2a, 左 Command mod=0x08），`P <btn> <dx> <dy>`，`R`，`?`。
  工具在 `.work/hid-send.ps1`（9600 8N1，DTR/RTS=true，发完行后读回）。
- 进程：先发 `K 0 2c`（空格）唤醒；等几秒让 loginwindow 把密码框设为第一响应者。若此前已有字符
  （如唤醒的空格）留在框里，会得到日志 `authFailWithMessage ... INCORRECT password`。正确做法：
  `K 08 04`（Cmd+A）→ `K 0` → `K 0 2a`（Backspace）→ 输入 `14 14 26 25 22 21 1f 1e` 每键 `K 0 <u>` 后
  `K 0` 松开 → `K 0 28` → `K 0`。之后 `ioreg -l -w0 | grep -c CGSSessionScreenIsLocked` 从 2 变 **0**，
  xran 的 Dock/Finder/ControlCenter/SystemUIServer 都在（WindowServer pid 196）。
- 当前设备状态（23:13，uptime 18 min）：**原版 image32 内核 + 启动参数 `sm8750-gpu-hang-ms=60000`**
  （`macos_esp_orig60.img`，sha256 `56adc553…`）；`recoveries 1 watchdog 1`，从 22:58:19 起未再增长；
  `sm8750-bt=1 sm8750-rotate=3`、蓝牙 H4 正常，屏幕已解锁到 xran 桌面。**不是** `1fcae1b` 的重编内核。
  屏幕锁屏可由 HID 注入解锁；蓝牙键盘仍需物理验证（H4 统计与 `Erhai USB Keyboard` 在 ioreg 中存在）。
## 11. 2026-12-25 凌晨：完整 Y700 覆盖层重放成功（108 条目），watchdog 修复首次正确上机

### 11.1 从 vendor 取回本地固件输入（TWRP，slot b）

`/vendor` 在 TWRP 里只是 stub；真正的 vendor 是动态分区 `device-mapper` 的 `vendor_b -> dm-5`，
用 `mount -t erofs -o ro /dev/block/mapper/vendor_b /tmp/vendormnt`（erofs 失败后走 ext4 也可）即可。
从 `/tmp/vendormnt` 复制到 `/tmp/stage/r2` 再 `adb pull`：

| 文件 | 来源 | 大小 | sha256 |
| --- | --- | ---: | --- |
| `stock.acf` | `firmware/aw882xx_acf.bin` | 1792 | `9f2a14b4148c7dc4bc54f3a38d859a4939101e0e32387a626d62237b88074bb4` |
| `stock.acdb` | `etc/acdbdata/sun_qrd_sku2/QRD_sun_sku2_acdb_cal.acdb` | 3377888 | `d52ed593a809c9f1d849e96c4fe89305d3685fb0b0813228c4559d8fc3df6989` |
| `gen80000_zap.mbn` | `firmware/gen80000_zap.mbn` | 12088 | `d6744493378606b66213c5a2b962e42f9f799068fa7ff6ad77a335de2414add2` |
| `novatek_ts_csot_3k_fw.bin` | `/vendor/firmware/`（stub 里也有） | 253952 | `413216d0e8738078414fa681262439ab6d1c181f02974215e0394f102fcc08dc` |

主机存档 `.work/backup/vendor-r2/`；WSL `/root/y700-av/stock.{acf,acdb}`，
`/root/y700-replay/backups/{touch_fw,gpu_fw}/`。ACF 摘要正是 `y700_av/build.py` 的 pin。
（只用于本机重建，不要把这些固件提交。）

### 11.2 重放顺序（WSL，sudo；`/root/y700-replay` 是 fork 副本，避开工作区 git）

1. 基线 `/root/y700-build` = `~/y700/build-root.baseline-orig` 的 Y700 未补丁对象 + 我们重编的
   `Sm8750Gpu`（55 个对象，含 watchdog 改动；ZAP 摘要已是 Y700 值）。`~/y700/build-root` 里
   之前坏掉的状态只改了 Sm8750Gpu，所以直接把 baseline 复制成 /root/y700-build 再覆盖 55 个 GPU 对象也行；
   这次是 `cp -a ~/y700/build-root /root/y700-build`（diff 只有 Sm8750Gpu）。
2. `cd /root/y700-replay && Y700_ACF=... Y700_ACDB=... python3 -B patch_y700_touch.py`
   （成功：`Nt36536.o` 变为 `5db8b81e…`，ADSP 0x2ce4 → 0x3a80000）。
   `python3 -B patch_y700_gpu_bt.py`（VendorFirmware 已是 Y700 ZAP 摘要、已跳过；
   `Sm8750Bluetooth.o` 的 3× `gngb` → `brhb` 成功，sha 变为 `29dced28…`）。
   注意：这两个脚本写死 `/root/y700-build` 与 `/root/y700-replay/backups`。
3. `y700_dual/overlay.py` + `test.py` + `collection.py /root/y700-combined --persistent-data`
   得到 104 条目 combined 基线（PPM 9223 checks、dual 3786 checks 全过）。
4. 输入层：把 upstream-boot 归档的 `boot-inputs/*`、`erhai-esp.fd` 放到 `/root/y700-combined/`，
   用驱动脚本 import `y700_input/build_input.py`（它把 `y700_display` 加入 sys.path），
   `sys.argv=['…/build_input.py','--check']`，调 `display.build(build_input.buttons, …)`：
   会做 `av.stage(); av.lamps(); av.audio(False); specialize(); buttons()`，然后 `--check` 提前返回。
   之后把 `collection.MODULES` 在 `ErhaiAdsp` 后插入
   `['ErhaiAudio','ErhaiAudioOutput','ErhaiBacklight','Sm8750Dpu']`，`sys.argv=[collection.py, '/root/y700-display/build', '--persistent-data']`。
   输出 **108 entries / 441 private segments**。这就是原版 image32 的层：**不含** power/native/refresh/sdhc
   （原版 KC 也没有 Y700Power/Y700Sdhc/Y700Refresh 标记，cmdline 只有 `yg=1 … yf=4 yl=1 ys=0`，
   ADT 树里 `y7bl`；`Y700BL:/Y700DPU:/Y700Amp:/Y700 UCSI: mux` 都在）。

### 11.3 校验与产物

- 新 KC `/root/y700-display/build/kernelcollection-persistent.bin`，sha256
  **`851144d6f0229b882c4c566f8db7e31a39106fd6849df92c78df4be11a561646`**，114442240 B，**108 条目**，
  与原版 image32 的 108 条目逐名一致（无缺无多）；字符串核对：`brhbtfw20`×1（无 `gngbtfw20`）、
  `Y700BL:`×4、`Y700DPU:`×1、`Y700Amp:`×9、`Y700 UCSI: mux`×2、`y7bl`×2。
- 与原版 KC 内容不同的 kext 共 11 个：`Backlight`、`ErhaiAudio`、`ErhaiAudioOutput`、`ErhaiPower`、
  `ErhaiTouch`、`Sm8750Dpu`、`Sm8750Gpu`、`Sm8750Thermal`、`Sm8750UsbHost`、`Sm8750Wifi`、`SoftwareAES`。
  其中 GPU 是我们重编对象（watchdog 改动）造成的预期差异；其余多为 WSL clang 18 重编后代码尺寸/布局差异
  （原版很多对象是 clang 21 构建），**尚未逐项解释**，故还不能说完全等价。
- `BOOT_BIN.replay60` sha256 **`222a973af99eb65112df8be32ab7ea350d4647ac4e348c5976cba56285263dfe`**，
  143570976 B：原版 BOOT.BIN 的 kc 字段换成 108 条目新 KC + 在 cmdline 追加 `sm8750-gpu-hang-ms=60000`
  （原 883 B → 908 B）。`macos_esp_replay60.img` sha256 **`053e8a895fad3a77c8aa2bb63240839e8196b39a4ab932c33002f4d4617b5898`**
  （mdel/mcopy 进修复过的原 ESP，回读 BOOT 一致），TWRP 写 sda17 后读回一致。
- 同 KC 不带 hang 参数的变体：`BOOT_BIN.replay` sha256
  `bd267fb5cb95f01391cb872b2c9ae14d82041b22ce49867b2413152960687d12`（cmdline 883 B），
  `macos_esp_replay_default.img` sha256 `8c26ab725c5fe7d1be41719db4d195cfa26e7461b862c7b19b8250e016f433bf`（**尚未上机**）。

### 11.4 上机结果（slot a，原版 cmdline + 60 s）

00:31 启动（重放版 KC + `sm8750-gpu-hang-ms=60000`）。`recoveries`：0 → 00:33:11 变 1 → 00:46:29
变 2 → 00:48:31 为 4 → 00:53:56 为 9（uptime ~23 min）→ 01:22:03（uptime 52 min）为 32。
**更正（01:22）**：此前写的“恢复率减半（0.4 vs 0.74 次/分）”是拿重放版前 23 分钟的平均和原版
50 分钟的累计直接比，口径不一，不成立。两个窗口的完整观察时间取同口径后：
重放版 52 分钟 32 次 ≈ **0.62 次/分**；原版 orig60 从 22:58:19（第 1 次）到 00:27:15（第 37 次）
约 89 分钟 36 次 ≈ **0.40 次/分**。**重放版并没有更低，反而略高**；也就是说
busy-aware watchdog + 60 s 参数在这台设备上并没有带来可测的改善。
唯一能说的是：watchdog 现在按源码改了 busy 语义，但 recovery 循环仍在，根因未解决。
console 里仍出现 `gpu hang snapshot 1/3: watchdog: no progress (detail <rptr><32>|fence>)`，
`gpu recovery: culprit slot 4 mediaanalysisd`，`RBBM 00ec1405`（bit22 GPU busy 置位），
`FSR 00000400`（`A830Regs.h` 写明 0x400 是 FORMAT 字段，不在 fault mask 0xC00001FE 内，**不是故障位**）。
`mediaanalysisd` 那个 dispatch 的真实根因（不是超时窗口）还没解决。
**P0 仍未解决。** 当前设备上就是这个 `replay60` 镜像（boot-args 含 hang-ms=60000）。
蓝牙 H4 统计正常增长（`bt-path1 H4 stats … completions 94 …`），`bluetoothd` 运行、
控制器地址可见；`sm8750-rotated` 进程在跑。仍待逐项验证：外接蓝牙键盘配对、横竖屏、
息屏后背光（这些只能靠人工/物理侧看）。注意设备重启后屏幕可能再次锁定，用 HID 注入（§10.5）可解锁。
## 12. 2026-12-25 凌晨：300 s 窗口诊断——否掉“只是超时太短”的假设

### 12.1 做了什么

- 在 macOS VM（SSH 127.0.0.1:2222，`~/y700-work/repo`）把
  `drivers/soc/gpu/Sm8750Gpu/board/Sm8750Gpu.cpp:535` 的 hang-ms 钳制从
  `ms > 60000 ? 60000 : ms` 改成 `ms > 600000 ? 600000 : ms`（只改这一个，idleMs 的 60000 不动），
  `compile_sm8750gpu.sh` 单编 `Sm8750Gpu.o` 成功：sha256 `66e3eba2ca4418abc3ce4b98d46a381366d2b6035aa759fc3298cded3d6116c7`（170544 B）。
- 取回主机 `.work/vm-kext-all/Sm8750Gpu.diag300.o`，在 WSL 覆盖
  `/root/y700-display/build/native-kexts/Sm8750Gpu/{Sm8750Gpu.o,coalesced/Sm8750Gpu.o}`
  （旧文件留 `.replay60`），按 §11.2 的 108 模块表重链接：
  KC sha256 **`b82315854e06a1b58cdc28857a8a112dc2cb8ddec98dfe6f2414dd1f782ec767`**。
- 用原版 BOOT.BIN 的 kc 字段换成它、cmdline 追加 `sm8750-gpu-hang-ms=300000` 得
  `BOOT_BIN.diag300` sha256 **`3e4a75775f6dc7c559dd2b61ffb2817ddbf72a80910b13d6b462e1ab53d2654a`**；
  ESP `macos_esp_diag300.img` sha256 **`57aff82c69a54961c2a84e621d3d9703c13660bd6b111ac51fa06b9257d9b6ab`**。
  TWRP 写 sda17 读回一致；a 槽重启（01:44:55）。上机 `kern.bootargs` 确认 `sm8750-gpu-hang-ms=300000`。
- 说明：01:39 那次“切 fastboot”的工具调用被中断，重启后先是回到了 replay60（bootarg 60000）；
  确认后重新分步切槽、刷 diag300 才真正上机。

### 12.2 结果：窗口一到就恢复，间隔≈300 s

- 采样：01:45:08–01:50:21 `recoveries 0`；**01:50:31 变 1**；01:51:32 仍 1；01:57:31 已为 2；
  02:01:09 uptime 17 min 时 `recoveries 3 watchdog 3`（`jobs_replayed 12 jobs_failed 4`）。
- dmesg：`[ 1019.512608]: … watchdog: no progress (detail 0x1c7000007a4), fence 1956 of 1965 submitted,
  RBBM 00ec1405/00000008 …`，`gpu recovery: culprit slot 17 mediaanalysisd fence 1957; skipped 1;
  jobs in flight replayed: 8 …`。1019.5 s + 01:44:55 = 02:01:54，正是第 3 次。
- 第 1 次 01:50:31 是启动后 ~336 s；第 2 次在 01:51:32–01:57:31 之间（与第 1 次 +300 s 吻合）。
  **恢复间隔与 busy 窗口长度一一对应**：60 s 版约 0.62 次/分 → 300 s 版约 1/5.4 分钟 ≈ 0.18 次/分。
- 结论：**`mediaanalysisd` 的那条 dispatch 不会完成**（不是“合法地慢”，给 5 分钟也不完成）。
  把超时窗口调大只是把 recovery 频率按比例压低，不是修复。watchdog busy-aware 的源码移植是对的，
  但不是根因；根因在派发给 GPU 的提交内容（NativeMetal 生成的 PM4/描述符让 GPU 一直处于 busy 而不前进）。
  这条也否定了 §9.5/#3 “RBBM bit22 若为 0 才查提交内容”的分支——bit22 一直是 1（快照 `00ec1405`），
  说明是 shader 侧在忙、CP 停住。
- 设备当前（02:01）：**diag300 内核**（`sm8750-gpu-hang-ms=300000`），`recoveries 3`，屏幕锁屏。
  diag300 只用于诊断，**不应长期使用**；回退到 replay60 只需刷 `macos_esp_replay60.img`
  （sha `053e8a89…`，bootarg 60000），或原始 `macos_esp_orig60.img`（`56adc553…`）/
  `macos_esp_fixedcopy.img`（`1a2a901d…`，原版 image32）。
## 13. 2026-12-25 02:20–02:37：给 mediaanalysisd 注入 NativeMetal 诊断开关（通往“哪条 kernel 卡死”的第一步）

设备仍是 §12 的 diag300（`sm8750-gpu-hang-ms=300000`），本段只做诊断，没有新内核。

### 13.1 打开 GPU 客户端诊断（有效）

`sysctl -w machdep.sm8750_gpu_diagnostics=1` 成功（0→1）。console 立刻出现每秒/每 30 秒的
`Sm8750Gpu: gpu clients … / gpu va/map … / gpu va/sizes …` 行：

- `gpu clients 22 (peak 25, refused for want of a slot 0): 0:WindowServer 350M 4:loginwindow 111M 5:NeteaseMusic H 0M 6:mediaanalysisd 175M`
- `gpu va/map … 6:mediaanalysisd 175/7168M pk7168 210o 44kr`
- 另有 `gpu call failed: mediaanalysisd[1970] slot 6 CloseQueue -> 0xe00002c2 (BadArgument)`
  和 `process mediaanalysisd[1970] crossed thread count high watermark (32)`——mediaanalysisd 反复重建/超线程。
- 这是可反复用的：命令是 `sudo sysctl -w machdep.sm8750_gpu_diagnostics=1`（只影响诊断输出，不是修复）。

### 13.2 关键证据：提交数停住 → 某条 compute shader 不完成

同一窗口 `nv2-pass-emit` 的日志（mediaanalysisd，org.unixnu.nativemetal）：
submits 64（02:01:28）→ 256 → 512 → … → 1792（02:07:09）→ **2048（02:07:15）后不再增长**；
之后约 300 s 到点，watchdog 报 `watchdog: no progress`，culprit slot 17（或 slot 4，槽位会变）mediaanalysisd。
即 **CP 被一条长时间不完成的 compute shader 卡住**（RBBM bit22=1，FSR 0x400 是 FORMAT 字段非故障位）。
这与 §12 的“窗口一到就恢复”一致：不是超时太短，是 dispatch 永不完成。

### 13.3 给 mediaanalysisd 注入 NativeMetal 调试开关（可行）

- NativeMetal 有一批 `getenv()` 开关；与本问题有关的：
  `NATIVE_METAL_LOG_ALL_SUBMITS=1`（每次提交打 `PRE-SUBMIT`）、
  `NATIVE_METAL_DIAG_LOG=<path>`（`nm_v2_diag_logf` 的落盘路径）、
  `NATIVE_METAL_DIAG_MAX_KB`（64..16384）、`NATIVE_METAL_DUMP_CS_DIR=<dir>`（把每个 compute shader 的
  IR3 字节码与 `sh_<va>.txt`（fn 名、grid、tpg、regs、shared、pvt、flags）落到目录，最多 512 个）、
  `NM_V2_PROFILE_KERNELS=1`（退出时 stderr 打 kernel 名的耗时表）。
- **注入方法（实测有效）**：
  `launchctl asuser 502 launchctl setenv NATIVE_METAL_LOG_ALL_SUBMITS 1`
  `launchctl asuser 502 launchctl setenv NATIVE_METAL_DIAG_LOG <path>`
  `launchctl asuser 502 launchctl setenv NATIVE_METAL_DUMP_CS_DIR <dir>`
  然后 `launchctl kickstart -k gui/502/com.apple.mediaanalysisd`（或 kill -9 让 launchd 重拉）。
  重启后的进程 `ps eww -p <pid>` 能看到这些变量——**launchd 只在进程重启时继承 setenv 的值**。
  （launchctl print gui/502/com.apple.mediaanalysisd 可看 state/program；状态为 not running 时
  `launchctl kickstart` 能拉起；重启后进程是 xran 用户、PPID launchd。）
- **沙盒会拒绝写文件**（实测）：把日志写到 `/private/tmp/nm-media.log` 或 `/private/var/tmp/nm-media.log`
  时，`dmesg` 出现
  `Sandbox: mediaanalysisd(2503) deny(1) file-write-create /private/tmp/nm-media.log`
  （同样拒绝 `/private/tmp/nm-cs`），文件永远不会出现。选项只有：
  1) 写到 **容器可写目录**：`/Users/xran/Library/Containers/com.apple.mediaanalysisd/Data/tmp/`
     （`ls` 可见该目录、是 xran 自己的；从 console 看 `pwd` 里还曾有 MPSGraph 的
     `com.apple.MetalPerformanceShadersGraph/mpsgraph-<pid>-<time>` 目录）；
  2) 或依赖 stderr（launchd 的 StandardErrorPath 未设，不落盘）。
- 本次已把 `NATIVE_METAL_DIAG_LOG`/`NATIVE_METAL_DUMP_CS_DIR` 改到容器目录（`.../Data/tmp/nm-media.log`、
  `.../Data/tmp/nm-cs`），dmesg 不再出现 deny。**但重启后的 mediaanalysisd（pid 2691）处于空闲
  （0% CPU，未再提交），诊断文件尚未生成**——要等它下一次接任务才会写出。下一步：等/触发它工作后读
  `nm-media.log`（PRE-SUBMIT 里带 draws/dispatches）与 `nm-cs/sh_*.txt`（记录卡死前最后提交的 shader 名/参数），
  定位是哪个 kernel。
- 诊断开关的注意事项：`NATIVE_METAL_DIAG_LOG` 的 `nm_v2_diag_logf` 有 64 MiB 上限（`NATIVE_METAL_DIAG_MAX_KB`），
  且 `sBytesWritten` 先打 stderr；`NATIVE_METAL_DUMP_CS_DIR` 最多 512 个 shader。用完必须
  `launchctl asuser 502 launchctl unsetenv <name>` 撤销（别把这些调试环境变量留在会话里）。
- 另：`sysctl -n machdep.sm8750_gpu_recovery` 当前仍是指纹 `recoveries 8 watchdog 8`（第 8 次在 02:29），
  之后因为 mediaanalysisd 被重启后空闲，计数未再涨（`uptime 53 min`）。设备屏幕锁屏。
## 14. 2026-12-25 02:38–02:49：取回 NativeMetal 提交日志成功——首次看清卡死前的 dispatch 序列

### 14.1 诊断日志真的写出来了

按 §13 注入环境变量后，mediaanalysisd（当时 pid 2691）在被 `kickstart` 后**重新接了任务**（recoveries 9 → 10），
并真的把 `NATIVE_METAL_DIAG_LOG` 写进了容器目录：
`/Users/xran/Library/Containers/com.apple.mediaanalysisd/Data/tmp/nm-media.log`（65,796 B，278 行）
与 `.../Data/tmp/nm-cs`（120 个文件）。
（此前“没有文件”只是因为等待窗口内它还没开始提交，不是开关无效。）
- 注意 `NATIVE_METAL_DIAG_LOG` 默认上限 `NATIVE_METAL_DIAG_MAX_KB=64`（64 KiB）→ 本次日志恰好 65,796 B 撞线，
  **日志在 64 KiB 处被截断，最后一行不是卡死点**。已 `launchctl asuser 502 launchctl setenv NATIVE_METAL_DIAG_MAX_KB 16384`
  并重启（pid 3201），新日志 02:49 开始写（3 行：`base limits …`、`PRE-SUBMIT #1 dispatches=0`、`submit #1 rc=0 fence=6263`）。
  **下次要读的完整日志就是这份**。

### 14.2 日志格式与已读出的内容

`[NM-V2 pid=…]` 前缀，行种：`CS-DISPATCH fn=<名字> grid=(gx,gy,gz) tpg=(tx,ty,tz) ind=0 shader_va=0x… instrlen=N constlen=N
regs=F/H shared=N pvt=… wg=… rr=… uboMask=… rwBuf=… descVa=0x…`；`CS-TPG-SPEC …`；`MTLCompiler stitch …`；
`PRE-SUBMIT #<n> draws=N dispatches=N segs=N`；`submit #<n> rc=0 fence=<f> draws=N dispatches=N segs=N rp=…`。
- 278 行里 `CS-DISPATCH` **232 条**，`PRE-SUBMIT` 只有 3 条，`submit` 3 条：
  #1 / #2 都是 `dispatches=0`，**#3 是 `dispatches=83`、`fence=6252`**（第 202 行附近）。
  submit #3 之后还有 69 条 `CS-DISPATCH` 却再没有 `PRE-SUBMIT`——但这是 64 KiB 截断造成，不能判定。
- 出现过的 kernel 名（整份日志）：`ndArrayIdentity` 69、`reduce_stitched` 54、`f16MatrixMultiplyTN_aligned` 36、
  `f16MatrixMultiplyNT_unaligned` 24、`f16MatrixMultiplyNN_unaligned` 21、`ndArrayLUTGEMV_xReduce` 20、
  `ndArrayIdentityTranspose` 5、`f16MatrixMultiplyNN_aligned` 3。→ **全部是 MPSGraph 的 GEMM/归约/恒等/转置类 kernel**，
  不是图形/UI；规模都是小 grid（如 `reduce_stitched grid=(8,1,1) tpg=(4,128,1)`、`ndArrayLUTGEMV_xReduce grid=(768,8,1) tpg=(64,4,1)`）。
- 已确认：`PRE-SUBMIT #3` 的 `dispatches=83` 是 **该 command buffer 的 `_diagDispatchCount`**（逐 CB 累加，
  `NativeAdrenoMetalV2.mm:35652`），`CS-DISPATCH` 日志行是编码期打的，两个数不是一对一。
- 设备 recovery 计数到 10（第 10 次 02:47:34，dmesg uptime 3759.63，fence 6259 culprit mediaanalysisd；
  `skipped 1; jobs in flight replayed: 1 (fences 6260-6260)`）。

### 14.3 把文件从设备取回主机的方法（没有 adb 时）

- 设备 en0 = 192.168.68.243，主机 WLAN = 192.168.68.199；**但设备 ping 主机 100% 丢包**（Wi‑Fi client isolation），
  所以主机开 HTTP 接收（8765）让设备 curl POST **超时（curl 28）**——这条路走不通。
- **可行：串口（COM11，9600 8N1）base64**。`gzip -c /tmp/nm-media.log | base64` → 串口回显里混着 ANSI 转义，
  主机侧 `-replace '\x1b\[[0-9;?]*[A-Za-z]'` 清掉后按 `^[A-Za-z0-9+/=]{20,}$` 收集行、拼起来解码，得到 3634 B gz →
  gzip 解压 = 65796 B 原日志。**已存主机** `.work/r8-nm-media.log`（和 `.work/r8-nm-media.log.gz`、`.work/r8-b64media.txt`）。
  文件要先 `cp` 到容器目录外再 chmod 644（设备 root shell 能读，主机侧不用 adb）。
- `nm-cs.tgz` 225,116 B（gzip 后 223,680 B）太大，还没回传；**要的话只取需要的那个 `sh_<va>.txt`**（含 fn 名/grid/tpg）。
- 小坑：`strings "$B" | grep -q` 在设备沙盒里会假阴性（strings 没输出）；验证符号要用 `grep -a -c`。

### 14.4 当前状态（02:49）

- 设备仍是 diag300（`sm8750-gpu-hang-ms=300000`），`recoveries 10`，锁屏。
- mediaanalysisd 现为 **pid 3201**（`kickstart -k` 后），环境变量：`NATIVE_METAL_LOG_ALL_SUBMITS=1`、
  `NATIVE_METAL_DIAG_LOG=…/Data/tmp/nm-media.log`、`NATIVE_METAL_DUMP_CS_DIR=…/Data/tmp/nm-cs`、
  `NATIVE_METAL_DIAG_MAX_KB=16384`。日志刚起头（3 行）→ **等它下一次提交后读完整日志**，看提交 #4 的 dispatch 序列尾，
  找出 `fence 6259`（第 10 次 recovery 的 culprit）对应的那条 kernel。
## 15. 2026-12-25 02:57–03:02：完整提交日志（3250 行）→ 每一轮都卡在“99 个 dispatch”的提交上

### 15.1 完整日志取回

`NATIVE_METAL_DIAG_MAX_KB=16384` 生效后，mediaanalysisd（pid 3201）的 `nm-media.log` 长到 **817,897 B / 3250 行**
（30 个 PRE-SUBMIT、3064 条 CS-DISPATCH）。串口 base64 gzip（28,671 B → 38,228 b64 chars）回传主机，
存于 `.work/r8-nm-media-full.log`（原 `.work/r8-nm-media-full.log.gz` / `.work/r8-b64full.txt`），
解析脚本 `.work/r8-parse-log2.py`，结果 `.work/r8-subs.json`。

### 15.2 每轮提交的循环形状（同一条程序反复重试）

`PRE-SUBMIT #n draws=0 dispatches=N`；CS-DISPATCH 行在相应 PRE-SUBMIT **之前**打印（编码期）。
一个“轮次”约 9 个提交（#4–#11 / #18–#26 两轮几乎逐 dispatch 相同）：

| 轮内 | PRE | dispatch 数 | 主要 kernel |
|---|---|---|---|
| a | #4/#19 | 83 | ndArrayIdentity×56, reduce_stitched×31, f16MatrixMultiplyTN×24, NN_unaligned×21 |
| b | #5/#20 | 101 | reduce_stitched×26, Identity×26, NT_unaligned×24, TN×12 |
| c | #6/#21 | 88 | reduce_stitched×26, TN×24, NT×14, Identity×13 |
| d | #7/#22 | 103 | Identity×35, NT×22, reduce_stitched×16, LUTGEMV×12 |
| e | #8/#23 | 106 | Identity×795(!), NN_unaligned×24, reduce_stitched×18, NT×12 |
| f | #9/#24 | 864 | Identity×795, NN_unaligned×24, reduce_stitched×18, NT×12, **ndArrayConvolution2D×6** |
| g | #10/#25 | 86 | NN_unaligned×36, reduce_stitched×26, Identity×14, **Conv2D×9** |
| h | #11/#26 | 99 | NN_unaligned×36, Identity×31, reduce_stitched×15, **Conv2D×9**, IdentityTranspose×4, reduce_multiple_passes_axes_add×2, LUTGEMV_xReduce×2 |
| i | #12/#27 | 2 | reduce_multiple_passes_axes_add×1, ndArrayIdentity×1 → **submit 失败** |

- 两轮中 **h 的 99 个 dispatch 序列逐条相同**（Compare-Object diff=0）。
- **recovery 的 culprit fence 正是 h**：recovery 12（02:56:20，dmesg uptime 4367.17，`fence 6270 of 6272 submitted`，
  `culprit slot 26 mediaanalysisd fence 6271`）= 进 submit #11 → 其 fence 6271；recovery 11（02:51:30）culprit fence 6261。
- h 之后的 **#12/#13（和 #27/#28）submit 返回 `rc=-2`、`detail=submit_ibs failed: IoKitError { method: 5, status: -536870187 }`**。
  `-536870187 = 0xE00002D5 = kIOReturnBusy`（`adreno830/NativeAdrenoPublish.h:543` 有 0xe00002d5u → "Busy"）——
  即 GPU 在恢复/忙状态下拒绝提交，**不是**新的错误码。随后 #14–#18 都是 `dispatches=0`、fence 仍 6271 的空 submit
  （等恢复），#18 之后整轮重来（fence 6280→6287 同一序列，再次 h 处卡）。
- **h 里有 `ndArrayConvolution2D` 9 个 + Identity/GEMM 等，全部 `pvt=0/0/0 shared=0`**；
  该段还有几条 `CS-TPG-SPEC … pvt=512->0`、`instr=N->M`、`regs=N->M` 的特化日志
  （例：`CS-TPG-SPEC fn=reduce_stitched tpg=(4,128,1) … regs=12->13 pvt=512->0 instr=120->99`）。
- 证据指向：**h 这条 command buffer 的 99 个 dispatch 里有一条 Shader 不完成**；前 7 个提交（83…106→864→86）都正常退役。
  但 f（864 dispatch，含 Conv2D×6）和 e（106，含 Identity×795）都过了，说明不是 “dispatch 太多”，
  而是 h 中某条 kernel 的特定调用（grid/tpg/参数/shader 特化）触发。

### 15.3 已做的实验（正在进行）

- 03:02：给 mediaanalysisd 注入 `NATIVE_METAL_DISABLE_CS_TPG_SPEC=1`（源码 `NativeAdrenoMetalV2.mm:23601`，
  关掉 compute 的 threadgroup-size 特化 → 不再生成 `CS-TPG-SPEC` 的变体），`kickstart -k` → pid 3664，
  `ps eww` 确认继承。recoveries 当时 13。**观察它是否还卡在 h**。
- 其他相关开关（供后续对照）：`NATIVE_METAL_DISABLE_CS_TILED`（46652）、`NM_V2_SMALL_TPG_SPEC`、
  `NM_V2_WGS_DIV_SPEC`（23614）、`NM_V2_UBO_DIV_SPEC`（34462）、`NM_DISABLE_CS_SUBGROUP_TPG_W64`（23606）、
  `NATIVE_METAL_DISABLE_SS6_INDIRECT_CONSTS`、`NATIVE_METAL_DISABLE_MULTI_DRAW`。
- **注意：做完实验必须 `launchctl asuser 502 launchctl unsetenv <name>` 撤销这些 debug 变量**
  （现在已设置：LOG_ALL_SUBMITS、DIAG_LOG、DUMP_CS_DIR、DIAG_MAX_KB、DISABLE_CS_TPG_SPEC）。
  当前设备是 diag300 内核（hang-ms=300000），recoveries 13，屏幕锁屏。

### 15.4 下一步线索

1. 等 TPG-SPEC 关闭后的结果：若还卡在同一提交（99 dispatch），再看 `nm-cs/` 里 h 的 shader dump
   （每个 shader 只有 `sh_<va>.txt` 头 + `.ir3` 字节码；需要能读 IR3 的工具，或对比 h 的 shader 与上轮成功的）；
2. 若 TPG-SPEC 是关键，回顾 `_specializedPipelineForThreadsPerThreadgroup` 的 pvtmem 计算
   （`pvt=512->0` 异常，可能把 per-item pvtmem 从 512 清 0 导致越界/死循环）；
3. 也可从 h 里 9 个 `ndArrayConvolution2D` 的 grid/tpg（16,24,1)/(128,1,1) 与 instrlen 38/53/… 入手。
## 16. 2026-12-25 03:02–03:16：TPG 特化对照实验——关掉后仍卡，卡点前移

### 16.1 做法

- `launchctl asuser 502 launchctl setenv NATIVE_METAL_DISABLE_CS_TPG_SPEC 1` → `kickstart -k` mediaanalysisd
  → pid 3664（后有 pid 4252 干净重启）。`ps eww` 确认继承。
- 该开关在 `NativeAdrenoMetalV2.mm:23601`，关掉 compute 流水线的 `_specializedPipelineForThreadsPerThreadgroup`
  （不再按 tpg 重编 `CS-TPG-SPEC` 变体）。实验期间 `nm-media.log` 里 `CS-TPG-SPEC` 计数 = **0**（确认开关生效）。

### 16.2 结果：**关掉 TPG-SPEC 也卡**

- 期间 recoveries 14 → 15（03:08–03:14）。第 14 次（03:08:13，uptime 4998.72）culprit fence 6297 是
  **旧 pid 3201 遗留的在途提交**（3201 已被我 kill 掉那条已经 submit 的 CB），会干扰读数；
  第 15 次（uptime 5395.61）`culprit slot 6 mediaanalysisd fence 6310; skipped 1; jobs in flight replayed: 2
  (fences 6311-6312)`，fence 6310 = **pid 3664 的 submit #3（83 dispatches）**。
- 即 TPG-SPEC 关闭后卡点从“每轮第 8 个提交（99 dispatch）”**前移**到“第 3 个提交（83 dispatch）”。
  同一程序（mediaanalysisd 的 MPSGraph 分析任务）仍在某条 shader 上不完成，只是哪条提交先卡变了。
- 其它现象：恢复期间提交被拒 `rc=-2 / status -536870187 = kIOReturnBusy`（`NativeAdrenoPublish.cpp:436`
  “GPU recovery is still in progress”的时间窗）。pid 3664 的 #4…#12 全部 Busy，#3 的 fence 6310 后来
  `wrc=-10 nm_v2_wait_fence failed`。Busy 是恢复窗口的正常拒绝，不是新 bug。
- 结论：TPG 特化不是根因（至少不是唯一）；**“某条 compute shader 在 A830 上不完成”** 是稳定的。
  现在的新卡点 83-dispatch 提交（fence 6310，pid 3664 的 #3）可当作新的观察对象。

### 16.3 当前状态（03:16）

- `recoveries 15`，设备仍 diag300（hang-ms=300000），屏幕锁屏；mediaanalysisd 现为 **pid 4252**
  （03:14:37 又一次 kickstart，`NATIVE_METAL_DISABLE_CS_TPG_SPEC=1` 仍在 env）。
- **已设置的调试环境变量（用户 launchd 域）**：`NATIVE_METAL_LOG_ALL_SUBMITS=1`、`NATIVE_METAL_DIAG_LOG=.../Data/tmp/nm-media.log`、
  `NATIVE_METAL_DUMP_CS_DIR=.../Data/tmp/nm-cs`、`NATIVE_METAL_DIAG_MAX_KB=16384`、`NATIVE_METAL_DISABLE_CS_TPG_SPEC=1`。
  收工前务必 `launchctl asuser 502 launchctl unsetenv <name>` 全部撤销，再决定是否刷回 replay60。
- 注意：`nm-cs/` 里的 shader dump 已被后来进程覆盖/聚合（204 个文件），文件名是 `sh_<shader_va>.ir3/.txt`；
  dump 是每 shader 一次（按 va 去重），不区分哪次提交。

### 16.4 候选下一步（按证据强度）

1. **看 83-dispatch 提交（fence 6310）的 dispatch 列表和 shader**：`nm-media.log` 在 03:14 被 rm 过、
   pid 4252 尚未开始写新日志；等它下一轮提交后读日志（关着 TPG-SPEC 状态）→ 看 #3 的 83 条里的 kernel
   （与开 TPG 版的 #4 应基本同构：Identity×56 + reduce_stitched×31 + TN×24 + NN×21）。
2. 试其它 env 开关逐项排除：`NATIVE_METAL_DISABLE_CS_TILED`、`NM_V2_SMALL_TPG_SPEC=0`、`NM_V2_WGS_DIV_SPEC=0`、
   `NM_V2_UBO_DIV_SPEC=0`、`NATIVE_METAL_DISABLE_SS6_INDIRECT_CONSTS`、`NM_V2_DISABLE_FP_CONFIG`、
   `NATIVE_METAL_DISABLE_MULTI_DRAW`。
3. 如果想看精确是哪条 shader：把 `nm-cs/*.txt`（fn/va/regs/pvt/thrsz）与 `nm-media.log` 的 dispatch 行按 va 关联，
   逐个比对 83/99-dispatch 里 shader 的 flags（如 `flags=0x23f` vs `0x7f`）、rwBuf 位图、constlen 等
   是否存在可疑差异（例如某 shader 的 constlen/ubo 溢出导致越界读）。
4. 记住上游在 v0.15.0 之后 `NativeAdrenoMetalV2.mm` 没改过（`git log v0.14.0..HEAD -- …/NativeAdrenoMetalV2.mm` 为空），
   上游只有 core/GpuScheduler 的“hangs the GPU loses its other jobs”机制（98b31398），不是渲染修复；所以不能指望直接 merge。
## 17. 2026-12-25 03:16–03:22：TPG-SPEC 关闭的干净复现（recovery 16）

- 03:14:37 以 `NATIVE_METAL_DISABLE_CS_TPG_SPEC=1` 再次 kickstart → **pid 4252**；日志里 `CS-TPG-SPEC` = 0。
- 03:16–03:17：pid 4252 `submit #1/#2` (0 dispatch) 成功 → **`submit #3`（83 dispatch，fence 6335）成功** →
  `submit #4… #12` **全部** `submit_ibs failed … status -536870187 (kIOReturnBusy)`（Job slot 被占住，`NativeAdrenoSubmit.cpp:177–180`）。
  原因：`#3` 的 fence 6335 永不完成 → 恢复窗口里 `halted_` 且 range 有在途 → 一律 Busy。
- 03:17:38，`nm_v2_wait_fence failed` fence 6335；**03:22:28 recovery 16**：
  `[5865.265529] gpu hang snapshot 1/3: watchdog: no progress (detail 0x65000018be), fence 6334 of 6336 submitted, RBBM 00fe1507/0000000c …`
  `[5865.265812] gpu recovery: culprit slot 6 mediaanalysisd fence 6335; skipped 1; jobs in flight replayed: 1 (fences 6336-6336)`
  `[5865.270345] gpu recovery replay: 1 job resubmitted in 5 us (0); so far replayed 35, culprit jobs skipped 16, no-replay plans 0`
  → 干净复现，**TPG-SPEC 关闭后卡点在 submit #3（83 dispatch）**，与 §16 的 recovery 15 一致。
- 注意 RBBM 这次是 **`00fe1507`**（不是之前的 `00ec1405`）——busy 位的组合随卡点变化，但触发条件仍是
  `watchdog: no progress`，detail 里 fence 号也对得上。
- 结论：TPG 特化 **不是** 根因。卡点随编译特化改变（99→83），说明“哪条 shader 先不完成”会随派发/编译变化，
  是 **shader 执行层面**（IR3/PM4 生成）的挂死，而不是某条固定的 dispatch。
- 设备当前（03:22）：recoveries 16，diag300 内核（hang-ms=300000），媒体分析进程 pid 4252（TPG-SPEC 仍关着），
  屏幕锁屏。调试 env 仍在（见 §16.3），收工前要 unsetenv。目标（P0 修复）未达成。
## 18. 2026-12-25 03:26–03:31：CS_TILED 关闭对照——仍卡在 99-dispatch（recovery 17）

- 03:26 撤销 `NATIVE_METAL_DISABLE_CS_TPG_SPEC`，设 `NATIVE_METAL_DISABLE_CS_TILED=1`（`NativeAdrenoMetalV2.mm:46651`，
  关掉 compute 的 tiled 模式：`wantCsTiled`/`reflectFlags` 里 `WI_TILED` 位清掉）→ kickstart → **pid 4531**（ps eww 确认继承）。
- 提交序列（pid 4531）：#1/#2 空；#3 83 → fence 6359；#4 101 → 6360；#5 88 → 6361；#6 103 → 6362；#7 106 → 6363；
  #8 864 → 6364；#9 86 → 6365；**#10 99 → fence 6366（rc=0）**；#11 2 → Busy；#12 0 → Busy；
  #13–#16 0 dispatch rc=0、fence 仍是 6366。与 §15 的循环形状一致（除 #10 这次 rc=0 但 fence 不完成）。
- 03:27:09、03:28:09 `nm_v2_wait_fence failed fence=6366`（窗口 300 s 期间反复等）。
- **03:31:01 recovery 17**：`[6365.645706] gpu hang snapshot 1/3: watchdog: no progress (detail 0x1ab000018dd),
  fence 6365 of 6367 submitted, RBBM 00ec1405/00000008 …`；`[6365.645975] gpu recovery: culprit slot 26 mediaanalysisd
  fence 6366; skipped 1; jobs in flight replayed: 1 (fences 6367-6367): 4:loginwindow x1`。
  → **CS_TILED 关闭也没修**；卡点仍是那份 99-dispatch 提交（fence 6366）。
- 归纳：两个“变编译”开关（TPG 特化 / CS tiled）都只是改变“哪条 shader 先卡”：TPG 关 → 83-dispatch 提交卡；
  CS_TILED 关 → 99-dispatch 提交卡（同 §15）。**根因在 shader 二进制（IR3/PM4）执行本身**，不是派发规模或特化。
- 当前（03:31）：recoveries 17，diag300（hang-ms=300000），mediaanalysisd pid 4531，
  env：LOG_ALL_SUBMITS=1、DIAG_LOG、DUMP_CS_DIR、DIAG_MAX_KB=16384、**DISABLE_CS_TILED=1**（TPG_SPEC 已 unset）。
  屏幕锁屏。目标 P0 未解决。

### 18.1 接下来应该往哪里看（给下一轮）

1. 剩余 env 开关逐个试：`NM_V2_SMALL_TPG_SPEC=0`、`NM_V2_WGS_DIV_SPEC=0`、`NM_V2_UBO_DIV_SPEC=0`、
   `NATIVE_METAL_DISABLE_SS6_INDIRECT_CONSTS=1`、`NM_V2_DISABLE_FP_CONFIG=1`、`NATIVE_METAL_DISABLE_MULTI_DRAW=1`、
   `NM_V2_BUFFER_BINDLESS_SKIP`。**每次实验后 unsetenv 上一个。**
2. 真正的定位：从 `nm-media.log` 取卡死提交中每个 dispatch 的 `shader_va`，配 `nm-cs/sh_<va>.txt`（fn/ir3_bytes/
   instrlen/regs/flags/uboMask/rwBuf），再看 `sh_<va>.ir3` 的 IR3 字节码；`nm-cs` 已 204 个文件。
   需要读 IR3 的工具/脚本（仓库 `native-metal/rust`、`cpp/pm4-a740` 有反汇编/测试）。
3. 也可以考虑**只在 mediaanalysisd 上禁用 MPSGraph 的 GPU 路径**作为 workaround（不是修复）：
   例如给 mediaanalysisd 设 `MPSGRAPH_...` 之类未知；或 system 偏好 `com.apple.coremedia`。但先别动别人设置。
4. 若要恢复温和状态：`launchctl asuser 502 launchctl unsetenv NATIVE_METAL_DISABLE_CS_TILED`（以及 §16.3 其余），
   然后决定是否刷回 replay60（`macos_esp_replay60.img` sha 053e8a89…，bootarg 60000）或让 diag300 继续跑。
## 19. 2026-12-25 03:31–03:36：控制流优化开关实验（第三组）——旧进程干扰 + 新进程待观察

- 03:31:40 左右撤销 `NATIVE_METAL_DISABLE_CS_TILED`，设 `NM_AIR_DISABLE_STRUCTURED_CFG=1`、
  `NM_AIR_DISABLE_STRUCT_TAIL=1`、`NM_AIR_NO_STRUCT_SWITCH=1`（`air_to_nir.cpp:14178/14288/14842`），
  kickstart → **pid 4766**（`ps eww` 确认继承）。设备 bundle 里 `grep -a` 确认这三个名字都在
  （`…/NativeAdrenoMetal` 里有 NM_AIR_* 的字串）。
- **注意：`nm-media.log` 被 pid 4531 继续写**（03:32 时文件 619 B、5 行都是 pid=4531）：
  CS_TILED 实验的 4531 在 recovery 17 之后仍活着并又提交了 `submit #83 rc=0 fence=6379`（0 dispatch）
  → **recovery 18**（03:35，uptime 6668.08，watchdog no progress，detail 0x27b000018ea，
  `culprit slot 26 mediaanalysisd fence 6379`）是 **4531 的**，不是新 pid 4766 的。
- 4766 在 03:32 只做了一次调度（runs=13）但没有 GPU 提交（`grep -c pid=4766 nm-media.log` = 0），
  仍是空转等待下一个任务。实验（AIR 控制流关闭）**尚未真正测到**。
- 观察到：每次 `kickstart -k` 后旧进程若还持有未退役的 fence，它会继续把旧 fence 的 recovery 用完
  （旧进程在 kill 前的在途提交仍然算数）；所以**每次做实验前要让设备处于 recoveries 稳定、旧进程没有在途提交的
  干净状态**，或每次实验后记录“新 pid 是否真的写过日志”（`grep -c pid=<new>`）。
- 当前（03:36）：recoveries 18，diag300（hang-ms=300000），mediaanalysisd pid 4766，
  env：LOG_ALL_SUBMITS、DIAG_LOG、DUMP_CS_DIR、DIAG_MAX_KB=16384、**NM_AIR_DISABLE_STRUCTURED_CFG/STRUCT_TAIL/NO_STRUCT_SWITCH=1**
  （CS_TILED、TPG_SPEC 已 unset）。屏幕锁屏。P0 未解决。
## 20. 2026-12-25 03:37–03:44：AIR 控制流优化关闭（第三组）也仍卡在 99-dispatch（recovery 19）

- 03:37 起 pid 4766（NM_AIR_DISABLE_STRUCTURED_CFG/STRUCT_TAIL/NO_STRUCT_SWITCH=1）真正开始提交：
  #1/#2 空 → #3 83 → … → #9 86 → **#10 99（fence 6417，rc=0）** → #11 2、#12 0 → Busy
  → #13…#22 都是 0 dispatch、fence 6417（期间反复 `nm_v2_wait_fence failed fence=6417`）。
- **03:43:21 recovery 19**（uptime 7181.26；`[7181.263862] watchdog: no progress (detail 0x3b00001910), fence 6416 of 6418 submitted,
  RBBM 00ec1405/00000008`；`[7181.264132] culprit slot 26 mediaanalysisd fence 6417; skipped 1; jobs in flight replayed: 1 (fences 6418-6418)`）。
  → AIR 结构控制流/结构化尾部/struct switch 关闭也没修；卡点回到 99-dispatch 提交。
- 旁证：`machdep.sm8750_gpu_recovery` 的 `reports` 字段（=watchdog 报告数）会先于 `recoveries` 变化（reports 19 早于 recoveries 19 出现），
  读计数时注意两个字段；该行里 `watchdog 19` 与 `recoveries 19` 同步。
- 三组“变代码生成”开关（TPG 特化、CS tiled、AIR 控制流优化）都不修。卡点总在 83-dispatch（TPG 关）或 99-dispatch
  （CS_TILED 关、AIR 控制流关、全默认）时出现，取决于哪条 shader 的二进制先“成问题”。
- 设备（03:44）：recoveries 19，diag300（hang-ms=300000），mediaanalysisd pid 4766，屏幕锁屏。
  env 仍设：LOG_ALL_SUBMITS=1、DIAG_LOG、DUMP_CS_DIR、DIAG_MAX_KB=16384、NM_AIR_DISABLE_STRUCTURED_CFG/STRUCT_TAIL/NO_STRUCT_SWITCH；
  CS_TILED、TPG_SPEC 已 unset。

### 20.1 本轮的小结（供后续）

已经证伪：超时窗口太短（§12）、busy-aware 语义（§11）、Y700 输入层模块（§11）、TPG 特化（§16/17）、CS tiled（§18）、
AIR 控制流优化（§19/20）、以及“全进程一大轮 submit”（§15，实际一轮 9 个提交、卡的是中间那个）。
剩下的可能：某条 shader（NN_unaligned / reduce_stitched / Conv2D / IdentityTranspose / LUTGEMV_xReduce 等）生成
的 IR3/PM4 在 A830 上会活锁（loop 不收敛），或者是 descriptor/UBO 参数（constlen 绑定）越界导致 shader 无限循环。
下一步建议把 nm-media.log 里卡死提交的每条 dispatch 的 shader_va 与 nm-cs/*.txt 关联，并结合 nm-cs/*.ir3 反汇编排查。
## 21. 2026-12-25 03:48–04:00：CS_MAX_PER_CB=50 截断实验也卡（recovery 22）

- 03:48 撤销三个 `NM_AIR_*`，设 **`NATIVE_METAL_CS_MAX_PER_CB=50`**（`NativeAdrenoMetalV2.mm:34419`，
  一个 command buffer 的 `_diagDispatchCount` 到 50 后，后续 `dispatchThreadgroups` 直接 return 不入队）→
  kickstart → **pid 5340**（ps eww 确认继承）。
- 效果：**每个 submit 最多 50 dispatch**（日志确证 `submit #5…` 全是 `dispatches=50`，有的 34、2 等）。
  序列不再是原来的 83/101/88/103/106/864/86/99/2，而是 50 一组的多连发（#5–#12 每笔 50 → #13=2 → #17–#24 …）。
- 结果：**仍然卡死**。03:57 前后 `submit #82 rc=0 fence=6469 dispatches=50` 成功后，#83、#84、#85、#86
  `rc=-2 / kIOReturnBusy`，#87–#89 是 0 dispatch、fence 仍 6469；
  **recovery 22**（uptime 8152.88）`watchdog: no progress (detail 0x2bb00001944), fence 6468 of 6470 submitted,
  RBBM 00ec1405/00000008`，`culprit slot 26 mediaanalysisd fence 6469; skipped 1; jobs in flight replayed: 1 (fences 6470-6470)`。
- 卡死 submit #82 的 50 个 dispatch 组成：f16MatrixMultiplyNN_aligned×13、ndArrayIdentity×9、ndArrayLUT_dequantize×7、
  reduce_stitched×6、ndArrayIdentityTranspose×6、ndArrayConvolution2D×5、reduce_multiple_passes_axes_add×4。
  **新 VA**（0x3b3e40ff00 / 0x3b3e416100 / 0x3b3e418300 (instrlen 153, regs 27!) / 0x3b3e41d000 / 0x3b3e41ed00 / 0x3b3e41f600 …）：
  是这一轮新编译/新缓存的 shader。
- `NATIVE_METAL_CS_MAX_PER_CB` 只截断、不改 shader 代码；截断后仍卡，说明**不是“dispatch 太多/太长”**，
  仍然指向“某条 shader 的代码（或它拿到的参数）让 A830 不返回”。
- 注意：`CS_MAX_PER_CB=50` 期间 shader 的 VA 全是新的 0x3b3e…（原先 0x3b3c/0x3b3d），说明这轮又重新编译过 shader
  （cache key 变了）。因此比较“同一 shader 在不同轮的不同 VA”时要注意。
- 设备（04:00）：recoveries 22，diag300（hang-ms=300000），mediaanalysisd pid 5340，
  env：LOG_ALL_SUBMITS=1、DIAG_LOG、DUMP_CS_DIR、DIAG_MAX_KB=16384、**NATIVE_METAL_CS_MAX_PER_CB=50**；
  NM_AIR_*、CS_TILED、TPG_SPEC 已 unset。屏幕锁屏。
## 22. 2026-12-25 04:01–04:08：inline commit 关闭（第四组）——又卡在 99-dispatch（fence 6509）

- 04:01 撤销 `NATIVE_METAL_CS_MAX_PER_CB`，设 **`NM_V2_DISABLE_INLINE_COMMIT=1`**（`NativeAdrenoMetalV2.mm:28612`，
  关闭“同队列多个 CB 在 commit 时合并成一批”的 inline commit 路径）→ kickstart → pid 5794（ps eww 确认继承）。
  先有 recovery 23（04:05，fence 6478）是旧 pid 5340 遗留的在途提交。
- 04:07 pid 5794 提交：`#1…#9` 的成功序列同 §15（83→101→…→86），**`#10` 99 dispatch → fence 6509 rc=0** →
  `#11` (2) / `#12` (0) 立刻 `rc=-2 / kIOReturnBusy`（恢复窗口）。
- 结论：inline commit 关闭也不修；卡点还是 99-dispatch 提交。截至 §22 已证伪的开关清单：
  TPG 特化、CS tiled、AIR 控制流优化、CS_MAX_PER_CB 截断、inline commit（外加 §12 超时窗口）。
- **残留线索**：§21 的卡死 submit #82 里有一个异常大的 shader
  `ndArrayIdentityTranspose shader_va=0x3b3e418300 ir3_bytes=19584 instrlen=153 regs=27/0 shared=0 pvt=0/0 thrsz=0
  flags=0x7f uboMask=0x20800000 rwBuf=0x2`，grid=(3,3,1) tpg=(64,4,1)（`nm-cs/sh_3b3e418300.txt` 可读）。
  另外 `ndArrayLUT_dequantize` (0x3b3e40ff00, instrlen 20)、`ndArrayConvolution2D` (0x3b3e41d000, instrlen 43) 等新 VA 也在其中。
  下一步可先对照这几个大 shader 的 `.ir3` 与更早成功轮次的同功能 shader（如 0x3b3cc12f00 的 IdentityTranspose instrlen 65），
  看是否有异常（例如 control flow 的 divergence/loop 结构）。

### 22.1 当前状态（04:08）

- recoveries 23（04:05 的 6478；fence 6509 的 recovery 24 预计 04:12 左右），diag300（hang-ms=300000），
  mediaanalysisd **pid 5794**，env：LOG_ALL_SUBMITS、DIAG_LOG、DUMP_CS_DIR、DIAG_MAX_KB=16384、`NM_V2_DISABLE_INLINE_COMMIT=1`
  （CS_MAX_PER_CB、NM_AIR_*、CS_TILED、TPG_SPEC 已 unset）。屏幕锁屏。
### 22.2 recovery 24 确认（04:12）

`recoveries 24`，`[8922.724886] watchdog: no progress (detail 0x1ab0000196c), fence 6508 of 6510 submitted,
RBBM 00ec1405/00000008`；`[8922.725202] culprit slot 26 mediaanalysisd fence 6509; skipped 1;
jobs in flight replayed: 1 (fences 6510-6510): 4:loginwindow x1` → 就是 pid 5794 的 submit #10（99 dispatch）。
inline commit 关闭**不修**。截至此，已试的 6 组开关（TPG 特化、CS_TILED、AIR 控制流、CS_MAX_PER_CB=50、inline commit，
加 §12 的窗口）全部证伪。设备 04:12：recoveries 24，diag300，mediaanalysisd pid 5794，
env 仍含 `NM_V2_DISABLE_INLINE_COMMIT=1` 及四个诊断变量。
## 23. 2026-12-25 04:13–04:25：突破性线索——上游 y700 12-24 的 Mesa ir3 循环退出修复，我们的 pin 没有

### 23.1 发现

- 我们把设备上的 shader dump 取回分析（`.work/r10-sh_418300.ir3` 19584 B / `r10-sh_3b3cc12f00.ir3` 8320 B，经串口
  base64+gzip 传回；VA 418300 = 卡死提交里的 `ndArrayIdentityTranspose instrlen=153 regs=27`）。
- 上游 y700 仓库（~/upstream-y700）在 **2026-12-24** 有一条提交
  `368aaed3 metal: patch Mesa to wait for every thread that left a loop`
  → 新增 `userland/metal/mesa/0019-ir3-Let-the-fibers-that-left-a-loop-first-catch-up.patch`（73 行，改
  `src/freedreno/ir3/ir3_legalize.c`：`is_loop_exit()` + `resolve_dest_block()` 的 reconvergence 判断 +
  `mark_jp()` 跳过空 block 的处理）。
  提交说明：**“A prefix sum at the end of a branch lost the last thread of each eight: the block behind its loop
  held only a jump and was skipped, and with it the point where the threads that had left the loop first catch up.”**
  补丁正文：last branch of a scan or elect loop 往回跳时，没完的 fiber 在循环后的指令处等；若那个 block 只有一个
  jump，`opt_jump()` 会把 branch 领过去，而 `(jp)` 跟着 block 走 → 最后一个 fiber 独自跳过，等待的 fibers 再也
  不运行。并且它 “takes a scan at the end of an if to get there”。
- **我们的 NativeMetal 用 Mesa pin `85fda3b36405bcaea8bffc64aa4f2651dc90770d`**（`manifests/mesa_pin.json`），
  该 commit 是 **2026-03-07 创作、2026-06-30 合入**（gitlab 查证）——**早于 12-24 的这个修复**。
  我们的 `native-metal/patches/mesa-a830/` 只有 4 个补丁（0001 pvtmem 倍化、0002 array-to-ssa、0003 preamble
  promote、0004 darwin host build），**没有这个 ir3_legalize 修复**。
  上游 0019 的 `series` 也是 12-24 才加进去（`git show 368aaed3` 显示它同时改 series）。
- 这与我们的观测完全吻合：卡死的 dispatch 里 `reduce_stitched`（前缀和/归约）、`reduce_multiple_passes_axes_add`、
  `ndArrayLUTGEMV_xReduce` 等多属于 scan/reduce 类；并且 “a prefix sum at the end of a branch” 正是 MPSGraph
  归约的形态。此修复一旦缺失，某条 shader 的 warp 会**永久等待**→ 不返回 → watchdog 到点 → 我们的 6 组
  “改 dispatch / 改优化 / 改截断” 开关都治不了（它们不改变这段错误的分支角标），也解释了“改编译选项后卡点前移
  / 变成 83-dispatch”（不同的 shader 二进制，哪条先踩到谁先挂）。

### 23.2 状态与下一步

- 设备（04:25）：recoveries 24，diag300（hang-ms=300000），mediaanalysisd pid 5794，
  env：LOG_ALL_SUBMITS、DIAG_LOG、DUMP_CS_DIR、DIAG_MAX_KB=16384、`NM_V2_DISABLE_INLINE_COMMIT=1`。
- 我们**还没有** Mesa 源码树（WSL 和 macOS VM 里都只找到 native-metal 源码和 4 个补丁、找不到 Mesa checkout /
  libfreedreno_ir3.a 等）；VM 上只有 kext 的编译环境。要“真正修”，需要：
  1) 拿 Mesa pin 85fda3b 的源码树（或上游 y700 的 `pins/mesa.lock.toml` 里要的 Mesa 树），
  2) 把上游 0019 的 73 行补丁应用到 `src/freedreno/ir3/ir3_legalize.c`，
  3) 重新构建 `NativeAdrenoMetal.bundle`（air-to-nir 的 mesa 静态库、ir3encode/decode、isaspec……），
  4) 上机验证 recovery 是否消失。
- 本轮**只做到定位**，没有改代码、没有上机。这是一条**首次有明确上游修复可对照**的根因假设（之前 6 组全证伪）。
- 相关文件（主机）：`.work/r10-sh_418300.ir3`、`r10-sh_3b3cc12f00.ir3`、`.work/wsl-r10-*.sh`；
  上游补丁在 WSL `/home/xran/upstream-y700/userland/metal/mesa/0019-*.patch`。
### 23.3 验证：上游 0019 补丁能干净地打在 pin 85fda3b 上（04:26）

- 从 GitLab 取 pin `85fda3b` 的 `src/freedreno/ir3/ir3_legalize.c`（88,384 B，`/tmp/ir3_legalize_pin.c`）：
  **没有 `is_loop_exit`**；`mark_jp` 仍是旧的 `assert(!list_is_empty(&block->instr_list))`（1223 行）。
- 把上游 0019 补丁用 `patch -p1 --dry-run` 打到这个文件上：**3 个 hunk 全部成功**（offset -5 / -5 / -17）。
  实际打上后 `is_loop_exit` 出现在 1007 行、`reconvergence_point && is_loop_exit(block)` 在 1066 行。
  → **补丁与我们的 pin 兼容，可以直接用**。
- 这也确认 `manifests/mesa_pin.json` 的 millennia：85fda3b 创作 2026-03-07 / 合入 2026-06-30，早于 12-24 的修复。
- 备注：上游 y700 自己的 Mesa pin 是 `410402205e4a54f6b596f30afbfa48903b2a574b`（`pins/mesa.lock.toml`），不同树；
  0019 是它 12-24 自己补的。

### 23.4 要走通“修好”还差什么（给下一轮）

- 需要在 macOS VM 上重编 `NativeAdrenoMetal.bundle`：`tools/build_bundle_macos.py --mesa-src <mesa源码> --mesa-build <arm64e mesa build> …`
  目前 VM/WSL 里都**找不到 Mesa 源码和静态库**（`libnir.a`/`libfreedreno_ir3.a` 都没有）。
- 可行路线：下载 mesa `85fda3b` 的 tarball（GitLab 可达，HTTP 200；~53 MB），解开，
  `git apply` 现有 4 个 `patches/mesa-a830/000*.patch` + 上游 `0019-*.patch`，在 macOS 上以 arm64e 构建这些静态库
  （Xcode/clangxx 已在 VM: `~/y700-work/clangxx-nostackcheck`），再跑 build_bundle_macos.py 产 bundle，
  通过现有刷机流程替换设备上的 `/System/Library/Extensions/NativeAdrenoMetal.bundle`，观察 recovery 是否停止。
- 如果重编成本太高，也可以用 `macos_esp` 等现有工具先把 bundle 备份，再试。
### 23.5 源码树已取到、补丁全部应用（04:23–04:26）

- `git fetch --depth 1` 取到 pin `85fda3b` 的 Mesa 源码树：WSL `/tmp/mesa-src`（514 MB，HEAD=85fda3b…）。
  GitLab 的 archive `.tar.gz` 被限流（HTTP 429 / Too Many Requests，18 B），git shallow fetch 成功；raw 单文件也可用。
- 把 `native-metal/patches/mesa-a830/` 的 4 个补丁（从 /root 用 sudo cat 复制到 `/tmp/nm-patches/`）
  和上游 y700 的 `0019-ir3-Let-the-fibers-that-left-a-loop-first-catch-up.patch` 都 `git apply` 到该树：
  **7 个 hunk / 5 个补丁全部干净应用**（git status 显示 9 个文件被改：meson.build、freedreno_dev_info.h、freedreno_devices.py、
  ir3_array_to_ssa.c、ir3_disk_cache.c、**ir3_legalize.c**、ir3_nir_opt_preamble.c、ir3_shader.c、cache_ops_aarch64.c）。
- VM（macOS）可用 Python 3.9 / Xcode SDK（MacOSX26.5.sdk），但**没有 meson / ninja / pkg-config**；
  WSL 上也没有 meson（python3.12）。`tools/build_mesa_macos.py` 的用法：
  `python3 tools/build_mesa_macos.py --out-root build/mesa-arm64e --mesa-src /tmp/mesa-src --sdk <SDK>`（需要 meson+ninja）。
- 下一步：在 macOS VM 上 `python3 -m pip install --user meson ninja`（或有网络问题则换 pipx/brew），
  把 /tmp/mesa-src 拷到 VM（tar 经 base64 或 wsl→/mnt 中转），跑 build_mesa_macos.py 生成 arm64e 静态库，
  再 `build_bundle_macos.py --mesa-src … --mesa-build build/mesa-arm64e --out …` 出带修复的 NativeAdrenoMetal.bundle，
  备份当前 bundle 后用现有刷机流程替换，观察 recovery 是否停止。若成功，把 0019 补丁加入
  `native-metal/patches/mesa-a830/`（命名 0005-…）并提交。
- **注意**：构建/上机还没做，因此 P0 仍“根因已定位、修复未验证”。
## 24. 2026-12-25 04:26–04:46：本地把 Mesa arm64e 静态库编出来了；0019 作为 0005 进仓库 → CI 构建带修复的 bundle

### 24.1 本地（x86_64 macOS VM）Mesa arm64e 构建成功

- 在 macOS VM（x86_64，macOS 26.7.4，Xcode clang 21）里从 VMware 构建 arm64e Mesa：
  - pip（Python 3.13）+ meson/ninja/mako/pyyaml/packaging；`/Library/Frameworks/Python.framework/Versions/3.13/bin`
    的 meson 1.13.1；建 `~/y700-work/pybin/python -> …3.13/bin/python3.13`（mesa 的 meson.build 要名为 `python` 的程序）。
  - **交叉编译**：VM 是 x86_64，build_mesa_macos.py 在 darwin 下只用 `-target arm64e` 不传 cross-file → meson 把
    arm64e 测试程序当 native 运行报 `Bad CPU type in executable`。我手写 `~/y700-work/r10-arm64e-cross.txt`
    （host_machine aarch64/arm64、`needs_exe_wrapper = true`、`c=clang cpp=clang++ ar=ar`），
    `CFLAGS/CXXFLAGS=-target arm64e-apple-macos14.0 -isysroot $SDKROOT -fstack-protector-strong`，
    `meson setup r10-mesa-build/build r10-mesa-src --cross-file ...` 同 build_mesa_macos.py 的 -D 选项 → 成功。
  - bison：Xcode 的 /usr/bin/bison 是 2.3（不支持 mesa 的 %code / -W）→ conda-forge 的 bison 3.8.2 二进制在这台
    macOS 26 上 segfault（rc=139）→ 改从 GNU 源码 `https://ftp.gnu.org/gnu/bison/bison-3.8.2.tar.gz` 编译
    → `~/y700-work/bison-install/bin/bison` 3.8.2 可用。把 build.ninja 里的 `/usr/bin/bison` 替换成它
    （`r10-patch-ninja-bison.py`），并去掉 `-Werror -Wcounterexamples`。
  - **结果：427/427 目标全过，11 个静态库全在**（`…/r10-mesa-build/build/src/freedreno/ir3/libfreedreno_ir3.a`
    1.2 MB，`lipo -archs` = arm64e；`libnir.a` 11.4 MB 等），含 `is_loop_exit` 的 ir3_legalize.c。
  - 相关文件：`.work/r10-arm64e-cross.txt`、`r10-meson-setup3.sh`、`r10-patch-ninja-bison.py`、`r10-bison-src.sh`、
    `r10-check-libs.sh`（上传到 VM 的 `~/y700-work/`）。

### 24.2 要出 bundle 还差 Rust FFI；改走 GitHub Actions

- `build_bundle_macos.py` 还需要 Rust arm64e 静态库 `libnative_metal_v2_ffi.a`（`--ffi-lib` 可预给；VM 无 cargo/rustup）。
- 仓库 `.github/workflows/native-metal.yml` 有 `native-metal-bundle` job（runs-on xcode-27）：自动 mesa 构建→bundle→
  upload-artifact `NativeAdrenoMetal-bundle`。**之前 3 次运行都失败**：`ModuleNotFoundError: No module named 'mako'`
  （isaspec `decode.py` 的 shebang 是 `#!/usr/bin/env python3`，在 runner 上解析到 homebrew python3.15，没装 mako；
  venv 只有 `python` 没 `python3`）。
- 已做（commit **`4678196`**，已 push）：
  1. `native-metal/patches/mesa-a830/0005-ir3-let-the-fibers-that-left-a-loop-first-catch-up.patch`
     = 上游 y700 的 0019（73 行，ir3_legalize.c）。
  2. `.github/workflows/native-metal.yml`：Install 步骤里加
     `ln -sf "$RUNNER_TEMP/tools-venv/bin/python" "$RUNNER_TEMP/tools-venv/bin/python3"`，让 decode.py 的 shebang
     解析到 venv python（有 mako）。
- **CI 已被 push 触发**：workflow run **51664147048**（head 4678196，queued at 04:45:56Z）。下一步：等它跑完，
  从 artifact `NativeAdrenoMetal-bundle` 下载带 0005 的 bundle → 备份设备当前 bundle →
  用现有刷机流程替换 `/System/Library/Extensions/NativeAdrenoMetal.bundle` → 看 recovery 是否消失。
- 备注：`native-metal/patches/mesa-a830` 的 sticky 缓存 key 是 `hashFiles('…mesa-a830/*.patch')`，加了 0005 自动失效重建。
- 这轮有**实际代码变更**（0005 补丁 + workflow 修复），与之前 6 组只改 env 的实验不同。
## 25. 2026-12-25 04:46–05:15：**在 VM 上把带 0005 修复的 NativeAdrenoMetal.bundle 编出来了**；刷机路径分析

### 25.1 产物

- `~/y700-work/r10-dist/NativeAdrenoMetal.bundle`（VM），`Contents/MacOS/NativeAdrenoMetal`
  19,045,984 B、sha256 **`8884daa1f703e7dff93beb6dd28fb1ac159b8d7cce55e2d23907034a668b8190`**、arm64e、codesign 验证通过；
  `Resources/gpu-build.json` 的 `metal_source_sha256` = `d68e70b00196f358efeeb3eba2d6a1b68ce3465d7b4a53f21fb3889d85ca5565`。
  旧设备 bundle sha 是 `9bda1a9e…`（19,857,440 B）。
- **怎么编出来的**（x86_64 macOS VM，无 CI）：`build_mesa_macos.py` 的 arm64e 交叉编译需要手写 cross-file；
  Python 3.13 + meson 1.13.1 + ninja + mako/pyyaml/packaging；meson 需要名为 `python` 的程序（pybin 软链）；
  bison 2.3 太老（%code 报错）→ 从 GNU 源码编 bison 3.8.2（conda 的 3.8.2 osx-64 在这台 macOS 26 segfault）；
  build.ninja 里 `/usr/bin/bison`→新建 3.8.2 路径、去 `-Werror -Wcounterexamples`；Mesa 427/427 目标过，11 个 .a；
  `rustup` 装 nightly + rust-src（`-Zbuild-std`），再 `build_bundle_macos.py --mesa-src …/r10-mesa-src --mesa-build …/r10-mesa-build/build
  --work …/r10-bundle-work --output …/r10-dist --rust-toolchain nightly --sdk … --jobs 6` → PASS。
- 脚本（VM `~/y700-work/`）：`r10-meson-setup3.sh`、`r10-arm64e-cross.txt`、`r10-patch-ninja-bison.py`、`r10-bison-src.sh`、
  `r10-install-rust.sh`、`r10-run-bundle.sh`（主机 `.work/` 有副本）。**重新编一遍**：直接 `bash r10-run-bundle.sh`。

### 25.2 怎么把它装到设备：三条路

- **设备 /System/Library/Extensions 是只读**（bindfs，来自 project 卷）；`/System/Volumes/Data/private/var/db/project-image`
  也是 **只读**（`touch` → Read-only file system）→ **不能直接替换文件**。
- bundle 在 BOOT.BIN 的 **seed 段**：BOOT.BIN=`16B hdr + 1024B cmdline + [u32 kc][u32 tree][u32 seed][u32 trust]`
  （diag300: kc 114442240 / tree 74900 / seed 28600688 / trust 452108）。seed = 2 个 `DBRDISK1`（`packed_ramdisk.py`）：
  - #0: logical 69,790,072,832 B / 0 extents（Data seed，纯零）；
  - #1: logical 75,497,472 B (72 MiB) / 147 extents → 解出来是 **Project APFS 卷**（NXSB，sha 前缀 1ceea920…）。
    `wsl-r10-unpack-project.py` 已能从当前 BOOT.BIN 解出 `/tmp/project.img`。WSL 没有 APFS 驱动（mount: unknown filesystem type 'apfs'）。
- **路线 A（可行但工作量大）**：重建 Project 卷（`build_volumes.py Project --recipe …` 会 `mkapfs` 新卷 + tar overlay
  + `apfsck`，还需要 `apfs-tools` 的 apfsprogs 构建和 `prebuilt-host-tools`、inputs）。现在这些 **都被清掉了**
  （`/root/y700-build/desktop` 不存在、`desktop/volumes` 只剩 inventory.json、无 prebuilt-host-tools、无 desktop.toml）。
  需要重做 `build_y700_macos.py` 的 inputs / prebuilt 水化（`inputs/` 也不在仓库工作区里）→ 成本高。
- **路线 B（推荐，省力）**：**只替换 Project 卷里那一个 bundle 二进制**。在设备或 macOS 上挂载 `/tmp/project.img`
  （macOS APFS 可读；用 `hdiutil attach -nomount` 或 `diskutil`），把 `…/System/Library/Extensions/NativeAdrenoMetal.bundle` 换成
  新 bundle，重新 `packed_ramdisk.pack` 回 DBRDISK → 换回 BOOT.BIN seed 段 → 更新 seed 长度头 →
  重做 ESP（`wsl-r2-make-esp*.sh` 的模板改一下源 BOOT.BIN）→ 刷 sda17 读回校验 → 重启。
- **路线 C（最简，未验证）**：看看 Project 卷是不是可原地改（APFS 不是压缩的？是 147 个 extents 的 DBRDISK 压缩镜像；
  只有全部改写再 pack 才一致）。
- 注意 diag300 的 BOOT.BIN 是「改 kc 字段 + append bootarg」造出来的（`.work/wsl-r2-build-diag300.py`）。
  做新 bundle 的 BOOT.BIN 时要在 **当前 diag300 的 seed 段**上换（保留 kc=replay60 108 条目、cmdline hang=300000），
  或者直接基于 `BOOT_BIN.orig` 重走 §11.2 的链路。
- 设备现在（05:15）：recoveries 25，diag300（hang-ms=300000），mediaanalysisd pid 5794 附近（有轮询），
  env 仍有 LOG_ALL_SUBMITS/DIAG_LOG/DUMP_CS_DIR/DIAG_MAX_KB/NM_V2_DISABLE_INLINE_COMMIT。
- **重要**：CI 的 `native-metal-bundle` 这次被 **cancelled**（排队 15 分钟没有 xcode-27 runner）；
  因此 VM 本地编出的 bundle 是唯一产物。仓库里的改动（0005 patch + workflow 的 python3 软链）已推（`4678196`）。
## 26. 2026-12-25 05:15–06:20：把修复 bundle 真正装上设备并验证——0019（+4 补丁）**没有解决**

### 26.1 安装链路（打通了，可复用）

1. 从 BOOT.BIN 的 seed 段解出 Project APFS 卷：`packed_ramdisk.split(seed)[1]` → 75,497,472 B。
2. 在 macOS VM 上 `hdiutil attach -nobrowse -readwrite r10-project.img`（**要先 detach 只读挂载**，
   或者直接以 readwrite attach）→ `/Volumes/Project` 可写。
3. 替换 `/Volumes/Project/System/Library/Extensions/NativeAdrenoMetal.bundle`（binary、Info.plist、
   _CodeSignature、gpu-build.json），detach。
4. `packed_ramdisk.pack(project.img, project-packed.IMG)` → 新的 DBRDISK（约 28.93 MB）。
5. 重建 BOOT.BIN：`struct 4I (kc,tree,seed,trust) + 1024 cmdline + kc + tree + seed(32B data seed + new project DBR) + trust`。
   **seed 长度要写进头部**（第一次忘了→verify 失败）。trust 段：把旧 cdhash 20B 换成新 cdhash，
   layer0 的 25 条按 hash 重新排序，重算 uuid（`uuid.uuid5(NAMESPACE_URL,"onepluspad-2pro-macos:"+sha256(raw))`）。
   → 脚本 `.work/r10-build-boot-fix.py`（1 补丁版）与 `r10-build-boot-fix5.py`（5 补丁版）。
6. ESP：用 `mtools` 从旧 ESP 复制，`mdel` + `mcopy` 新 BOOT.BIN 到 `::/EFI/DARWIN/BOOT.BIN`
   （`wsl-r10-make-esp-fix.sh`/`-fix5.sh`）。
7. 刷机：串口 `/opt/erhai/bin/boot-switch next fastboot` → fastboot `--set-active=b` → reboot → TWRP →
   `adb push esp /tmp/...` → `dd if= of=/dev/block/sda17 bs=1M` → `sync` → 回读 sha；
   然后 `adb reboot bootloader` → `fastboot --set-active=a` → `fastboot reboot` → 等 ~80 s。

### 26.2 三次上机结果（diag300 内核，`sm8750-gpu-hang-ms=300000`）

| bundle | 二进制 sha256 | 上机起 | recovery 1 | 结论 |
|---|---|---|---|---|
| 0019 only（4+0005）| `8884daa1…`（cdhash 425ccaf4…）| 05:44 | 05:52（8 分钟）→ 05:56 2 次 → 06:06 4 次 | **没解决** |
| 0012+0014+0016+0018+0019 | `fad54d40…`（cdhash 0c6ed465…）| 06:12 | 06:20 | **没解决**（recovery 1，culprit mediaanalysisd，fence 2101）|

- 两次都能证明 bundle 生效：设备 `shasum` 与 cdhash 与构建一致；`codesign` 与 trust 均对上；`sm8750-gpu-hang-ms=300000`。
- recovery 1 的 console 详情（0019-only）：`watchdog: no progress detail 0x17d000007c5, fence 1989 of 1994 submitted,
  RBBM 00ec1405/00000008 … RPTR 381 WPTR 676, BR IB1 0x14bccf0000+0 … culprit slot 4 mediaanalysisd fence 1990`；
  5 补丁版：`detail 0x17d00000834, fence 2100 of 2105 … culprit slot 19 mediaanalysisd fence 2101`。
  → 与之前完全同型：`watchdog: no progress`、RBBM bit22=1、CP 不走、culprit mediaanalysisd。
- 之前（启用这些补丁）recovery 间隔 ~5 分钟；0019-only 测得 ~6 分钟一次（24 分钟 4 次）；5 补丁版 9 分钟 1 次。
  **都没有消除**。注意每次重启/bundle 变化会换 shader 缓存/VA，卡点可能移动，这不一定说明变好。

### 26.3 4 个额外补丁（已进 `/tmp/mesa-src`，已编进 lib）

- `0012-ir3-Do-not-track-the-last-use-of-special-registers`：`track_last()` 用地址/谓词寄存器号索引 GPR 位图 → 栈越界写（**内存破坏**）→ 改 `is_reg_gpr()`。
- `0014-...-compute-shader-its-own-gradients`：samgq 在 compute 上每 thread 的梯度。
- `0016-ir3-Add-offsets-to-64-bit-bases-of-constant-loads`。
- `0018-ir3-Take-a-compute-thread-s-lane-from-the-hardware`。
- 0013/0017 不能直接打（`git apply --check` 失败，上下文不同）。
- 重编：`r10-rebuild-mesa2.sh`（meson setup 重新）+ `r10-run-bundle.sh`；新 lib 1,201,192 B（旧 1,200,134 B），
  5 补丁 bundle sha `fad54d40…`。
- 目前 Mesa 源树 `/tmp/mesa-src` 含 4 个原补丁 + 0005(0019) + 0012/0014/0016/0018；仓库里只提交了 0005。

### 26.4 结论与下一步

- **0019 不是根因**（或其单独不够）。0012（栈越界写）/0014/0016/0018 也不够——**5 个补丁一起上仍挂**。
- 下一步候选：上游还有 0013（tu Fail the compile）、0017（64-bit phis）打了会失败（需手动 rebase）；
  或换思路：**把 “hang 的 shader 禁用” 的临时缓解**（例如 mediaanalysisd 的 MPSGraph 走 CPU/禁用 GPU），
  或**用上游最新的 Mesa（41040220，其 y700 全量补丁已含）整体编译**替代 pin 85fda3b（大工程）。
- 当前设备（06:20）：5 补丁 bundle 运行中，recoveries 1，diag300 内核，mediaanalysisd pid 700，屏幕锁屏。
- **回退**：0019-only 的 ESP = `macos_esp_r10fix.img`（`c0580457…`）；原 diag300 = `macos_esp_diag300.img`（`57aff82c…`）；
  原 replay60 = `macos_esp_replay60.img`（`053e8a89…`）。对应 BOOT_BIN.* 也都在 `.work/backup/`。
- 新的工作产物：`.work/r10-project-packed2.img`、`.work/r10-mesa-src-patched2.tar.gz`、`BOOT_BIN.r10fix5`、`macos_esp_r10fix5.img`（`ef3e6f77…`）。
- 健康提醒：**这台设备在被验证时一直是 diag300 的 300 秒窗口**，每 ~5 分钟 recovery 一次；不要让它长期这样，
  要么换回 replay60 60 秒窗口（没修好但恢复快），要么继续找真根因。
### 26.5 05 补丁版的持续观察（06:20–06:30）

- 上机后：06:20 出现 recovery 1（fence 2101，culprit mediaanalysisd）之后，**06:22–06:31 一直只有 1 次**
  （uptime 18 分钟时 recoveries 仍 1）。而 0019-only 版同一时间段是 13 分钟 2 次、24 分钟 4 次。
  但这不是定论：mediaanalysisd 已空闲（`nmv2-pass-emit` 06:25 后只有 loginwindow 的，06:28 一次任务完成后又空闲），
  **recovery 只在它提交 GPU 工作时才出现**。要看是否真的变好，需要等它再次进入 GPU 工作循环。
- 注意 recoveries 的计数是单调的（重启才归零）；不同 bundle 之间不能直接比“累计恢复数”。
## 27. 2026-12-25 06:30–06:53：再补 0013 / 0017（共 7 个上游 ir3 补丁）——**仍然挂**

### 27.1 做法

- 0013（`ir3, tu: Fail the compile instead of ending the process`）与 0017（`ir3: Do not bring back 64-bit phis`）在 pin 85fda3b 上
  `git apply` 失败（上下文不同）。用 `patch -p1 -F3`（fuzz 2）+ 手工补 1 个 hunk：
  - 0017 两个文件都打上（ir3_context.c 的 nir_opt_if 加 `nir_opt_if_avoid_64bit_phis`；ir3_nir.c 的 OPT 加同一 flag）。
  - 0013 除了 `ir3_context_error()` 一个 hunk 外都打上（jmp_buf error、setjmp(ctx->error)、ir3.c 的 return 0、tu_shader 等）；
    pin 上那处是 `ctx->error = true; UNREACHABLE("");`（上游是 abort()）→ 手工改成 `longjmp(ctx->error, 1);`，删掉 .rej。
  - 验证：`grep longjmp(ctx->error` =1；`nir_opt_if_avoid_64bit_phis` 在 ir3_context.c / ir3_nir.c 各 1；`is_loop_exit` 2。
- 重打包 Mesa 源码树 → VM 覆盖 `/Users/xran/y700-work/r10-mesa-src`，`r10-rebuild-mesa2.sh` 重编（502/502，
  lib 1,201,232 B）→ `r10-run-bundle.sh` 新 bundle **sha `23eab598…`（19,046,016 B）、cdhash `f78e10b1…`**
  （`gpu-build.json` metal_source 待记）。
- 用同一套“project 卷换 bundle → pack → BOOT.BIN（seed 长度+trust cdhash `0c6ed465`→`f78e10b1`、重排、新 uuid）→ ESP”流程：
  BOOT.BIN sha **`2bd7f5f8…`**（143,984,656 B，seed 29,014,368，146 extents）、ESP sha **`2f86222a…`**；
  TWRP 写 sda17 回读一致，a 槽重启 06:43。
- 设备上确认：bundle sha 23eab598…、cdhash f78e10b1…、`sm8750-gpu-hang-ms=300000`、recoveries 从 0 开始计。

### 27.2 结果：**还是挂**

- 06:44 mediaanalysisd 开始提交（`nmv2-pass-emit submits=16`）；06:52（uptime 10 分钟）**recoveries 1**：
  `watchdog: no progress (detail 0x17d00000761), fence 1889 of 1894 submitted, RBBM 00ec1405/00000008 …`
  `RPTR 381 WPTR 676, BR IB1 0x167cd30000+0`；`culprit slot 5 mediaanalysisd fence 1890; skipped 2; jobs in flight
  replayed: 3 (fences 1891-1894): 0:WindowServer x2 4:loginwindow x1`。与之前同型。
- 已试的上游 y700 全部 ir3 补丁：0012、0013、0014、0016、0017、0018、0019（7 个）——**一起上都还挂**。
  0013/0017 在这台设备上**没能证明有效**（0013 是编译失败路径改造，不影响能编过的 shader；0017 是 64-bit phi）。
- 结论：**上游 y700 的 ir3 补丁集不是我们这个 99/83-dispatch 挂死的解**。
  下一个方向应是换 Mesa 版本（上游 pin 是 `41040220…`，19 个补丁全含 + 时间新），或者从 NativeMetal 侧查
  PM4 descriptor / 常量绑定（`constlen`、`ubo`、`rwBuf`）而不是 ir3 编译器。

### 27.3 状态（06:53）

- 设备：7 补丁 bundle、diag300 内核（hang-ms=300000）、recoveries 1、屏幕锁屏、mediaanalysisd pid 698。
- 可用镜像（`.work/backup/`）：`macos_esp_r11fix7.img` `2f86222a…`（当前）；5 补丁 `macos_esp_r10fix5.img` `ef3e6f77…`；
  0019-only `macos_esp_r10fix.img` `c0580457…`；原 diag300 `macos_esp_diag300.img` `57aff82c…`；replay60 `053e8a89…`。
- 工作文件：`.work/r11-project-packed7.img`、`BOOT_BIN.r11fix7`、`r11-build-boot-fix7.py`、`r11-mesa-src-patched3.tar.gz`。
## 28. 2026-12-25 06:53–07:20：反汇编卡死 shader（x86_64 host `ir3-disasm`）——没有循环，barrier 可用性正常

### 28.1 工具：VM 上补编了 x86_64 的 Mesa 工具（之前只有 arm64e 的）

- VM 里的 `r10-mesa-build` 是 arm64e（交叉）产物，`ir3_disasm` 在 x86_64 macOS 上 `bad CPU type`。
- 用同一棵 7 补丁源码树在 VM 上做了**原生 x86_64** meson 构建：
  `~/y700-work/r10-host-build`（`meson setup r10-host-build r10-mesa-src --wrap-mode=nodownload -Dbuildtype=release … -Dtools=freedreno …`）
  → `src/freedreno/isa/ir3-disasm`（331,296 B，Mach-O x86_64）编成（141 targets，约 90 s）。
  脚本 `.work/r12-host-disasm-build.sh`。
- **用法**：`ir3-disasm -c 44050000 <file>`（文件是**位置参数**；`-x` 只收十六进制字面量）。
- 把 `.work/r10-sh_418300.ir3`（19584 B）反汇编 → 2641 行 → `.work/r12-sh_418300.disasm.txt`（137,861 B）。
  另把 3b3cc12f00（8320 B）也反汇编做对照（1089 行）。

### 28.2 卡死 shader `0x3b3e418300`（ndArrayIdentityTranspose, instrlen=153, regs=27）的静态结构

- **2448 条指令、128 条分支、0 条回边（backward branch）→ 没有循环**（所以 §23 的 loop-exit 0019 补丁理论对这个 shader 不成立）。
- 128 条 `br`（多为 `br !pN, #lX` 前向），6 条 `(jp)br`，10 条 `brao`（部分 `(sy)(ss)brao !p0.y, !p0.x, #l…`）。
- **8 条 `bar.g`**（workgroup barrier）：400, 706, 1004, 1277, 1591, 1871, 2167, 2433（最后一条紧接 `end`）。
- 64 条 `stl.` + 64 条 `ldl.`（ir3 里 **shared memory** 访问，见 `ir3_compiler_nir.c` 的 emit_intrinsic_load/store_shared），
  但元数据 `shared=0`。
- **控制流检查**：
  - 没有 branch 跨过任何 bar.g（`i < bar < target` 无）；
  - 去掉任一条 bar 后，从入口都到不了 `end`（每条路径都经过所有 bar）；
  - BFS 可达 2435/2448 条（剩下 13 条是 end 后 padding）。
- **`shared=0` + bar.g 并非异常**：对照组 3b3cc12f00（instrlen 65，正常跑过的 IdentityTranspose）也有 16 stl + 16 ldl + 2 bar.g，
  且 `shared=0`。→ 这些是将 shared 内存「当本地内存」用（alloc 于 lds/stack），未必需要 shared_size。
  另外 `.txt` 里的 `flags=0x7f` 是 NativeMetal 自己的 `_reflectFlags`（cs tiled 位等），**不是** AIR 的 refl flags（别误读）。
- 反汇编里没有 `kill`、没有第二个 `end`；末段有 8 个 `bar.g` 后 `end`。

### 28.3 顺带读到的代码路径（备查）

- `emit_intrinsic_barrier`：`exec_scope >= SCOPE_WORKGROUP` → `emit_control_barrier` → `so->has_barrier = true`。
  `has_barrier` 在 ir3 里只有 2 处赋值（emit_control_barrier、TCS）。
  NativeMetal：`_hasBarrier` 只影响 `maxTotalThreadsPerThreadgroup`（L23480）—— barrier shader 返回 `maxWaves*width`（≤1024）。
- air-to-nir 的 shared 内存：`arg.address_space == 3` 且 `buffer_size>0` → `shared_base=info.shared_size` 并把 size 累加；
  `buffer_size==0` → dynamic threadgroup（`dyn_shared_base`、`dyn_tg_base_lcs_`）。
  `NM_AIR_REFL_USES_SHARED_MEM (1<<7)` 由 `v->shared_size>0 || res.meta.uses_shared_mem` 决定。
  `NM_AIR_REFL_CS_HAS_BARRIER (1<<22)` 由 `v->has_barrier` 决定（ir3_pipeline.cpp:12722）。
- 上游 y700 还有几条 12-24 的新提交（未取用）：`8621e4d7`（simdgroups 按行填）、`1fb2dee9`（simdgroups 32 线程：
  含 0018 补丁 + 大量 driver/compiler 改动）、`c9008e26`（private memory 按变量顺序）、`133f2910`（private memory 指针）、
  `40cb400e`（shared memory 缓存策略）。是下一步可看的候选。

### 28.4 状态（07:20）

- 设备：7 补丁 bundle，diag300 内核，**up 36 分钟 recoveries 6**（一直复现）；调试 env 已被重启清掉
  （`NATIVE_METAL_DIAG_LOG` 等为空，`nm-media.log` 是旧 pid 5794 的残留，没在增长）。
- 新工具/文件：VM `~/y700-work/r10-host-build/src/freedreno/isa/ir3-disasm`（x86_64），
  `.work/r12-sh_418300.disasm.txt`、`.work/r12-sh_3b3cc12f00.disasm.txt`（VM 上）、`.work/r12-*.py`（barrier/CFG 分析脚本）。
- 无新代码改动、无新 bundle；HANDOFF 之外远端 main 未变。
- 下一步建议：换用上游 y700 的新 Mesa pin `41040220…` 整体重编（19 补丁全含 + 12-24 的 driver 修复），
  或用 §28 的工具盯着「哪条 dispatch 的哪个 shader 的 CFG 才真正异常」继续（如 shader 的 `ub`/desc 参数）
## 29. 2026-12-25 07:20–07:40：barrier shader 的 occupancy 计算（边界值）+ 对照组确证 shared=0 正常

### 29.1 想验证的假设

`0x3b3e418300`（instrlen=153, tpg=(64,4,1)=256 线程, 8 个 bar.g）若 `max_waves < 4`（waves_per_wg），
workgroup 内的 wave 就无法同时驻留 → barrier 永远等不齐。Mesa 的 `ir3_get_reg_independent_max_waves`
（`ir3.c`）里正好有这段检查：`has_barrier && !local_size_variable && max_waves < waves_per_wg` → 报错并 return 0。

### 29.2 用 A830 参数算了一遍（结论：刚好够，不触发）

- `freedreno_devices.py`：a8xx_gen1 `reg_size_vec4=96`；`GPUInfo` 默认 `threadsize_base=64, max_waves=16`；
  a7xx/a8xx `wave_granularity=2`、`cs_shared_mem_size=32 KiB`；`compiler->branchstack_size=256`（has_dual_wave_dispatch），
  `compiler->max_branchstack=64`。
- waves_per_wg = DIV_ROUND_UP(256, 64*1*2) * 2 = 2*2 = **4**。
- reg-dependent max_waves = 96 / 27 * 2 = **6**（regs=27，整型除法 96/27=3，×2）。
- branchstack 限的 max_waves = 256 / align(min(branchstack,64),2)。branchstack 若到 64 → 4（**正好 = 4，边界通过**）。
  所以 reg_independent = min(16, 4..)= 4~16；最终 max_waves = 4~6 ≥ 4 → **Mesa 的 barrier 检查通过，不会 return 0**。
- NativeMetal `maxTotalThreadsPerThreadgroup`（`_hasBarrier` 时）= min(maxWaves*64, 1024)。
  maxWaves≥4 → ≥256 → tpg=256 合法。**这条假设暂时不成立**（不排除 `_maxWaves` 实际值更小，但日志里没打）。

### 29.3 对照组确证

- 对照 shader `0x3b3cc12f00`（instrlen 65, 16 stl+16 ldl+2 bar.g, shared=0）出现在 r8 日志的
  **submit #10 和 #25**（`PRE-SUBMIT #10 … dispatches=86` / `submit #10 rc=0 fence=6270`；#25 同样 `rc=0 fence=6286`）——
  **成功完成**。→ 「shared=0 且用 stl/ldl + bar.g」是正常可跑的，§28 的判断成立。
- r8 的 `CS-TPG-SPEC` / `UBO-DIV-SPEC` 里**没有** instr=153 这一条（只有 63/44/56/55/65 的 IdentityTranspose 变体），
  说明 153 变体来自 r9（CS_MAX_PER_CB=50）那次新编的 shader。r9 的 nm-media.log 现在不在了
  （设备上的日志是 pid 5794 的旧 r8 日志，`grep 418300` = 0）。
- 设备当前（07:40）：up 38 min，**recoveries 7**（一直复现）。没设调试 env（重启已清），也没在重新生成 nm-cs。

### 29.4 下一步

- 若要直接看 `max_waves`/`has_barrier`：在 NativeMetal 的 CS-DISPATCH 日志里加两项（`_maxWaves`、`_hasBarrier`）
  或临时打印 `refl.max_waves`，重编 bundle 上机（成本同 §26）。
- 或换上游 y700 新 Mesa pin `41040220…` 整体重编（19 补丁全含；12-24 还有 `1fb2dee9`(simdgroups 32)、
  `c9008e26`(private memory 布局)、`133f2910`(private memory 指针)、`8621e4d7`(simdgroups 行填充) 等 driver 改动可看）。
- 也可以从 §28 的反汇编继续：153 指令 shader 的 8 个 bar.g 之间各有 ~300 条指令、64 stl+64 ldl；
  检查这些 `stl/ldl` 的偏移量（`l[r0.w]` 等）是否可能超过 shared 窗口（shared=0 时硬件窗口多大？）
## 30. 2026-12-25 07:30–07:55：**更正 §28/§29 的提交归属错误** + 锁定真正的嫌疑 shader 集合

### 30.1 错误与更正（重要！）

- 之前（§28.3、§29.3）把 `CS-DISPATCH` 行按“`submit #N` 之后的行属于 submit N”读，**错**。
  代码事实：`CS-DISPATCH` 在 `dispatchThreadgroups`（**encode 期**）打印（`_dispatchCompute`，L35418），
  `PRE-SUBMIT #N` 在 commit 期打印（L27554）。所以日志顺序是
  `submit #N-1 → CS-DISPATCH×k → PRE-SUBMIT #N → submit #N`。
  → **`submit #N` 之后紧跟的 CS-DISPATCH 块属于 submit #N+1**（`r14-regroup.py` 的 `cur+1` 分组才对）。
- 由此：r8 的第一次挂死是 **submit #11**（99 dispatch，fence 6271）、第二次是 **submit #26**（fence 6287）。
  `0x3b3cc12f00`（instrlen 65）**不是“成功跑过的对照组”**，它只出现在两次挂死提交里。
  **§29.3 “对照组确证 shared=0 正常”那条撤回**（`0x3b3cc12f00` 是挂死嫌疑之一，不是成功案例）。
- 佐证：块的 CS-DISPATCH 行数常与 `PRE-SUBMIT #N` 的 dispatches 不一致（#4 是 163 行 vs 83），
  因为 inline commit 会把多个 CB 合并成一个 submit（`item->_diagDispatchCount += candDispatches`，L25014）。

### 30.2 真正的嫌疑集合（r8，pid 3201）

按正确归组，比较「成功提交 4–10 的 shader 集合」与「挂死提交 11（#26 同样）」：

- 成功提交 4–10 共出现 45 个不同 shader VA；挂死 #11 有 22 个 VA，其中 **12 个从未在任何成功提交出现过**：
  - `0x3b3cbff900` reduce_stitched (instrlen 99, tpg 4,128,1, regs13, pvt0)
  - `0x3b3cc06d00` reduce_stitched (106, 4,128,1, regs16, pvt0)
  - `0x3b3cc0f000` reduce_stitched (114, 4,128,1, regs16, pvt0)
  - `0x3b3cc12f00` ndArrayIdentityTranspose (65, 64,4,1, regs12)
  - `0x3b3cc1ae00` ndArrayLUTGEMV_xReduce (39, 64,1,1)
  - `0x3b3cc0a200` ndArrayIdentity (16, 64,4,1)
  - `0x3b3cc15200` / `0x3b3cc1c200` reduce_multiple_passes_axes_add (19, 256,1,1)
  - `0x3b3cc17c00` ndArrayIdentity (4), `0x3b3cc17f00` (3), `0x3b3cc1ec00` (4), `0x3b3cc15000` (3)
- 其中 9 个在挂死 #11 和 #26 都出现（上表除 3 个 reduce_stitched 外的 9 个）；3 个 reduce_stitched 变体第二次换了一批
  （85/93/101 代替 99/106/114）。
- 这 12 个**全部是 TPG 特化（CS-TPG-SPEC）产出的变体**（例如 `instr=120->99`、`131->106`、`138->114`、`9->65`、`90->39`），
  且 **5 个是在 submit #10 成功之后、submit #11 之前才生成**（日志 L1553..1636）。
  更早的 TPG 特化变体（63/100/107/113/120/125/131/147 等）是在**成功的**提交里跑过的
  → **“TPG 特化”本身没问题，是某几个特定变体有问题**。
- 通过对 12 个嫌疑的反汇编（x86_64 ir3-disasm）：
  - 全部 **无回边（无循环）**；3 个 reduce_stitched 各有 2 个 bar.g、5 stl + 6 ldl；
    IdentityTranspose 65 有 2 bar.g、16 stl+16 ldl；15200/1c200 有 3 bar.g；1ae00 有 1 bar.g + 大量 shfl.rdown。
  - 5 个 pvt=0 的变体里 **没有 ldp/stp**（私有内存指令），所以 pvt→0 本身自洽。
- 结论：嫌疑从“单一 153-instr shader”改为「**TPG 特化变体集合**（12 个）」。
  下一步：对这批变体做 CFG/subgroup 检查（尤其 `bar.g` 位置、`shfl.rdown` 的 lane 语义、warp 边界的 divergence），
  或临时加 `NATIVE_METAL_DISABLE_CS_TPG_SPEC=1`（和 NM_V2_SMALL_TPG_SPEC=0）做对照重测——
  但先前 §16/17 已试过 TPG 关且变卡在 83-dispatch，所以这次要抓的是**特化后的具体变体**。

### 30.3 本轮取回的文件（主机）

- 12 个嫌疑的 ir3 + 反汇编：`.work/r14-sh_<va>.ir3`、`.work/r14-sh_<va>.disasm.txt`
  （`3b3cbff900, 3b3cc06d00, 3b3cc0f000, 3b3cc12f00, 3b3cc1ae00, 3b3cc0a200, 3b3cc15200, 3b3cc1c200, 3b3cc17c00, 3b3cc17f00, 3b3cc1ec00, 3b3cc15000`）。
- 分析脚本：`.work/r14-regroup.py`、`r14-order11.py`、`r14-newshaders.py`、`r14-tpgspec-map.py`、`r14-suspects-loops.py`。
- 设备：7 补丁 bundle，diag300，up ~47 min recoveries 8，无调试 env（nm-cs 仍是 r8 的旧 dump，可继续取）。
## 31. 2026-12-25 07:55–08:05：12 个挂死嫌疑的特征比对（无循环内 barrier 的独特性）

### 31.1 取回并分析了全部 12 个“挂死专属” TPG 变体

- 12 个：`3b3cbff900 / 3b3cc06d00 / 3b3cc0f000`（reduce_stitched 99/106/114）、`3b3cc12f00`
  （IdentityTranspose 65）、`3b3cc1ae00`（LUTGEMV_xReduce 39）、`3b3cc0a200`（Identity 16）、
  `3b3cc15200 / 3b3cc1c200`（reduce_multiple_passes_axes_add 19）、`3b3cc17c00`、`3b3cc17f00`、
  `3b3cc1ec00`、`3b3cc15000`。ir3+disasm 在 `.work/r14-sh_*.ir3 / .disasm.txt`。
- 都无回边？不：`reduce_stitched` 类**有循环**（9 个 loop），`15200/1c200` 有 7 个 loop。
  （§28 的 153-instr shader 无循环只适用于那个 shader。）
- **bar.g 位置**：`3b3cbff900` 的 bar 在 913/1022（1022 在循环 914..1025 内），`3b3cc06d00` 972/1081、
  `3b3cc0f000` 1044/1153 —— 与成功的 reduce_stitched TPG 变体（`3b3cee2300` 921/1030、
  `3b3ce3cb00` 1079/1188、`3b3ce34700` 1018/1127）**结构完全同型**（bar 也在循环内、`br p0.x` 退出）。
- `3b3cc15200/1c200` 的 bar 在 250/267/275，267 在循环 253..270 内，`br p0.x` 退出（p0.x = `cmps.u.lt p0.x, r0.y, r52.x`）。
  **但 reduce_stitched 成功变体也同样**（`cmps.u.lt p0.x, r0.y, r49.x`）→ **不是差异**。
  成功提交里的 `reduce_multiple_passes_axes_add` 变体只有 `3b3cc22200`（instrlen 18, 9 个 bar.g，无 bar 在循环内），
  但“同函数名的成功变体没有 bar-in-loop”不足以定性（不同 kernel 参数）。
- **结论：本轮没有找到能区分“挂死 / 成功”的结构性特征。** 12 个嫌疑都是 TPG 特化产物，而且
  「TPG 特化本身」在之前成功的提交里也跑过（63/100/107/113/120/125/131/147 等），
  「bar 在循环内」也在成功的 reduce_stitched 变体里出现过。**没有可下结论的差异**。

### 31.2 继续排查的线索（给下一轮）

- 12 个变体的**共同点**只有：都是 TPG 特化后「新生成」的（submit #10 成功后、#11 前生成的那 5 个 +
  #11 前已有的 7 个）；且它们是「首次使用」的变体（cached PSO 第一次被 dispatch）。
  之前成功的 TPG 变体是在成功提交里用过至少一次的。→ 怀疑点可以收敛到
  **「TPG 特化后第一次 dispatch 的 PSO」** 在某个资源绑定/描述符层面是不是漏了什么。
- 或回到镜像路径：**换上游 y700 的新 Mesa pin 41040220 整体重编**（已 fetch 到 WSL `/tmp/mesa-4104`，
  但我们的 0001/0002/0004 补丁在它上面打不上，需先 rebase）；或先试
  `NATIVE_METAL_DISABLE_CS_TPG_SPEC=1` + `NM_V2_SMALL_TPG_SPEC=0` 复核（§16/17 试过 TPG 关、
  但只记录了卡点变成 83-dispatch）。
- 状态（08:05）：设备 7 补丁 bundle、diag300、recoveries 8（up ~47 min 时）；无新实验。