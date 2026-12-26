# Y700 `boot.img`（`boot-elden-v4.img`）打包说明

`boot_a` / `boot_b` 刷的是 **elden 风格的 boot 镜像**：4096 字节 Android boot 头（字段按
v3 排布，但把 `header_size` 写成 1584、`header_version` 写成 4、末尾 1580 处补
`signature_size = 0`）+ 裸的 standalone 内核（arm64 Linux Image 头 + Stage0 + UEFI
BootShim），按 4096 对齐，**没有 AVB footer**。

当前已验证产物（`y700_nativemetal/candidate/boot-elden-v4.img`）：

| 项 | 值 |
| --- | --- |
| 文件大小 | `4,898,816` 字节（4 KiB 头 + 4,894,720 对齐后的内核） |
| SHA-256 | `f86c3bd270e9f1530bc4553ab0f1face184366ee164429e62bc35dfcab656110` |
| standalone 内核 | `4,891,696` 字节（Stage0 `13,412` + BootShim `2,794,544`） |
| 分区上限 | `96 MiB` = `100,663,296` 字节（Y700 `boot_a/boot_b` 大小） |

打包逻辑在 [`bootimg.py`](bootimg.py)（`build_image.py` 的 `make_boot_image()` 已改为
调用它，是唯一实现）；本文档说明格式、生成命令、校验和踩坑。

---

## 1. 镜像布局

### 1.1 Android boot 头（偏移 0，共 4096 字节，只用前 1584 字节）

| 偏移 | 大小 | 字段 | 值 |
| ---: | ---: | --- | --- |
| 0 | 8 | magic | `"ANDROID!"` |
| 8 | 4 | kernel_size | standalone 内核字节数（本次 `4,891,696`） |
| 12 | 4 | ramdisk_size | `0` |
| 16 | 4 | os_version | `0x1A000174`（13.0.0 / 2023-04，等价于 `mkbootimg --os_version 13.0.0 --os_patch_level 2023-04-01`） |
| 20 | 4 | header_size | `1584` |
| 24 | 16 | reserved | `0` |
| 40 | 4 | header_version | `4` |
| 44 | 1536 | cmdline | 全 `0`（**boot args 不在 boot 头里**，在 `BOOT.BIN` 的 cmdline/ADT） |
| 1580 | 4 | signature_size | `0`（v4 扩展字段；没有 GKI boot signature） |
| 1584 | 2512 | padding | `0` |

> 注意字段偏移：`os_version` 在 16、`header_size` 在 20、`header_version` 在 40、
> `cmdline` 从 44 开始——这是 **v3 的字段排布**；不要按标准 Android v4 的
> `kernel_addr/ramdisk_addr/...` 去理解 offset 12/16/20。`header_size=1584`、
> `header_version=4` 与 offset 1580 的 `signature_size=0` 是让 Y700 ABL 按 elden
> 格式接受的“relabel”三件套。`y700-macos/tools/boot-hook.py::read_android_v4()`
> 就是按这个约定解析的（`u32(body, 40) == 4`、`header_size == 1584`、`sig_size` 在
> `1584 - 4`）。

### 1.2 standalone 内核（偏移 4096 起）

内核本身就是 `y700-macos/tools/boot-hook.py::compose_standalone()` 的产物：

| 内核内偏移 | 内容 |
| ---: | --- |
| `0x0000` | 64 字节 arm64 Linux Image 头：`code0 = 0xD503201F`（nop）、`code1 = 0x14000000 \| ((0x1000-4)>>2)`（`b` 到 `0x1000`）、`text_offset = 0`、`image_size = 对齐到 4096 的总长`（本次 `4,894,720`）、`flags = 0x8`、偏移 56 处 `"ARMd"` |
| `0x1000` | `stage0.bin`（本次 `13,412` 字节；`meta_pos=144`，`pack_meta()` 把板级参数 `spmi/pon/sdam/...` 和 `uefi_off/uefi_size` 写进 stage0 的元数据尾） |
| `align(0x1000 + len(stage0), 2 MiB)` | UEFI BootShim（本次 `0x200000` 起，`2,794,544` 字节）。来自构建树 `boot-esp-persistent.img`：`read_uefi_input()` 支持 v2/v4/raw 输入，取出 `kernel` 并 `unhook_kernel()`，校验为 arm64 Image |
| 末尾 | 零填充到 4096 边界 |

