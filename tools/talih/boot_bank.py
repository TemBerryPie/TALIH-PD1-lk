#!/usr/bin/env python3
"""离线构建、检查和还原 TALIH Boot Bank。只检查格式和 SHA-256，不验证 AVB。"""

import argparse
from hashlib import sha256
import os
from pathlib import Path
import re
import stat
import struct


BOOT_SIZE = 32 << 20
BANK_SIZE = 64 << 20
BLOCK = 4096
MAX_IMAGES = 4
MAP = struct.Struct(f"<{BOOT_SIZE // BLOCK}H")
FIRST = 1 + MAX_IMAGES * MAP.size // BLOCK
META_SIZE = FIRST * BLOCK
MAGIC = b"TLBANK1\0"
HEADER = struct.Struct("<8s6I")
ENTRY = struct.Struct("<32s32s")
LABEL = re.compile(rb"[A-Za-z0-9][A-Za-z0-9._-]{0,15}")
ZERO = bytes(BLOCK)
DTB_LIMIT = 512 << 10
# 与 app/mt_boot/tests/test_talih_boot.c 实镜像用例一致；实际槽的 DTBO 仍由 LK 检查。
DTBO_SIZE = 51243


def _check_boot(image):
    """对应 talih_boot_image.h；只看 gzip 头，不解压或改写任何分段。"""
    if len(image) != BOOT_SIZE:
        raise ValueError("boot 必须恰好为 32 MiB")
    kernel, ka, ramdisk, ra, second, _, tags, page, version = struct.unpack_from("<9I", image, 8)
    recovery, offset, header, dtb, da = struct.unpack_from("<IQIIQ", image, 1632)
    if image[:8] != b"ANDROID!" or version != 2 or header != 1660:
        raise ValueError("需要 Android boot v2")
    if page not in (2048, 4096) or second or recovery or offset:
        raise ValueError("不支持此 boot 布局")
    if (ka, ra, tags) != (0x40080000, 0x55000000, 0x54000000) or da not in (0, tags):
        raise ValueError("加载地址与 TALIH 不符")
    if not (18 <= kernel <= BOOT_SIZE and 0 < ramdisk <= 16 << 20 and 0 < dtb <= DTB_LIMIT):
        raise ValueError("boot 分段大小无效")
    off = page + ((kernel + page - 1) & -page) + ((ramdisk + page - 1) & -page)
    if off + dtb > BOOT_SIZE:
        raise ValueError("boot 分段越界")
    args = image[64:576].split(b"\0", 1)[0]
    pos = args.find(b"bootopt=")
    if pos < 0 or not args.startswith(b"bootopt=64S3,32N2,64N2", pos) or image[575] or image[608]:
        raise ValueError("启动参数与 TALIH ARM64 不符")
    if image[page:page + 4] != b"\x1f\x8b\x08\x00":
        raise ValueError("需要无附加标志的 gzip 内核")

    # 支持裸 FDT，或只有一条记录、FDT 位于偏移 64 的大端 DTB 表。
    if dtb >= 64 and image[off:off + 4] == b"\xd7\xb7\xab\x1e":
        total, head, entry, count, start, size, at = struct.unpack_from(">5I8x2I", image, off + 4)
        if not (64 <= total <= dtb and (head, entry, count, start, at) == (32, 32, 1, 32, 64)
                and size <= total - 64):
            raise ValueError("不支持此 DTB 表")
        off += 64
        dtb = size
    if dtb < 40 or image[off:off + 4] != b"\xd0\x0d\xfe\xed":
        raise ValueError("缺少内核 FDT")
    total, tree, strings, reserve, strings_len, tree_len = struct.unpack_from(">4I12x2I", image, off + 4)
    if not (40 <= total <= dtb and total + DTBO_SIZE <= DTB_LIMIT and reserve + 16 <= total
            and tree + tree_len <= total and strings + strings_len <= total):
        raise ValueError("内核 FDT 布局无效")


def _meta_digest(bank):
    # 哈希覆盖完整的头块和四份映射，不修改调用方传入的缓冲区。
    meta = bytearray(bank[:META_SIZE])
    meta[32:64] = bytes(32)
    return sha256(meta).digest()


