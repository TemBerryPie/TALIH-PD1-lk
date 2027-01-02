"""离线读取 TALIH-PD1 的 expdb 和单次启动的 WDK 日志，不输出原文。"""

import argparse
import hashlib
import json
import re
import struct
from pathlib import Path


EXPDB_SIZE = 20 << 20
KEDUMP_SIZE = 17 << 20
ATF = b'SYS_ATF_LAST'
RR = b'SYS_RAMCONSOLE_RAW'


def sections(data):
    # app/mt_boot/aee/KEHeader.h：used 在 total 前面，blksize 不是表长。
    if len(data) != EXPDB_SIZE:
        raise ValueError('需要完整的 20 MiB expdb')
    magic, version, size, _, _, block, limit = struct.unpack_from('<7I', data)
    if not any(data[:40]):
        return {}
    if (magic, version, size, block, limit) != (0xaee0dead, 16, 4136, 4096, KEDUMP_SIZE):
        raise ValueError('不支持的 AEE 头部')
    result = {}
    ranges = []
    for offset in range(40, size, 64):
        _, valid, start, used, total, encrypted, _, compact, name = struct.unpack_from(
            '<8I32s', data, offset)
        if not valid:
            continue
        name = name.split(b'\0', 1)[0]
        if valid != 1 or used > total or start < 8192 or start + total > limit:
            raise ValueError('AEE 条目越界')
        if total:
            ranges.append((start, start + total))
        if name in (ATF, RR):
            if name in result or encrypted or compact or not used:
                raise ValueError('无法唯一解析 AEE 记录')
            result[name] = data[start:start + used]
    ranges.sort()
    if any(a[1] > b[0] for a, b in zip(ranges, ranges[1:])):
        raise ValueError('AEE 条目重叠')
    return result


def thermal_us(rr):
    # 仅限 #150 的 8 核 ARM64 last_reboot_reason。不能用当前系统的版本推断旧转储 ABI。
    if len(rr) != 2048 or rr[:4] != b'DBGC' or struct.unpack_from('<3I', rr, 40) != (2048, 320, 1344):
        raise ValueError('与 #150 的 SRAM 布局不符')
    if struct.unpack_from('<I', rr, 0x144)[0] != 0xaeedead1 or rr[0x4c6] != 2:
        return None
    value, = struct.unpack_from('<Q', rr, 0x4c8)
    return value if value not in (0, 2**64 - 1) else None


STAMP = rb'\[ATF\]\([0-7]\)K:\[(\d{1,10}\.\d{6})\]INFO:[ \t]+'
DUMP = re.compile(STAMP + rb'aee_wdt_dump_all_core: CPU\([0-7]\) in ATF by WDT\.')
RGU = re.compile(STAMP + rb'\[RGU-ATF\][ \t]+(HW_WDT\b|(?:STATUS|LENGTH):0x[0-9a-fA-F]{1,8}\b)')


def watchdog(data, kernel150=False):
    entries = sections(data)
    atf = entries.get(ATF)
    if not atf:
        return {'evidence': 'no_atf'}
    report = {'evidence': 'no_confirmed_hw_wdt', 'atf_sha256': hashlib.sha256(atf).hexdigest()}
    starts = list(DUMP.finditer(atf))
    if len(starts) != 1:
        if starts:
            report['evidence'] = 'ambiguous_atf'
        return report
    # 一次异常可能打印多轮寄存器；只用开头紧邻的第一轮，不混用别轮的长度。
    start = starts[0]
    stamp = float(start[1])
    registers = {}
    for item in RGU.finditer(atf, start.end(), start.end() + 4096):
        if not 0 <= float(item[1]) - stamp <= 0.5:
            break
        kind, _, value = item[2].partition(b':')
        if kind in registers:
            break
        if kind == b'HW_WDT':
            if not registers.get(b'STATUS', 0) & (1 << 31):
                break
            report.update(evidence='hw_wdt_in_snapshot', atf_dump_s=stamp, hw_wdt_s=float(item[1]))
            if kernel150:
                if RR in entries:
                    report['thermal_monotonic_us'] = thermal_us(entries[RR])
                length = registers.get(b'LENGTH', 0)
                if 0x20 <= length <= 0xffff:
                    timeout = (length >> 5) / 64
                    report['nominal_timeout_s'] = timeout
                    if stamp >= timeout:
                        report['estimated_reload_s'] = round(stamp - timeout, 6)
            break
        registers[kind] = int(value, 16)
    return report


WDK = re.compile(rb'\[wdk-([ck])\] cpu=([0-7]),lbit=(0x[\da-f]{1,2}),cbit=(0x[\da-f]{1,2}),'
                 rb'[^\r\n]{0,128}?,\[(\d{1,20}),\d+\]')


def kick_events(log):
    # 同一次启动的 dmesg 和 logcat 可能重复；使用驱动记录的 sched_clock 去重。
    events = {}
    for m in WDK.finditer(log):
        kind, core, local, expected, ns = m.groups()
        mask, target, cpu = int(local, 16), int(expected, 16), int(core)
        if not mask & (1 << cpu) or (kind == b'k') != (mask == target):
            continue
        key = (int(ns), cpu)
        event = dict(time_ns=key[0], cpu=cpu, lbit=mask, cbit=target, kick=kind == b'k')
        if key in events and events[key] != event:
            raise ValueError('同一时间有冲突的 WDK 样本，请按启动分开输入')
        events[key] = event
    return [events[k] for k in sorted(events)]


def load(path, limit):
    with path.open('rb') as stream:
        data = stream.read(limit + 1)
    if len(data) > limit:
        raise ValueError('输入文件过大')
    return data


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('expdb', nargs='?', type=Path, help='完整 expdb；记录可能来自历史启动')
    cli.add_argument('--before', type=Path, help='对照旧 expdb，仅比较 ATF 内容，不推断时间顺序')
    cli.add_argument('--kernel150', action='store_true', help='已确认故障内核为 #150，解析 SRAM 并估计重载时间')
    cli.add_argument('--wdk', type=Path, help='独立的单次启动日志，不与 AEE 自动关联')
    args = cli.parse_args()
    if not args.expdb and (not args.wdk or args.before or args.kernel150):
        cli.error('需要 expdb 或独立的 --wdk 日志')
    result = {}
    try:
        if args.expdb:
            current = watchdog(load(args.expdb, EXPDB_SIZE), args.kernel150)
            result['snapshot'] = current
            if args.before:
                old = watchdog(load(args.before, EXPDB_SIZE))
                a, b = old.get('atf_sha256'), current.get('atf_sha256')
                result['atf_comparison'] = ('same' if a == b else 'different') if a and b else 'unknown'
        if args.wdk:
            result['wdk_events'] = kick_events(load(args.wdk, 16 << 20))
    except OSError:
        cli.error('无法读取输入文件')
    except ValueError as exc:
        cli.error(str(exc))
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
