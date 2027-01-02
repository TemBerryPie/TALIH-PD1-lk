#!/usr/bin/env python3
"""离线读取 MT6771 expdb。只输出启动事件，不输出原文或输入路径。"""

import argparse
import json
from pathlib import Path
import re
import struct


_STORE = 0x200000
_MARKER = re.compile(rb"Pll init start(?:\.\.\.)?(?=[\r\n\x00]|$)")
_BINARY = re.compile(rb"[\x00-\x08\x0b\x0c\x0e-\x1f\x7f\xff]")
_CLOCK = re.compile(rb"\[(\d{1,10})\] +")

# 只接受整行匹配。输出固定枚举、限定格式的构建号和数值，不回显剩余字段。
_FIXED = {
    b"[BLDR] Others, jump to ATF": {"event": "pl_to_atf"},
    b"welcome to lk": {"event": "lk_start"},
    b"[TRACE] boot attempt": {"event": "attempt"},
    b"< Kernel Enter Normal Boot >": {"event": "mode", "value": "normal"},
    b"[FASTBOOT] reboot to boot loader": {"event": "mode", "value": "fastboot"},
    b"[FASTBOOT] TALIH vol-down key -> fastboot": {"event": "mode", "value": "fastboot"},
    b"[FASTBOOT]Key Detect": {"event": "mode", "value": "fastboot"},
    b"[LK_LOG] fastboot mode: saving LK log to expdb": {"event": "fastboot_save"},
    b"fastboot_init()": {"event": "fastboot_init"},
    b"[LK_LOG] saving LK log to expdb after fastboot_init": {"event": "post_init_save"},
    b"fastboot: processing commands": {"event": "fastboot_commands"},
    b"[TRACE] rescue fastboot starting USB": {"event": "rescue_fastboot"},
    b"[RAMBOOT] prepare failed; restarting LK": {"event": "ram_prepare_failed"},
    b"[LK_LOG] saving LK log to expdb before kernel jump": {"event": "pre_jump_save"},
}


def _event(line):
    if line in _FIXED:
        return _FIXED[line].copy()
    if m := re.fullmatch(rb"BOOT_MODE: ([0-9]|99|100|101)", line):
        return {"event": "pl_mode", "value": int(m[1])}
    if m := re.fullmatch(rb"BOOT_TIME: (\d{1,8})", line):
        return {"event": "pl_time", "duration_ms": int(m[1])}
    if m := re.fullmatch(rb"LK_VER_TAG = (M\d{1,2}\.\d{1,2}(?:-rc\d{1,3})?(?: [0-9a-f]{7}(?:\+dirty)?)?)", line):
        return {"event": "build", "value": m[1].decode("ascii")}
    if m := re.fullmatch(rb"(?:lk boot mode = |\[TRACE\] boot mode )([0-9]|99|100|101)", line):
        return {"event": "lk_mode", "value": int(m[1])}
    if m := re.fullmatch(rb"lk boot time = (\d{1,9}) ms", line):
        return {"event": "lk_time", "duration_ms": int(m[1])}
    if m := re.fullmatch(rb"\[PROFILE\] ::: lvl\(\d\) load (boot|recovery|factory) image takes (\d{1,8}) ms", line):
        return {"event": "load_" + m[1].decode("ascii"), "source": "storage", "duration_ms": int(m[2])}
    if m := re.fullmatch(rb"\[PROFILE\] ::: lvl\(\d\) decompress_kernel takes (\d{1,8}) ms", line):
        return {"event": "decompress", "duration_ms": int(m[1])}
    if re.fullmatch(rb"\[BOOT\] storage load failed type=\d+ ret=-?\d+; restart LK", line):
        return {"event": "load_failed", "source": "storage"}
    # M6 先打印 begin，再打印 USB 分区；新版直接打印来源。预载本身不等于 USB。
    if re.fullmatch(rb"\[RAMBOOT\] begin bytes=\d+ slot=_[ab]", line):
        return {"event": "ram_begin"}
    if re.fullmatch(rb"\[RAMBOOT\] source=USB(?: partition=boot_[ab])? bytes=\d+(?: slot=_[ab])?", line):
        return {"event": "ram_load", "source": "USB"}
    if re.fullmatch(rb"\[RAMBOOT\] preloaded partition=boot_[ab] bytes=\d+", line):
        return {"event": "ram_preloaded"}
    if re.fullmatch(rb"\[RAMBOOT\] prepared kernel=[0-9a-f]+ ramdisk=[0-9a-f]+ dtb=[0-9a-f]+", line):
        return {"event": "ram_prepared"}
    if m := re.fullmatch(rb"\[ENTRY\] loading (lkboot_[1-4]|bank_[ab][1-4]) on _[ab]", line):
        return {"event": "entry_load", "source": m[1].decode("ascii")}
    if m := re.fullmatch(rb"\[ENTRY\] prepared (lkboot_[1-4]|bank_[ab][1-4]), one boot only", line):
        return {"event": "entry_prepared", "source": m[1].decode("ascii")}
    if re.fullmatch(rb"booting linux @ 0x[0-9a-f]+, ramdisk @ 0x[0-9a-f]+ \(\d+\)", line):
        return {"event": "linux_prepare"}
    if m := re.fullmatch(rb"lk finished --> jump to linux kernel (32|64)Bit", line):
        return {"event": "handoff_intent", "value": int(m[1])}


