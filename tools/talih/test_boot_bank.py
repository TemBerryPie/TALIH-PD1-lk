"""以 python -I -B 直接运行；合成镜像不依赖设备、外部工具或真实 boot 文件。"""

from contextlib import redirect_stderr, redirect_stdout
from hashlib import sha256
import importlib.util
import io
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch


# 隔离模式下显式加载同目录模块，不把镜像所在目录加入搜索路径。
_spec = importlib.util.spec_from_file_location("boot_bank", Path(__file__).with_name("boot_bank.py"))
bb = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(bb)

B = 4096
META = 17 * B
DT = 6144
FDT = DT + 64


def boot(marker=1, page=2048, table=True):
    """与 C 侧用例相同的最小头和 FDT；尾部和重复页用于检查逐字节保真。"""
    image = bytearray(32 << 20)
    struct.pack_into("<8s9I", image, 0, b"ANDROID!", 1024, 0x40080000, 1024, 0x55000000,
                     0, 0, 0x54000000, page, 2)
    struct.pack_into("<512s", image, 64, b"test bootopt=64S3,32N2,64N2 console=tty0")
    struct.pack_into("<IQIIQ", image, 1632, 0, 0, 1660, 192 if table else 128,
                     0x54000000 if table else 0)
    image[page:page + 4] = b"\x1f\x8b\x08\x00"
    image[2 * page] = 7
    off = 3 * page
    if table:
        struct.pack_into(">10I", image, off, 0xd7b7ab1e, 192, 32, 32, 1, 32, 2048, 0, 128, 64)
        off += 64
    struct.pack_into(">10I", image, off, 0xd00dfeed, 128, 56, 112, 40, 17, 16, 0, 16, 56)
    image[4 * B:6 * B] = b"Z" * (2 * B)
    image[-64:-60] = b"AVBf"
    image[-1] = marker
    return bytes(image)


def seal(bank):
    # 篡改后重算元数据摘要，确保不是只靠第一层哈希挡住非法布局。
    bank[32:64] = bytes(32)
    bank[32:64] = sha256(memoryview(bank)[:META]).digest()


class BankTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.images = [("A", boot()), ("b_2.0-test", boot(2))]
        cls.bank = bb.build(cls.images)

    def test_layout_and_lossless_recovery(self):
        bank = self.bank
        self.assertEqual(len(bank), 67108864)
        self.assertEqual(struct.unpack_from("<8s6I", bank),
                         (b"TLBANK1\0", 1, 67108864, 4096, 2, 17, 22))
        self.assertEqual(bank[32:64], sha256(bank[:32] + bytes(32) + bank[64:META]).digest())
        for i, (name, image) in enumerate(self.images):
            self.assertEqual(bank[64 + i * 64:128 + i * 64],
                             name.encode().ljust(32, b"\0") + sha256(image).digest())
            ids = struct.unpack_from("<8192H", bank, B + i * 16384)
            self.assertEqual(ids, (17, 18, 0, 0, 19, 19) + (0,) * 8185 + (20 + i,))
            self.assertEqual(bank[(20 + i) * B:(21 + i) * B], image[-B:])
        self.assertFalse(any(bank[192:B] + bank[B + 32768:META]))
        self.assertEqual(bank.count(b"\0", 22 * B), len(bank) - 22 * B)
        self.assertEqual(bb.parse(bank), self.images)

    def test_four_images_and_bare_fdt(self):
        images = self.images + [("3" * 16, boot(3, 4096, False)), ("d", boot(4, 2048, False))]
        self.assertEqual(bb.parse(bb.build(images)), images)

    def test_reject_bad_input(self):
        first, second = self.images
        five = self.images + [(name, boot(i)) for i, name in enumerate("cde", 3)]
        with self.assertRaisesRegex(ValueError, "最多"):
            bb.build(five)
        for images in ([], [first, ("A", second[1])], [first, ("other", first[1])],
                       [("A", b"ANDROID!")], [("A", bytes(32 << 20))]):
            with self.assertRaises(ValueError):
                bb.build(images)
        for name in ("", "_a", "-bad", ".bad", "a/1", "a b", "a\0", "a" * 17, "中文"):
            with self.subTest(label=name), self.assertRaises(ValueError):
                bb.build([(name, first[1])])
        for size in ((64 << 20) - 1, (64 << 20) + 1):
            with self.assertRaises(ValueError):
                bb.parse(bytes(size))

    def test_header_table_and_digest(self):
        data = bytearray(self.bank)
        data[B + 10] ^= 1
        with self.assertRaisesRegex(ValueError, "头表 SHA-256"):
            bb.parse(data)
        for off, value in ((0, 0), (8, 2), (12, 64), (16, 2048), (20, 0), (20, 5), (24, 18),
                           (28, 17), (28, 16385), (64, b"\0"), (64, b"."), (64, b"X" * 17),
                           (66, b"X"), (64, b"\xff"), (128, b"A" + bytes(31)),
                           (160, self.bank[96:128]), (192, 1), (B - 4, 1), (B + 32768, 1)):
            with self.subTest(offset=off, value=value), self.assertRaises(ValueError):
                data[:META] = self.bank[:META]
                if isinstance(value, int):
                    struct.pack_into("<I", data, off, value)
                else:
                    data[off:off + len(value)] = value
                seal(data)
                bb.parse(data)

    def test_mapping_order_bounds_and_canonical_data(self):
        data = bytearray(self.bank)
        for first in (1, 16, 18, 22, 65535):
            struct.pack_into("<H", data, B, first)
            seal(data)
            with self.subTest(first=first), self.assertRaisesRegex(ValueError, "映射"):
                bb.parse(data)
        data[:META] = self.bank[:META]
        for page in (bytes(B), self.bank[META:META + B]):
            data[18 * B:19 * B] = page
            with self.assertRaisesRegex(ValueError, "重复块或零块"):
                bb.parse(data)
        data[18 * B:19 * B] = self.bank[18 * B:19 * B]
        struct.pack_into("<I", data, 28, 23)
        seal(data)
        with self.assertRaisesRegex(ValueError, "空洞"):
            bb.parse(data)
        data[:META] = self.bank[:META]
        data[-1] = 1
        with self.assertRaisesRegex(ValueError, "尾部"):
            bb.parse(data)

    def test_data_hash_and_resealed_wrong_board(self):
        data = bytearray(self.bank)
        data[21 * B + 3] ^= 1
        with self.assertRaisesRegex(ValueError, "第 2 份镜像 SHA-256"):
            bb.parse(data)
        data[21 * B + 3] ^= 1
        # 两份镜像共享头页。即使完整镜像摘要和头表摘要都匹配，也要重查板级条件。
        data[META + 2051] = 1
        for i, (_, original) in enumerate(self.images):
            modified = bytearray(original)
            modified[2051] = 1
            data[96 + i * 64:128 + i * 64] = sha256(modified).digest()
        seal(data)
        with self.assertRaisesRegex(ValueError, "gzip"):
            bb.parse(data)

    def test_board_checks(self):
        original = self.images[0][1]
        image = bytearray(original)
        for off, value in ((0, 0), (8, 17), (8, 32 << 20), (12, 0), (16, 0), (16, (16 << 20) + 1),
                           (20, 0), (24, 1), (32, 0), (36, 8192), (40, 3), (1632, 1), (1640, 1),
                           (1644, 1659), (1648, 0), (1648, (512 << 10) + 1), (1656, 1)):
            with self.subTest(offset=off, value=value), self.assertRaises(ValueError):
                image[:1660] = original[:1660]
                struct.pack_into("<I", image, off, value)
                bb._check_boot(image)
        image[:1660] = original[:1660]
        for off in (64, 74, 575, 608, 2048, 2050, 2051):
            image[off] = 0 if image[off] else 1
            with self.subTest(offset=off), self.assertRaises(ValueError):
                bb._check_boot(image)
            image[off] = original[off]
        for off, value in ((DT + 4, 193), (DT + 8, 16), (DT + 12, 0), (DT + 16, 2),
                           (DT + 20, 64), (DT + 32, 129), (DT + 36, 96), (FDT, 0), (FDT + 4, 129),
                           (FDT + 8, 129), (FDT + 12, 129), (FDT + 16, 113), (FDT + 32, 17),
                           (FDT + 36, 73)):
            with self.subTest(offset=off), self.assertRaises(ValueError):
                image[DT:DT + 192] = original[DT:DT + 192]
                struct.pack_into(">I", image, off, value)
                bb._check_boot(image)
        image[DT:DT + 192] = original[DT:DT + 192]
        struct.pack_into("<I", image, 1648, 512 << 10)
        struct.pack_into(">II", image, DT, 0xd00dfeed, (512 << 10) - 51243 + 1)
        with self.assertRaisesRegex(ValueError, "FDT"):
            bb.build([("oversize", image)])

    def test_exact_capacity_then_one_block_over(self):
        # 两份各 8192 个非零唯一页，共享前 17 页时恰好填满 16367 个数据块。
        a = bytearray(self.images[0][1])
        for n in range(8192):
            struct.pack_into("<I", a, (n + 1) * B - 4, n + 1)
        b = a.copy()
        for n in range(17, 8192):
            struct.pack_into("<I", b, (n + 1) * B - 4, 8193 + n)
        images = [("a", a), ("b", b)]
        bank = bb.build(images)
        self.assertEqual(struct.unpack_from("<I", bank, 28)[0], 16384)
        self.assertEqual(bb.parse(bank), images)
        b[16 * B] ^= 1
        with self.assertRaisesRegex(ValueError, "容量"):
            bb.build(images)

    def test_forbidden_names_before_file_access(self):
        with patch.object(Path, "lstat", side_effect=AssertionError("不应查询此路径")):
            for name in (r"\\.\PhysicalDrive0", r"\\?\C:\a", "//host/share/a", "a:stream", "NUL",
                         "CON.txt", "com1.img", "/dev/null", "/proc/self/fd/1", "super", "Super.img"):
                with self.subTest(name=name), self.assertRaises(ValueError):
                    bb._local_path(name)

    def cli_error(self, *args):
        out = io.StringIO()
        with redirect_stdout(out), redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as exit_:
            bb.main(list(args))
        self.assertEqual(exit_.exception.code, 2)
        self.assertEqual(out.getvalue(), "")

    def test_file_commands_no_overwrite_or_partial_validation(self):
        with tempfile.TemporaryDirectory() as tmp:
            a, b, bank, out = (Path(tmp, name) for name in ("a.img", "b=2.img", "bank.img", "out.img"))
            a.write_bytes(self.images[0][1])
            b.write_bytes(self.images[1][1])
            self.cli_error("build", str(bank), f"a={a}", f"b={a}")
            self.assertFalse(bank.exists())
            bb.main(["build", str(bank), f"A={a}", f"b_2.0-test={b}"])
            self.assertEqual(bank.read_bytes(), self.bank)
            text = io.StringIO()
            with redirect_stdout(text):
                bb.main(["inspect", str(bank)])
            self.assertIn("2 b_2.0-test sha256=" + sha256(self.images[1][1]).hexdigest(), text.getvalue())
            for index in ("0", "3", "-1"):
                self.cli_error("extract", str(bank), index, str(out))
            self.assertFalse(out.exists())
            bb.main(["extract", str(bank), "2", str(out)])
            self.cli_error("extract", str(bank), "1", str(out))
            self.cli_error("build", str(out), f"A={a}")
            self.assertEqual(out.read_bytes(), self.images[1][1])
            # 只损坏第二项，提取第一项也必须失败，且不得输出部分检查结果。
            with bank.open("r+b") as stream:
                stream.seek(21 * B)
                stream.write(b"!")
            invalid = Path(tmp, "invalid.img")
            self.cli_error("inspect", str(bank))
            self.cli_error("extract", str(bank), "1", str(invalid))
            self.assertFalse(invalid.exists())


if __name__ == "__main__":
    unittest.main()
