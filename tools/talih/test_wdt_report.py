"""仅使用合成数据，不需要设备或实机转储。"""

import runpy
import struct
import subprocess
import unittest
from pathlib import Path
from unittest.mock import patch


wdt = runpy.run_path(str(Path(__file__).with_name('wdt_report.py')))
watchdog = wdt['watchdog']
kicks = wdt['kick_events']

START = b'[ATF](1)K:[63.600000]INFO: aee_wdt_dump_all_core: CPU(1) in ATF by WDT.\n'
LENGTH = b'[ATF](1)K:[63.600050]INFO: [RGU-ATF] LENGTH:0xffe0\n'
STATUS = b'[ATF](1)K:[63.600100]INFO: [RGU-ATF] STATUS:0xa0000000\n'
RESET = b'[ATF](1)K:[63.601000]INFO: [RGU-ATF] HW_WDT\n'


def sample(atf=START + LENGTH + STATUS + RESET):
    data = bytearray(20 << 20)
    struct.pack_into('<7I', data, 0, 0xaee0dead, 16, 4136, 0, 0, 4096, 17 << 20)
    struct.pack_into('<8I32s', data, 40, 0, 1, 8192, 2048, 2048, 0, 0, 0, b'SYS_RAMCONSOLE_RAW')
    struct.pack_into('<8I32s', data, 168, 0, 1, 10240, len(atf), 4096, 0, 0, 0, b'SYS_ATF_LAST')
    data[10240:10240+len(atf)] = atf
    data[8192:8196] = b'DBGC'
    struct.pack_into('<3I', data, 8192 + 40, 2048, 320, 1344)
    struct.pack_into('<I', data, 8192 + 0x144, 0xaeedead1)
    struct.pack_into('<BxQ', data, 8192 + 0x4c6, 2, 63500000)
    return data


class ReportTest(unittest.TestCase):
    def test_require_known_abi_for_estimate(self):
        data = sample()
        self.assertNotIn('thermal_monotonic_us', watchdog(data))
        report = watchdog(data, True)
        self.assertEqual(report['evidence'], 'hw_wdt_in_snapshot')
        self.assertEqual(report['thermal_monotonic_us'], 63500000)
        self.assertEqual(report['estimated_reload_s'], 31.615625)
        data[8192 + 0x4c6] = 3
        self.assertIsNone(watchdog(data, True)['thermal_monotonic_us'])
        data[8192 + 44] ^= 1
        self.assertRaises(ValueError, watchdog, data, True)

    def test_empty_header_and_truncation(self):
        self.assertEqual(watchdog(bytes(20 << 20)), {'evidence': 'no_atf'})
        self.assertRaises(ValueError, watchdog, bytes(4096))

    def test_table_constraints(self):
        for offset, value in ((0, 0), (24, 1), (168+8, 8180), (168+8, 8192),
                              (168+12, 4097), (168+16, 17 << 20), (168+20, 1)):
            data = sample()
            struct.pack_into('<I', data, offset, value)
            self.assertRaises(ValueError, watchdog, data)
        data = sample()
        data[104:168] = data[168:232]
        self.assertRaises(ValueError, watchdog, data)

    def test_no_stitching_or_raw_output(self):
        for atf in (RESET, START + STATUS, START + RESET, START + STATUS + STATUS + RESET,
                    START + STATUS + RESET.replace(b'63.', b'65.'),
                    START + STATUS.replace(b'a000', b'2000') + RESET):
            self.assertEqual(watchdog(sample(atf))['evidence'], 'no_confirmed_hw_wdt')
        self.assertEqual(watchdog(sample(START * 2 + STATUS + RESET))['evidence'], 'ambiguous_atf')
        report = watchdog(sample(START + STATUS + RESET + b'PRIVATE STRING\n' + LENGTH + RESET), True)
        self.assertNotIn('PRIVATE', str(report))
        self.assertNotIn('estimated_reload_s', report)

    @patch('time.sleep', return_value=None)
    def test_monitor_stop_on_new_boot(self, _):
        observe = runpy.run_path(str(Path(__file__).with_name('watch_wdk.py')))['observe']
        data = (b'00000000-0000-0000-0000-000000000001\n45.31 200.56\n'
                b'PRIVATE [wdk-k] cpu=2,lbit=0xff,cbit=0xff,7,1,11,0,0,[99999,20]\n')
        readings = iter([None, data, data, None, data.replace(b'0001\n', b'0002\n')])

        def read():
            item = next(readings)
            if item is None:
                raise subprocess.TimeoutExpired('adb', 1)
            return item

        emitted = []
        self.assertEqual(observe(read, 30, emitted.append), 2)
        self.assertEqual(len(emitted), 3)
        self.assertEqual(emitted[0], {'status': 'connected', 'uptime_s': 45.31})
        self.assertEqual(emitted[1]['time_ns'], 99999)
        self.assertEqual(emitted[2], {'status': 'boot_changed'})
        self.assertNotIn('PRIVATE', str(emitted))
        self.assertNotIn('00000000-', str(emitted))

    def test_kick_samples(self):
        partial = b'[wdk-c] cpu=2,lbit=0x4,cbit=0xff,7,1,11,0,0,[99999,20]\n'
        full = b'[wdk-k] cpu=3,lbit=0xff,cbit=0xff,7,1,11,0,0,[100001,10]\n'
        events = kicks(full + partial + full + full.replace(b'wdk-k', b'wdk-c'))
        self.assertEqual([e['time_ns'] for e in events], [99999, 100001])
        self.assertEqual([e['kick'] for e in events], [False, True])
        self.assertEqual(kicks(partial.replace(b'cpu=2', b'cpu=1')), [])
        self.assertRaises(ValueError, kicks, partial + partial.replace(b'0x4,', b'0xc,'))


if __name__ == '__main__':
    unittest.main()
