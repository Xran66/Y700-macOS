# 重新编译 Sm8750Gpu 内核 kext（NativeMetal 诊断 / 修复）

Y700 的 `Sm8750Gpu.kext` 平时取自上游 v0.14.0 的预编译对象；但只要要改
`y700-macos/drivers/soc/gpu/Sm8750Gpu/**` 里的源码（例如 `adreno830/NativeAdrenoPublish.cpp`
里的 GPU fault 诊断，或 A830 驱动修复），就需要在本机重编 kext 并重新链接内核集合。
本目录给出已经在 2026-12-24 验证过的配方。

`compile_sm8750gpu.sh` 里的编译选项是从 XNU 构建树（`tools/build-support/drivers.py`
所用配方）逐项抄下来的，**不要删改其中两组选项**：

- `-DXNU_TARGET_OS_OSX -DXNU_PLATFORM_MacOSX`：缺了会被当作 iOS 平台编译，
  `OSMetaClass.h` 的 `APPLE_KEXT_VTABLE_PADDING` 槽位数与预编译对象不一致，
  内核一启动（GPU 初始化）就 panic。
- `-fptrauth-calls -fptrauth-function-pointer-type-discrimination`：缺了函数指针调用会编成
  `blraaz x8`（无类型判别器），而预编译对象是 `mov x17,#<disc>; blraa x8,x17`，
  表现为启动到 WindowServer 启动进程时 PAC 认证失败崩溃。

## 前置

- `xnu-src`：`python3 y700-macos/tools/xnu-tree sync <dir>` 拉出的 pinned 树
  （`xnu-12377.121.6` + 162 个补丁）；同时作为 `-I` 头文件来源。
- SDK：`Y700-macOS/inputs/MacOSX26.1.sdk`（或你手上的同版本 SDK）。
- Docker 镜像 `erhai-macos-build:72bd104aabefd5bd`（即
  `ghcr.io/yzddmr6/erhai-macos-build:72bd104aabefd5bd`，自带 llvm-21 与
  `/opt/apple-toolchain`）。
- 构建根目录 `/root/y700-build`（内部脚本写死 `/build/...`；建议 `ln -sfn /root/y700-build /build`），
  其中 `native-kexts/Sm8750Gpu/` 存放预编译对象、`objects.json` 和 `coalesced/`。

## 1. 编译单个对象

```sh
KB=$PWD/y700_nativemetal/kext
docker run --rm \
  -v "$PWD/y700-macos":/project \
  -v /path/to/xnu-src:/xnu \
  -v /path/to/Y700-macOS/inputs/MacOSX26.1.sdk:/macos-sdk \
  -v "$KB":/kb \
  -v /tmp/kext-out:/out \
  -w /project \
  erhai-macos-build:72bd104aabefd5bd \
  bash /kb/compile_sm8750gpu.sh drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoPublish.cpp /out/NativeAdrenoPublish.o
```

脚本第一次运行会把 5 个跨目录头（`Sm8750SmmuLock.h`/`DramStage1.h`/`LogLine.h`/
`FrameTrace.h`/`DisplayHold.h`）和由 `drivers/soc/wifi/board-header.py` 生成的
`ErhaiWifiBoard.h` 放到 `/kb/include`，与 `drivers.py:stage_common_headers()` 一致。

改动了哪些源就编哪些，下面三个文件互相依赖，建议一起重编：

- `adreno830/NativeAdrenoPublish.cpp`（fault detail / hang snapshot 文本）
- `adreno830/Adreno830Start.cpp`（`noteFaultDetail` 取样）
- `adreno830/A830Smmu.h`（`A830SmmuFaultLines` 等常量，被前两者包含）

校验：与现有预编译对象对比 `llvm-nm --defined-only -g`，全局符号列表和数量应完全一致
（2026-12-24 实测 `NativeAdrenoPublish.o` 105 个全局符号、252160 字节，与本脚本产物一致）。

```sh
docker run --rm -v /tmp/kext-out:/out -v /root/y700-build:/b \
  erhai-macos-build:72bd104aabefd5bd \
  bash -c 'for f in /out/NativeAdrenoPublish.o /b/native-kexts/Sm8750Gpu/NativeAdrenoPublish.o; do \
    /usr/lib/llvm-21/bin/llvm-nm --defined-only -g "$f" | md5sum; done'
```

## 2. 放回构建根并做 weak 合并

先备份被覆盖的旧对象，再把新 `.o` 放到 `/root/y700-build/native-kexts/Sm8750Gpu/`，
然后跑 weak 合并（Sm8750Gpu 大量使用 weak 默认实现，KC 的原生链接器自行处理会
出现状态分裂）：

```sh
G=/root/y700-build/native-kexts/Sm8750Gpu
sudo cp -a "$G" "$G.bak-$(date +%s)"
sudo cp /tmp/kext-out/*.o "$G/"

# 旧 coalesced 目录先改名保留（coalesce-weak 不允许原地覆盖输入；
# 这里输入用 $G/objects.json，输出写到 $G/coalesced/）
sudo mv "$G/coalesced" "$G/coalesced.prev-$(date +%s)"
sudo python3 y700-macos/tools/build-support/coalesce-weak.py "$G/objects.json" "$G/coalesced"
# coalesce-weak 写出的是 resolve 后的绝对路径，而驱动描述符里统一用 /build/...（/build 是
# /root/y700-build 的符号链接）。把路径 sed 回 /build 前缀，与既有 kernelcollection-persistent
# 的 natives 描述一致：
sudo sed -i 's#/root/y700-build#/build#g' "$G/coalesced/objects.json"
```

（`coalesced/objects.json` 保持「对象在 coalesced/、路径以 `/build/` 开头」这一既有约定，
`collection.py --persistent-data` 会沿用它。）


## 3. 重新链接内核集合与打包

```sh
sudo python3 y700-macos/tools/build-support/collection.py /root/y700-build --persistent-data
# 约 2 分钟，更新 /root/y700-build/kernelcollection-persistent.bin

python3 y700_nativemetal/build_image.py --bundle /path/to/NativeAdrenoMetal.bundle
# 产出 y700_nativemetal/candidate/{BOOT.BIN,esp-nativemetal.sparse,boot-elden-v4.img,...}
```

内核集合打在 `BOOT.BIN` 里，所以只刷 `macos_esp` 即可让新 kext 生效，`boot_a/boot_b`
的 `boot-elden-v4.img` 不必重刷。

## 4. 刷机与观察

```sh
# 设备在系统里时：root shell 执行 boot-switch next fastboot（或串口 erhai> 控制台 reset fastboot）
fastboot flash macos_esp y700_nativemetal/candidate/esp-nativemetal.sparse
fastboot reboot
```

观察日志用串口内核 console `/dev/ttyACM0`（文本流，9600 8N1）；`/dev/ttyACM1` 是 root shell
（同样是 9600，注意发命令前先发 Ctrl-C 清掉残留行）。不要在设备 shell 里跑 `dmesg`：
它在该内核上会阻塞整个 shell。`/usr/bin/log show` 对 Sm8750Gpu 的 os_log 会出现
`<decode: mismatch ...>` 且很慢，内核诊断信息以 console 为准。
