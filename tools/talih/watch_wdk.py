"""在 ADB 上只读观察一次 TALIH-PD1 启动；只输出 WDK 数值，不发起重启。"""

import argparse
import json
import re
import runpy
import subprocess
import time
from pathlib import Path


kick_events = runpy.run_path(str(Path(__file__).with_name('wdt_report.py')))['kick_events']

# 一次 shell 调用不会跨越重启；仅在目标板上读取筛选过的日志。
QUERY = r'''test "$(getprop ro.product.device)" = tb8788p1_64_wifi || exit 1
cat /proc/sys/kernel/random/boot_id || exit 1
cat /proc/uptime || exit 1
logcat -b kernel -d -v monotonic -e '\[wdk-[ck]\] cpu=' | tail -n 128
'''


def observe(read, seconds, emit):
    deadline = time.monotonic() + seconds
    boot_id = None
    seen = set()
    while time.monotonic() < deadline:
        try:
            lines = read().splitlines()
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
            lines = []
        if lines:
            if len(lines) < 2 or not re.fullmatch(rb'[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}', lines[0]):
                raise ValueError('无法识别启动 ID')
            if boot_id is not None and boot_id != lines[0]:
                emit({'status': 'boot_changed'})
                return 2
            if boot_id is None:
                boot_id = lines[0]
                if not re.fullmatch(rb'\d+\.\d+\s+\d+\.\d+', lines[1]):
                    raise ValueError('无法识别运行时间')
                emit({'status': 'connected', 'uptime_s': float(lines[1].split()[0])})
            for event in kick_events(b'\n'.join(lines[2:])):
                key = event['time_ns'], event['cpu']
                if key not in seen:
                    emit(event)
                    seen.add(key)
        time.sleep(max(0, min(2, deadline - time.monotonic())))
    emit({'status': 'end', 'events': len(seen)})
    return 0 if seen else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--adb', required=True, type=Path, help='已安装的 Android SDK adb 绝对路径')
    parser.add_argument('-s', '--serial', required=True, help='唯一目标序列号')
    parser.add_argument('--seconds', type=int, default=90, help='含等待 ADB 的总观察秒数（1–300）')
    args = parser.parse_args()
    if not 1 <= args.seconds <= 300:
        parser.error('观察期必须为 1–300 秒')
    if not args.adb.is_absolute() or not args.adb.is_file() or args.adb.name.lower() not in ('adb', 'adb.exe'):
        parser.error('请指定已安装的 adb 绝对路径')

    def read():
        return subprocess.check_output([str(args.adb), '-s', args.serial, 'shell', QUERY],
                                       timeout=5, stderr=subprocess.DEVNULL)

    def emit(event):
        print(json.dumps(event), flush=True)

    try:
        return observe(read, args.seconds, emit)
    except OSError:
        parser.error('无法执行 adb')
    except ValueError as exc:
        parser.error(str(exc))


if __name__ == '__main__':
    raise SystemExit(main())