def _check_entry(label, digest, seen):
    if not LABEL.fullmatch(label):
        raise ValueError("标签须为 1..16 位 ASCII 字母、数字或 ._-，首位须为字母或数字")
    if label in seen or digest in seen.values():
        raise ValueError("标签或镜像重复")
    seen[label] = digest


def build(images):
    """按 (字符串标签, 完整镜像字节) 的输入顺序返回 64 MiB bytes。"""
    bank = bytearray(BANK_SIZE)
    entries = {}
    pages = {ZERO: 0}
    end = FIRST
    for i, (label, image) in enumerate(images):
        if i >= MAX_IMAGES:
            raise ValueError("最多支持四份镜像")
        _check_boot(image)
        label = label.encode("ascii")
        digest = sha256(image).digest()
        _check_entry(label, digest, entries)
        ENTRY.pack_into(bank, 64 + i * ENTRY.size, label, digest)
        # 用完整页内容作键；全局首现顺序就是物理块顺序。包括填充和镜像尾部。
        mapping = []
        for pos in range(0, BOOT_SIZE, BLOCK):
            page = bytes(image[pos:pos + BLOCK])
            block = pages.get(page)
            if block is None:
                if end == BANK_SIZE // BLOCK:
                    raise ValueError("去重后仍超出 Bank 容量")
                block = pages[page] = end
                end += 1
                bank[block * BLOCK:end * BLOCK] = page
            mapping.append(block)
        MAP.pack_into(bank, BLOCK + i * MAP.size, *mapping)
    if not entries:
        raise ValueError("至少需要一份镜像")
    HEADER.pack_into(bank, 0, MAGIC, 1, BANK_SIZE, BLOCK, len(entries), FIRST, end)
    bank[32:64] = _meta_digest(bank)
    return bytes(bank)