总长校验：`compose_standalone()` 要求 `kernel_load + total <= initrd_top - dtb_window`；
打包时再检查 `4096 + align(kernel) <= 100,663,296`，且末尾不能出现 `AVBf`。

---

## 2. 生成方法

### 2.1 推荐：`bootimg.py`（从构建树重打 / 直接包装）

```sh
# 1) 从构建树组合 standalone 内核并写镜像（默认读 /root/y700-build，
#    写 y700_nativemetal/candidate/boot-elden-v4.img）
python3 y700_nativemetal/bootimg.py build
python3 y700_nativemetal/bootimg.py build --build-dir /root/y700-build --output /tmp/boot.img

# 2) 校验/查看头部字段（等价于 build_image.py 的 verify_boot_image）
python3 y700_nativemetal/bootimg.py inspect y700_nativemetal/candidate/boot-elden-v4.img

# 3) 已有 standalone 内核时直接包装（不需要 /root/y700-build）
python3 y700_nativemetal/bootimg.py wrap --kernel standalone.Image --output boot-elden-v4.img

# 4) 从现有 boot 镜像里取出 standalone 内核（改完再 wrap 回去）
python3 y700_nativemetal/bootimg.py extract --image boot-elden-v4.img --output standalone.Image
```

`build` 需要构建树里存在：

- `stage0.bin`（`build_y700_macos.py` 产出）
- `boot-esp-persistent.img`（含 BootShim 的 UEFI 输入）
- 仓库内 `y700-macos/boards/erhai/board.toml`、`gop.toml`（板级参数）

`build` 在本次环境实测输出 `4,898,816` 字节、SHA-256 `f86c3bd2…`，与
`y700_nativemetal/candidate/boot-elden-v4.img` 逐字节一致。

### 2.2 手工等效：`mkbootimg` v3 + relabel 成 v4

没有构建树、或想用现成 Android 工具时，用 `mkbootimg` 生成 v3 再改 3 个字段。
**实测与 2.1 逐字节一致**（同一 standalone 内核下 SHA-256 相同）：

```sh
# 准备 standalone 内核（任选其一）：
#   python3 y700_nativemetal/bootimg.py extract --image boot-elden-v4.img --output /tmp/standalone.Image
#   python3 - <<'PY'
#   import sys; sys.path.insert(0, "y700_nativemetal")
#   from pathlib import Path; import bootimg
#   Path("/tmp/standalone.Image").write_bytes(bootimg.compose_standalone_kernel(Path("/root/y700-build")))
#   PY
: > /tmp/empty-ramdisk
mkbootimg --kernel /tmp/standalone.Image --ramdisk /tmp/empty-ramdisk \
  --pagesize 4096 --header_version 3 --cmdline "" --base 0x0 \
  --os_version 13.0.0 --os_patch_level 2023-04-01 \
  --output /tmp/boot-v3.out

python3 - <<'PY'
import struct
d = bytearray(open("/tmp/boot-v3.out", "rb").read())
assert d[:8] == b"ANDROID!"
struct.pack_into("<I", d, 20, 1584)   # header_size = 1584（v4 大小）
struct.pack_into("<I", d, 40, 4)      # header_version = 4
struct.pack_into("<I", d, 1580, 0)    # signature_size = 0（无 GKI boot signature）
open("boot-elden-v4.img", "wb").write(d)
PY
```

说明：`mkbootimg --header_version 3` 写出的 `header_size` 是 `1580`、`header_version` 是
`3`，文件长度已经是 `4096 + align(kernel)`，且没有 AVB footer；relabel 只改上面 3 个
word。`--os_version 13.0.0 --os_patch_level 2023-04-01` 编码出来正好是
`0x1A000174`。

---

## 3. 校验

`python3 y700_nativemetal/bootimg.py inspect <img>` 输出示例（本次 `image32` 的 boot）：

```
image      y700_nativemetal/candidate/boot-elden-v4.img  (4898816 bytes, sha256 f86c3bd2…)
header     magic=ANDROID! version=4 header_size=1584 os_version=0x1a000174 kernel_size=4891696 ramdisk_size=0 signature_size=0
cmdline    '' (boot args live in BOOT.BIN/ADT, not here)
avb footer absent
kernel     code0=0xd503201f code1=0x140003ff text_offset=0 image_size=4894720 flags=0x8 magic='ARMd'
           branch -> file offset 0x1000 (stage0 starts at 0x1000 of the kernel)
```

