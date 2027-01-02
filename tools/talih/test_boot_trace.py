"""只用内存中的合成样本，直接以 python -I -B 运行。"""

from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import json
from pathlib import Path
import struct
import unittest
from unittest.mock import patch


# 隔离模式不会隐式导入同目录下的模块。
_spec = importlib.util.spec_from_file_location("boot_trace", Path(__file__).with_name("boot_trace.py"))
trace = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(trace)

PL = b"Pll init start...\r\nBOOT_MODE: 0\r\nBOOT_TIME: 4100\r\n[23] welcome to lk\r\n"
M6 = PL + b"[24] LK_VER_TAG = M6.0-rc1 123abcd\n"
M7 = PL + b"[24] LK_VER_TAG = M7.0-rc1 7654321\n[1578] [FASTBOOT] reboot to boot loader\n"
BASE = 0x4000


def ring(payload, sector=4096, start=32):
    """模拟一次或多次连续落盘；负起点使内容跨过配置块回绕。"""
    data = bytearray(BASE + 0x200000)
    capacity = 0x200000 - sector
    start %= capacity
    first = min(len(payload), capacity - start)
    data[BASE + start:BASE + start + first] = payload[:first]
    data[BASE:BASE + len(payload) - first] = payload[first:]
    struct.pack_into("<II", data, -sector, 0x785690ef, (start + len(payload)) % capacity)
    return data


def names(record):
    return [e["event"] for e in record["events"]]