def parse(bank):
    """验证整个 Bank 后返回 [(字符串标签, 完整镜像 bytes), ...]；失败抛 ValueError。"""
    if len(bank) != BANK_SIZE:
        raise ValueError("Bank 必须恰好为 64 MiB")
    magic, version, size, block, count, first, end = HEADER.unpack_from(bank)
    if ((magic, version, size, block, first) != (MAGIC, 1, BANK_SIZE, BLOCK, FIRST)
            or not 1 <= count <= MAX_IMAGES or not FIRST < end <= BANK_SIZE // BLOCK):
        raise ValueError("Bank 头无效")
    if bank[32:64] != _meta_digest(bank):
        raise ValueError("头表 SHA-256 不符")
    if any(bank[64 + count * ENTRY.size:BLOCK]) or any(bank[BLOCK + count * MAP.size:META_SIZE]):
        raise ValueError("保留区或闲置映射非零")

    entries = {}
    for i in range(count):
        raw, digest = ENTRY.unpack_from(bank, 64 + i * ENTRY.size)
        _check_entry(raw.rstrip(b"\0"), digest, entries)

    images = []
    seen = {ZERO}
    next_block = FIRST
    for i, (label, digest) in enumerate(entries.items()):
        image = bytearray(BOOT_SIZE)
        for j, physical in enumerate(MAP.unpack_from(bank, BLOCK + i * MAP.size)):
            if physical == 0:
                continue
            if not FIRST <= physical < end or physical > next_block:
                raise ValueError("映射越界或首现顺序错误")
            page = bytes(bank[physical * BLOCK:(physical + 1) * BLOCK])
            if physical == next_block:
                # 更小的块必已检查过；新块不得重复已有内容，也不能显式保存零页。
                if page in seen:
                    raise ValueError("数据区含重复块或零块")
                seen.add(page)
                next_block += 1
            image[j * BLOCK:(j + 1) * BLOCK] = page
        if sha256(image).digest() != digest:
            raise ValueError(f"第 {i + 1} 份镜像 SHA-256 不符")
        _check_boot(image)
        images.append((label.decode("ascii"), bytes(image)))
    if next_block != end or bank.count(b"\0", end * BLOCK) != BANK_SIZE - end * BLOCK:
        raise ValueError("数据区有空洞或尾部非零")
    return images


def _local_path(name):
    # 在任何文件查询之前拒绝 UNC、设备命名空间、DOS 保留名及备用数据流。
    raw = os.fspath(name).replace("\\", "/")
    rest = re.sub(r"^[A-Za-z]:(?=/)", "", raw)
    if not rest or rest.startswith(("//", "/??/", "/dev/", "/proc/", "/sys/")) or ":" in rest or "\0" in rest:
        raise ValueError("需要本地普通文件路径")
    for part in rest.split("/"):
        stem = part.partition(".")[0].rstrip(" ").lower()
        if re.fullmatch(r"con|prn|aux|nul|conin\$|conout\$|(?:com|lpt)[0-9¹²³]|super", stem):
            raise ValueError("禁止设备名或 super")
    path = Path(os.path.abspath(name))
    if os.name == "nt":
        import ctypes
        if len(path.drive) != 2 or ctypes.windll.kernel32.GetDriveTypeW(path.anchor) not in (2, 3, 5, 6):
            raise ValueError("需要本地驱动器")
    elif path.parts[1:2] in (("dev",), ("proc",), ("sys",)):
        raise ValueError("禁止设备和虚拟文件系统")
    # 逐层检查，避免通过符号链接或 Windows 联接转向设备或共享目录。
    for parent in reversed(path.parents):
        info = parent.lstat()
        if not stat.S_ISDIR(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            raise ValueError("路径须位于本地普通目录")
    return path


def _read(name, size):
    path = _local_path(name)
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        raise ValueError("只接受本地普通文件")
    if info.st_size != size:
        raise ValueError(f"输入须恰好为 {size >> 20} MiB")
    flags = getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
    with open(path, "rb", opener=lambda p, f: os.open(p, f | flags)) as stream:
        current = os.fstat(stream.fileno())
        if not stat.S_ISREG(current.st_mode) or not os.path.samestat(info, current):
            raise ValueError("输入文件已变更")
        data = stream.read(size + 1)
    if len(data) != size:
        raise ValueError("输入文件长度已变更")
    return data


def _write(name, data):
    # 仅在全部校验通过后独占新建；已有文件或链接均不可覆盖。
    path = _local_path(name)
    created = None
    try:
        with path.open("xb") as stream:
            created = os.fstat(stream.fileno())
            if not stat.S_ISREG(created.st_mode) or stream.write(data) != len(data):
                raise OSError("输出写入不完整")
    except OSError:
        if created is not None and os.path.samestat(created, path.lstat()):
            path.unlink()
        raise


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    pack = commands.add_parser("build")
    pack.add_argument("output", metavar="OUTPUT")
    pack.add_argument("images", nargs="+", metavar="LABEL=PATH")
    inspect = commands.add_parser("inspect")
    inspect.add_argument("bank", metavar="BANK")
    extract = commands.add_parser("extract")
    extract.add_argument("bank", metavar="BANK")
    extract.add_argument("index", type=int, metavar="INDEX_1_BASED")
    extract.add_argument("output", metavar="OUTPUT")
    args = parser.parse_args(argv)
    try:
        if args.command == "build":
            if len(args.images) > MAX_IMAGES or any("=" not in item for item in args.images):
                raise ValueError("需要 1..4 个 LABEL=PATH")
            pairs = (item.split("=", 1) for item in args.images)
            bank = build((label, _read(path, BOOT_SIZE)) for label, path in pairs)
            parse(bank)  # 落盘前按读端规则逐图回验。
            _write(args.output, bank)
        else:
            bank = _read(args.bank, BANK_SIZE)
            images = parse(bank)
            if args.command == "extract":
                if not 1 <= args.index <= len(images):
                    raise ValueError("镜像序号越界（起始为 1）")
                _write(args.output, images[args.index - 1][1])
            else:
                end = HEADER.unpack_from(bank)[-1]
                print(f"TLBANK1 images={len(images)} end={end} blocks={BANK_SIZE // BLOCK} (not AVB)")
                for i, (label, _) in enumerate(images):
                    digest = ENTRY.unpack_from(bank, 64 + i * ENTRY.size)[1]
                    print(f"{i + 1} {label} sha256={digest.hex()}")
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