不依赖脚本的快速检查：

```sh
xxd -l 64 boot-elden-v4.img
# 00000000: 414e 4452 4f49 4421 ...   "ANDROID!"
# offset 0x14 (20) = 0x00000630 (1584)   offset 0x28 (40) = 0x00000004
# offset 0x62c (1580) = 0x00000000       offset 0x08 (8) = kernel_size
tail -c 4 boot-elden-v4.img | xxd       # 不能是 "AVBf"
ls -l boot-elden-v4.img                 # <= 100663296 字节
```

`verify_boot_image()`（`bootimg.py` / `build_image.py`）会检查：magic、`header_version=4`、
`header_size=1584`、`signature_size=0`、`ramdisk_size=0`、长度恰为
`4096 + align(kernel_size)`、不超过 96 MiB、无 `AVBf` 结尾。

---

## 4. 与 `build_image.py` 的关系

- `y700_nativemetal/build_image.py` 打包 `candidate/` 时默认调用
  `bootimg.build_boot_image(build_dir, output / "boot-elden-v4.img")`；
  `--boot-image <file>` 可复用一份已校验的镜像（跳过生成）。
- `bootimg.py` 的 `verify_boot_image()` 返回值包含 `bytes` / `kernel_bytes` /
  `sha256`，与 `build_image.py` 写 `SHA256SUMS.txt` / `README.txt` 所需字段一致。
- **什么时候需要重打 boot 镜像**：只有 standalone 内核变了（`stage0.bin` 或
  `boot-esp-persistent.img`/BootShim 变化）才需要。改 `NativeMetal.bundle`、内核
  kext、横屏 boot args（都在 `BOOT.BIN`/ESP 里）**不需要**重打，只刷 `macos_esp`
  即可；日常 `boot-elden-v4.img` 保持 `f86c3bd2…` 未变。

---

## 5. 刷入

```sh
fastboot flash boot_a boot-elden-v4.img
fastboot flash boot_b boot-elden-v4.img
fastboot set_active a
fastboot reboot
```

- 设备在系统里时可用 `boot-switch next fastboot`（或串口 `erhai>` 控制台 `reset fastboot`）
  进入 fastboot；刷完约 60–80 s 串口重新枚举、约 2 分钟进桌面。
- 完整刷机集（含 `macos_esp`）见 `candidate/flash.sh` 与 [`README.md`](README.md)。

## 6. 踩坑（为什么必须是这个格式）

1. **`boot-hook.py --no-android`（v2 头）**：`fastboot boot` 临时启动能进系统，
   但刷到 `boot_a/boot_b` 后重启不能持久启动（早期结论：会卡/崩），不要用它做持久镜像。
2. **`boot-hook.py --android`（带 AVB footer 的 v4）**：Y700 ABL 拒绝
   `Failed to load/authenticate boot image: Invalid Parameter`（原厂 AVB payload
   digest 校验不过，且没有签名私钥）。所以镜像末尾**绝不能**有 `AVBf`。
3. **cmdline 留空**：不要往 boot 头里塞 boot args；Y700 的启动参数由 `BOOT.BIN`
   的 cmdline / ADT 尾部 token 提供（如 `sm8750-rotate=3 sm8750-rotate-test=1`、
   `yg=1 sm8750-dpu=2 yf=4 yl=1 ys=0`）。改参数请改 `y700_display` / `y700_input`
   后重打 `BOOT.BIN`。
4. **分区上限 96 MiB**：`boot_a/boot_b` 为 `100,663,296` 字节；当前镜像仅 ~4.9 MB，
   远未接近，但换更大的 stage0/shim 时脚本会拦截。
5. **`header_size`/`header_version` 必须是 `1584`/`4`**：`mkbootimg --header_version 3`
   原始输出是 `1580`/`3`，只能当中间产物；2026-12-22 在真机上验证能分区持久启动的是
   relabel 后的 `1584`/`4` + `signature_size=0` 组合，relabel 三步缺一不可。