class BootTraceTest(unittest.TestCase):
    def test_zero_header_wrap_and_repeated_saves(self):
        # 第一份的 PL 标记跨环末，更新的一份偏移反而较小。
        later = M7 + b"[2236] fastboot_init()\r\n[2251] [LK_LOG] saving LK lo"
        for sector in (4096, 512):
            with self.subTest(sector=sector):
                data = ring(M7 + bytes(32) + later, sector, -6)
                old, new = trace.parse_trace(bytes(data))
                self.assertEqual(old["offset"], len(data) - sector - 6)
                self.assertEqual(new["offset"], BASE + len(M7) + 32 - 6)
                self.assertEqual(new["extends"], old["offset"])
                self.assertEqual((old["scope"], new["scope"]), ("history", "latest_saved"))
                self.assertEqual(old["events"][-1], {"event": "mode", "value": "fastboot", "ms": 1578})
                self.assertEqual(new["events"][-1], {"event": "fastboot_init", "ms": 2236})

    def test_aee_is_not_the_latest_boot(self):
        data = ring(M7)
        struct.pack_into("<7I", data, 0, 0xaee0dead, 0x10, 0x1028, 0, 0, 0x1000, BASE)
        size = 32 + len(M6)
        struct.pack_into("<5I12x32s", data, 0x28, 0, 1, 0x2000, size, size, b"SYS_LOG_DUR_LKDUMP")
        data[0x2020:0x2020 + len(M6)] = M6
        dump, latest = trace.parse_trace(bytes(data))
        self.assertEqual((dump["offset"], dump["scope"]), (0x2020, "dump_boot"))
        self.assertEqual(dump["events"][-1]["value"], "M6.0-rc1 123abcd")
        self.assertEqual(latest["events"][-2]["value"], "M7.0-rc1 7654321")
        # 损坏条目不可越界或阻止独立的尾部解析。
        struct.pack_into("<I", data, 0x30, 0xffffffff)
        self.assertEqual(trace.parse_trace(bytes(data)), [latest])

    def test_no_cursor_no_guess_and_no_spill(self):
        data = ring(M6 + b"\0\0[88] fastboot_init()\n" + M7)
        data[:len(M7)] = M7  # 尾区以外的孤立文本
        data[-4000:-4000 + len(M7)] = M7  # 配置块内的干扰
        struct.pack_into("<I", data, -4092, 0xffffffff)
        records = trace.parse_trace(bytes(data))
        self.assertEqual([r["scope"] for r in records], ["unordered", "unordered"])
        self.assertNotIn("fastboot_init", names(records[0]))
        self.assertEqual(trace.parse_trace(M7)[0]["scope"], "unordered")
        self.assertEqual(trace.parse_trace(b""), [])
        self.assertEqual(trace.parse_trace(b"[1] welcome to lk\n" + bytes(64)), [])
        self.assertEqual(trace.parse_trace(b"cmdline=Pll init start...\n"), [])

    def test_binary_or_old_suffix_is_not_current(self):
        # 游标前还有二进制日志时，不把最后一个 PL 标记冒充为本次写入。
        data = ring(M7 + b"\0\x02\n[6000] lk finished --> jump to linux kernel 64Bit\n")
        record, = trace.parse_trace(bytes(data))
        self.assertEqual(record["scope"], "history")
        self.assertEqual(names(record)[-1], "mode")
        # 截断的保存信息之后即使紧接可打印残片，也不推测交接成功。
        cut = M6 + b"[2251] [LK_LOG] saving LK lo...\n[5000] lk finished --> jump to linux kernel 64Bit\n"
        older, newer = trace.parse_trace(b"\xff" * 9 + cut + b"\xff" + M7)
        self.assertEqual(older["offset"], 9)
        self.assertNotIn("handoff_intent", names(older))
        self.assertEqual(newer["scope"], "unordered")

    def test_usb_then_storage_do_not_share_events(self):
        ram = (M6 + b"[3900] [RAMBOOT] begin bytes=4096 slot=_a\n"
               b"[3993] [RAMBOOT] source=USB partition=boot_a bytes=4096\n"
               b"[4203] [RAMBOOT] prepared kernel=abcd ramdisk=34 dtb=12\n"
               b"[5702] lk finished --> jump to linux kernel 64Bit\n")
        normal = (M6 + b"[1635] < Kernel Enter Normal Boot > \n"
                  b"[3247] [PROFILE] ::: lvl(1) load boot image takes 642 ms\n"
                  b"[4176] [PROFILE] ::: lvl(1) decompress_kernel takes 894 ms\n"
                  b"[4647] booting linux @ 0x1234, ramdisk @ 0x5678 (4096)\n"
                  b"[4737] lk boot time = 4308 ms\n[4738] lk boot mode = 0\n"
                  b"[4740] lk finished --> jump to linux kernel 64Bit\n")
        old, new = trace.parse_trace(bytes(ring(ram + bytes(32) + normal)))
        self.assertEqual(names(old)[-4:], ["ram_begin", "ram_load", "ram_prepared", "handoff_intent"])
        self.assertEqual(old["events"][-3]["source"], "USB")
        self.assertNotIn("extends", new)
        self.assertNotIn("USB", json.dumps(new))
        self.assertEqual(new["events"][-6], {"event": "load_boot", "ms": 3247,
                                            "source": "storage", "duration_ms": 642})
        self.assertEqual(new["events"][-3]["duration_ms"], 4308)
        self.assertEqual(new["events"][-1], {"event": "handoff_intent", "ms": 4740, "value": 64})

    def test_entry_preload_is_not_usb_and_failure_is_not_handoff(self):
        entry = (PL + b"[25] [TRACE] boot mode 99\n[27] [ENTRY] loading lkboot_2 on _b\n"
                 b"[52] [RAMBOOT] preloaded partition=boot_b bytes=4096\n"
                 b"[70] [ENTRY] prepared lkboot_2, one boot only\n")
        failed = (M7 + b"[3100] [RAMBOOT] source=USB bytes=4096 slot=_b\n"
                  b"[3150] [RAMBOOT] prepare failed; restarting LK\n"
                  b"[12] welcome to lk\n[9000] lk finished --> jump to linux kernel 64Bit\n")
        first, second = trace.parse_trace(entry + failed)
        self.assertEqual(names(first)[-3:], ["entry_load", "ram_preloaded", "entry_prepared"])
        self.assertEqual(first["events"][-1]["source"], "lkboot_2")
        self.assertNotIn("USB", json.dumps(first))
        self.assertEqual(names(second)[-2:], ["ram_load", "ram_prepare_failed"])

    def test_physical_bank_is_not_android_slot(self):
        data = (PL + b"[32] [ENTRY] loading bank_b3 on _a\n"
                b"[57] [RAMBOOT] preloaded partition=boot_a bytes=33554432\n"
                b"[99] [ENTRY] prepared bank_b3, one boot only\n"
                b"[103] [ENTRY] loading bank_a8 on _a\n")
        record, = trace.parse_trace(data)
        self.assertEqual(names(record)[-3:], ["entry_load", "ram_preloaded", "entry_prepared"])
        self.assertEqual(record["events"][-1]["source"], "bank_b3")

    def test_oversize_input(self):
        with patch.object(Path, "is_file", return_value=True), patch.object(Path, "open") as op:
            op.return_value.__enter__.return_value = io.BytesIO(bytes((20 << 20) + 1))
            with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                trace.main(["large.img"])

    def test_cli_and_api_whitelist(self):
        data = (M7 + b"[2010] cmdline=androidboot.serialno=PRIVATE [RAMBOOT] source=USB bytes=10\n"
                b"[2020] [TRACE] bootconfig: device_flags=PRIVATE\n"
                b"[2030] LK_VER_TAG = M7.0-rc1 7654321 /PRIVATE\n"
                b"[2040] [ENTRY] loading PRIVATE on _b\n"
                b"[2050] [RAMBOOT] source=USB partition=PRIVATE bytes=10\n"
                b"[2060] [RAMBOOT] prepared kernel=cafed00d ramdisk=34 dtb=12\n"
                b"[2070] lk finished --> jump to linux kernel 64Bit PRIVATE\n")
        records = trace.parse_trace(data)
        self.assertEqual(names(records[0]), ["pl_start", "pl_mode", "pl_time", "lk_start",
                                             "build", "mode", "ram_prepared"])
        for opts in ([], ["--json"]):
            out = io.StringIO()
            with patch.object(Path, "is_file", return_value=True), patch.object(Path, "open", return_value=io.BytesIO(data)), redirect_stdout(out):
                trace.main(["PRIVATE.img", *opts])
            text = out.getvalue()
            for secret in ("PRIVATE", "cmdline", "device_flags", "serialno", "cafed00d", "[RAMBOOT]", "Pll init start"):
                self.assertNotIn(secret, text)
            if opts:
                self.assertEqual(json.loads(text), records)
        err = io.StringIO()
        with patch.object(Path, "is_file", return_value=False), redirect_stderr(err), self.assertRaises(SystemExit):
            trace.main(["PRIVATE.img"])
        self.assertNotIn("PRIVATE", err.getvalue())


if __name__ == "__main__":
    unittest.main()