def _events(block):
    events = [{"event": "pl_start"}]
    last_ms = 0
    for line in block.splitlines()[1:]:
        if not line or len(line) > 160:
            continue
        clock = _CLOCK.match(line)
        if clock:
            line = line[clock.end():]
        event = _event(line.rstrip())
        if not event:
            # save_pllk_log 从缓冲区起点写出，末行常缺 32 字节；不补猜，也不拼接旧残片。
            if line.startswith(b"[LK_LOG]"):
                break
            continue
        if clock:
            ms = int(clock[1])
            if ms < last_ms or ms > 0xffffffff:
                break
            event["ms"] = last_ms = ms
        events.append(event)
    return events


def _dump_boot(data, base):
    # MT6771 的 SYS_LOG_DUR_LKDUMP 是抓取 AEE 时的启动，不是读取镜像时的启动。
    if base < 0x1028 or struct.unpack_from("<3I", data) != (0xaee0dead, 0x10, 0x1028):
        return []
    block_size, end = struct.unpack_from("<2I", data, 0x14)
    if block_size != 0x1000 or end > base:
        return []
    for pos in range(0x28, 0x1028, 0x40):
        if data[pos + 32:pos + 64].split(b"\0", 1)[0] != b"SYS_LOG_DUR_LKDUMP":
            continue
        valid, off, size, alloc = struct.unpack_from("<4I", data, pos + 4)
        if valid != 1 or not (0 < size <= alloc <= 0x40000 and 0x1028 <= off <= end - alloc):
            continue
        block = data[off:off + size]
        start = 32 if block.startswith(bytes(32)) else 0
        if _MARKER.match(block, start):
            block = _BINARY.split(block[start:], 1)[0]
            if not _MARKER.search(block, 1):
                return [{"offset": off + start, "scope": "dump_boot", "events": _events(block)}]
    return []


def parse_trace(data: bytes) -> list:
    """返回快照列表。offset 是 PL 标记的文件偏移；ms 是 LK 相对时间，不是耗时。

    可选的 dump_boot 单列在前。环形区按写入顺序排列，latest_saved 仅表示最新
    落盘快照；无有效游标时按物理偏移排列并标 unordered。一次启动可保存多份。
    """
    base = max(0, len(data) - _STORE)
    records = _dump_boot(data, base)
    ring = data[base:]
    cursor = None
    # log_store_lk.c：最后一个介质块是配置，写指针指向下一字节，不能按最大偏移取最新。
    for sector in (4096, 512):
        if len(ring) <= sector:
            continue
        magic, write = struct.unpack_from("<2I", ring, len(ring) - sector)
        if magic == 0x785690ef:
            ring = ring[:-sector]
            if write <= len(ring):
                cursor = write
            break
    start = cursor or 0
    linear = ring[start:] + ring[:start]
    offsets = []
    for marker in _MARKER.finditer(linear):
        i = marker.start()
        # 普通块前为缓冲区头；另有页对齐写入，页前可能仍是旧日志。
        physical = (start + i) % len(ring)
        if not i or linear[i - 1] in b"\0\r\n\xff" or physical % 4096 == 0:
            offsets.append(i)
    previous = None
    for i, end in zip(offsets, offsets[1:] + [len(linear)]):
        end = min(end, i + _STORE // 4)
        boundary = _BINARY.search(linear, i, end)
        block = linear[i:boundary.start() if boundary else end]
        scope = "unordered" if cursor is None else "history"
        if cursor is not None and end == len(linear) and not boundary:
            scope = "latest_saved"
        record = {"offset": base + (start + i) % len(ring), "scope": scope, "events": _events(block)}
        # 只标记可逐字验证的前缀关系，不按相同版本、时间合并启动。
        if cursor is not None and previous and len(block) > len(previous) and block.startswith(previous):
            record["extends"] = records[-1]["offset"]
        records.append(record)
        previous = block
    return records


def _short(event):
    prefix = str(event["ms"]) + ":" if "ms" in event else ""
    text = event["event"]
    if text in ("build", "mode"):
        text = event["value"]
    elif "value" in event:
        text += "=" + str(event["value"])
    if "source" in event:
        text += "=" + event["source"]
    if "duration_ms" in event:
        text += f"({event['duration_ms']}ms)"
    return prefix + text


def main(argv=None):
    parser = argparse.ArgumentParser(prog="boot_trace.py", description=__doc__)
    parser.add_argument("image", type=Path, help="本地 expdb 镜像")
    parser.add_argument("--json", action="store_true", help="输出 JSON 列表")
    args = parser.parse_args(argv)
    path = args.image
    try:
        if str(path).startswith(("\\\\", "//")) or path.stem.lower() == "super" or not path.is_file():
            parser.error("需要本地 expdb 普通文件")
        with path.open("rb") as stream:
            data = stream.read((20 << 20) + 1)
        if len(data) > 20 << 20:
            parser.error("超过 TALIH-PD1 的 20 MiB expdb 容量")
        records = parse_trace(data)
    except OSError:
        parser.error("无法读取 expdb 镜像")
    if args.json:
        print(json.dumps(records, separators=(",", ":")))
    elif not records:
        print("No PL/LK snapshots")
    else:
        print("LK ms:event | saved snapshots only, not proof of current boot or kernel entry")
        for rec in records:
            label = f"{rec['offset']:#x} {rec['scope']}"
            if "extends" in rec:
                label += f" <- {rec['extends']:#x}"
            print(label, "|", " ".join(map(_short, rec["events"])))


if __name__ == "__main__":
    main()
