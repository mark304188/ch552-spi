#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""24Cxx I2C EEPROM 读取 / 写入 / 校验（CH552 USB-SPI 桥的共享 8-pin 座子）。

25 系列（SPI）和 24 系列（I2C）共用同一个 8-pin 座子，固件把 SPI 的
MOSI/SCK 两个脚临时当作 SDA/SCL 用（开漏 + 内部上拉），因此不需要改板。

用法示例：

    python3 host/eeprom24.py --probe                 # 扫描 0x50..0x57
    python3 host/eeprom24.py --chip 24c256 --read dump.bin
    python3 host/eeprom24.py --chip 24c256 --write dump.bin -y
    python3 host/eeprom24.py --chip 24c256 --verify dump.bin

注意：
  * 板上没有外部上拉电阻，只有 CH552 内部上拉，速度约 50–100 kHz。
  * 24C01..24C08 用 1 字节地址；24C16 的高 3 位地址来自 A2..A0 引脚，
    本工具按 1 字节地址访问（只覆盖前 256 B）。
  * 写一个字节大约需要 5 ms 的内部写周期，整片写入会比较慢。
"""

import argparse
import os
import sys
import time

import usb.core

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from nor_id import BACKEND, Bridge, PID, VID  # noqa: E402

try:
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

EP_OUT = 0x03
EP_IN = 0x82
TIMEOUT_MS = 5000
MAX_PACKET = 64

CMD_I2C_PROBE = 0x50
CMD_I2C_CFG = 0x51
CMD_I2C_READ = 0x52
CMD_I2C_WRITE = 0x53

ST_OK = 0x00

# name: (容量, 地址字节数, 页大小, 器件地址里的块位数)
# 24C04/08/16 的字地址只有 8 位，高位放在器件地址低几位里。
CHIPS = {
    "24c01": (128, 1, 8, 0),
    "24c02": (256, 1, 8, 0),
    "24c04": (512, 1, 16, 1),
    "24c08": (1024, 1, 16, 2),
    "24c16": (2048, 1, 16, 3),
    "24c32": (4096, 2, 32, 0),
    "24c64": (8192, 2, 32, 0),
    "24c128": (16384, 2, 64, 0),
    "24c256": (32768, 2, 64, 0),
    "24c512": (65536, 2, 128, 0),
}


def u32(v):
    return bytes([v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF,
                  (v >> 24) & 0xFF])


def find_device():
    dev = usb.core.find(idVendor=VID, idProduct=PID, backend=BACKEND)
    if dev is None:
        sys.exit("未找到设备 %04X:%04X\n"
                 "  Linux  : 检查 udev 规则，或用 sudo 运行\n"
                 "  Windows: 用 Zadig 把接口 0 bind 到 WinUSB" % (VID, PID))
    return dev


# 每个候选都用「块位全为 1」的地址，这样小容量芯片的器件地址必然对不上，
# 会返回 NACK 而不是悄悄回绕到块 0。
CHIP_ORDER = (("24c16", 3, 0x700), ("24c08", 2, 0x300), ("24c04", 1, 0x100))


def detect(br):
    """非破坏性识别 1 字节地址的小容量型号。

    24C04/08/16 的高位地址放在器件地址低位里，所以对超出容量的地址做一次
    1 字节读取会拿到 NACK（ST_ERR），不会写坏内容。从大往小试。
    """
    for name, blk, addr in CHIP_ORDER:
        cap, addr_bytes, page, _ = CHIPS[name]
        set_cfg(br, 0x50, addr_bytes, page, blk)
        try:
            read_eeprom(br, addr, 1)
        except RuntimeError:
            continue
        return name
    # 都不通 → 24C01/24C02 这类 256 B 以内的
    return "24c02"


def probe(br):
    br.send(CMD_I2C_PROBE)
    r = br.recv(2)
    if len(r) < 2 or r[0] != ST_OK:
        raise RuntimeError("探测失败 (status=%s)" %
                           (r[0] if r else "无回包"))
    return r[1]


def set_cfg(br, dev, addr_bytes, page, blk_bits):
    br.send(CMD_I2C_CFG, bytes([dev, addr_bytes, page, blk_bits]))
    r = br.recv(1)
    if len(r) != 1 or r[0] != ST_OK:
        raise RuntimeError("配置失败 (status=%s)" % (r[0] if r else "无回包"))


def read_eeprom(br, addr, size):
    br.send(CMD_I2C_READ, u32(addr) + u32(size))
    buf = bytearray()
    while len(buf) < size:
        part = br.dev.read(EP_IN, min(MAX_PACKET, size - len(buf)), TIMEOUT_MS)
        if not part:
            break
        buf += part
    st = br.recv(1)
    if not st or st[0] != ST_OK:
        raise RuntimeError("读取失败 (status=%s)" % (st[0] if st else "超时"))
    if len(buf) != size:
        raise RuntimeError("读取长度不符（期望 %d，收到 %d）" % (size, len(buf)))
    return bytes(buf)


def write_eeprom(br, addr, data):
    br.send(CMD_I2C_WRITE, u32(addr) + u32(len(data)))
    for off in range(0, len(data), MAX_PACKET):
        br.dev.write(EP_OUT, data[off:off + MAX_PACKET], TIMEOUT_MS)
    r = br.recv(4)
    if len(r) != 4 or r[0] != ST_OK:
        code = r[0] if r else -1
        raise RuntimeError("写入失败 (status=%s)" % code)
    return r[1] | (r[2] << 8) | (r[3] << 16)


def rate(nbytes, seconds):
    if seconds <= 0:
        return "-"
    return "%.1f KiB/s" % (nbytes / 1024.0 / seconds)


def main():
    ap = argparse.ArgumentParser(
        description="24Cxx I2C EEPROM 读取/写入/校验（与 25 系列共用座子）",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    ap.add_argument("--chip", choices=sorted(CHIPS), default="24c256",
                    help="芯片型号，决定容量/地址字节数/页大小")
    ap.add_argument("--dev", type=lambda s: int(s, 0), default=0x50,
                    help="7 位器件地址（低 3 位会驱动 A2..A0）")
    ap.add_argument("--addr", type=lambda s: int(s, 0), default=0,
                    help="起始地址")
    ap.add_argument("--size", type=lambda s: int(s, 0), default=None,
                    help="字节数（默认整片）")
    ap.add_argument("--probe", action="store_true",
                    help="只扫描 0x50..0x57，不读数据")
    ap.add_argument("--detect", action="store_true",
                    help="自动识别 24C01/02/04/08/16（24C32+ 请用 --chip）")
    ap.add_argument("--read", metavar="FILE", help="读出到文件")
    ap.add_argument("--write", metavar="FILE", help="从文件写入")
    ap.add_argument("--verify", metavar="FILE", help="与文件比对")
    ap.add_argument("-y", "--yes", action="store_true", help="跳过确认")
    ap.add_argument("-v", "--verbose", action="store_true",
                    help="打印原始 USB 帧")
    args = ap.parse_args()

    br = Bridge(find_device(), args.verbose)
    cap_v = br.vendor_status()
    if cap_v:
        print("桥       : 固件 v%d.%d" % (cap_v[4], cap_v[5]))

    if args.detect:
        found = detect(br)
        print("识别     : %s（容量 %d B）" % (found, CHIPS[found][0]))
        return 0

    capacity, addr_bytes, page, blk_bits = CHIPS[args.chip]
    size = args.size if args.size is not None else capacity
    if size <= 0 or args.addr + size > capacity:
        sys.exit("范围超出芯片容量（%d 字节）" % capacity)

    if args.probe:
        bm = probe(br)
        found = [0x50 + i for i in range(8) if bm & (1 << i)]
        if found:
            print("发现器件 : %s" % ", ".join("0x%02X" % a for a in found))
        else:
            print("发现器件 : 无（检查芯片方向/座子接触/WP 电平）")
        return 0

    set_cfg(br, args.dev, addr_bytes, page, blk_bits)

    if args.write:
        data = open(args.write, "rb").read()
        if len(data) > capacity:
            sys.exit("文件太大（%d > %d）" % (len(data), capacity))
        if not args.yes:
            print("即将写入 %d 字节到 0x%02X @0x%04X，"
                  "整片大约需要 %.1f 秒"
                  % (len(data), args.dev, args.addr,
                     len(data) / float(page) * 0.005 + len(data) / 8000.0))
            if input("继续？[y/N] ").strip().lower() != "y":
                return 1
        t0 = time.perf_counter()
        done = write_eeprom(br, args.addr, data)
        dt = time.perf_counter() - t0
        print("写入     : %d 字节, %.3f s (%s)" % (done, dt, rate(done, dt)))
        if done != len(data):
            sys.exit("写入字节数不符（%d/%d）" % (done, len(data)))

    if args.read or args.verify:
        t0 = time.perf_counter()
        got = read_eeprom(br, args.addr, size)
        dt = time.perf_counter() - t0
        print("读取     : %d 字节, %.3f s (%s)" % (len(got), dt, rate(len(got), dt)))
        if args.read:
            with open(args.read, "wb") as fh:
                fh.write(got)
            print("已保存   : %s" % args.read)

    if args.verify:
        want = open(args.verify, "rb").read()
        n = min(len(want), len(got))
        bad = [i for i in range(n) if want[i] != got[i]]
        if not bad and len(want) == len(got):
            print("校验     : 通过（%d 字节一致）" % n)
            return 0
        print("校验     : 失败，%d 字节不同" % (len(bad) + abs(len(want) - len(got))))
        if bad:
            i = bad[0]
            print("  首个差异在 +0x%X  期望 %02X 实际 %02X" % (i, want[i], got[i]))
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
