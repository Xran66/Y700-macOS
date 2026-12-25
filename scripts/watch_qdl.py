#!/usr/bin/env python3
"""Read-only live progress watcher for the running qdl disk.sparse flash."""
import ctypes
import os
import struct
import subprocess
import sys
import time

TOTAL = 22416002484
_LIBPROC = None


def _get_libproc():
    global _LIBPROC
    if _LIBPROC is None:
        if sys.platform != "darwin":
            raise RuntimeError("watch_qdl.py requires macOS (proc_pidfdinfo in libSystem.B.dylib)")
        _LIBPROC = ctypes.CDLL("/usr/lib/libSystem.B.dylib")
    return _LIBPROC


def get_offset():
    out = subprocess.run(["pgrep", "-x", "qdl"], capture_output=True, text=True).stdout.strip()
    if not out:
        return None, None
    pid = int(out.splitlines()[0])
    buf = (ctypes.c_ubyte * 1200)()
    ret = _get_libproc().proc_pidfdinfo(pid, 6, 2, buf, len(buf))
    if ret <= 0:
        return pid, None
    _, _, off = struct.unpack_from("<IIq", bytes(buf), 0)
    return pid, off


def main():
    once = "--once" in sys.argv
    start_t = time.time()
    pid, start_off = get_offset()
    if pid is None:
        print("qdl 进程已结束（写入可能已完成）！")
        return
    prev_t, prev_off = start_t, start_off or 0
    while True:
        pid, off = get_offset()
        if pid is None:
            print("\nqdl 已结束！请返回对话查看校验与重启结果。")
            break
        if off is None:
            print("\r正在执行非 disk.sparse 阶段（校验/收尾中）...          ", end="", flush=True)
        else:
            now = time.time()
            dt = max(now - prev_t, 1e-3)
            inst_mbps = (off - prev_off) / dt / (1024 * 1024)
            avg_dt = max(now - start_t, 1e-3)
            avg_mbps = (off - (start_off or off)) / avg_dt / (1024 * 1024)
            rem = max(TOTAL - off, 0)
            eta_s = rem / (avg_mbps * 1024 * 1024) if avg_mbps > 0.05 else -1
            eta_str = f"{int(eta_s//60)}m{int(eta_s%60):02d}s" if eta_s >= 0 else "计算中..."
            pct = off * 100.0 / TOTAL
            filled = int(pct / 2)
            bar = "█" * filled + "░" * (50 - filled)
            print(
                f"\r[{bar}] {pct:6.2f}%  "
                f"{off/1024**3:5.2f}/{TOTAL/1024**3:.2f} GiB  "
                f"实时:{inst_mbps:5.1f} MB/s  均速:{avg_mbps:4.1f} MB/s  剩余:{eta_str}   ",
                end="",
                flush=True,
            )
            prev_t, prev_off = now, off
        if once:
            print()
            break
        time.sleep(1)


if __name__ == "__main__":
    main()
