#!/usr/bin/env python3
"""Generate the Talih menu's original 16x16 pixel lettering, without fonts.

Run with Python 3.8+ to regenerate talih_zh.h, or with --check to verify it.
Each pen path is a sequence of hex xy pairs from the upper left; a space
lifts the pen. The rightmost column and bottom row are left for spacing.
"""

import argparse
from pathlib import Path

HEADER = Path(__file__).resolve().parents[2] / 'app/mt_boot/talih_zh.h'

LABELS = '''
启动管理器 启动系统 进入恢复模式 恢复模式 快速启动 重启引导 关机 高级选项 返回
设备信息 分区信息 调试选项 本次启动 默认 参数 当前槽位 音量键选择 电源键确认
长按电源键三秒后松开确认 传输中 等待连接 已连接 取消 处理中 完成 失败 请选择
按键操作 启动菜单 就绪 仅本次有效 系统 重启 返回上级 内核 跟踪 检测 语言 中文
选择 确认 长按 秒 松开 英文 模式 自动旋转
其它启动项 缺失 无效 不可用
启动来源 逻辑分区 载体非空 标准 未知内容 空白 损坏
'''

HAND = '202d1e0e 0343 092847 '
SPEECH = '1032 05353d5b '
WALK = '1032 05353b 0e3b5d7eee '
WOOD = '303e 0353 340a 3658 '
WATER = '1133 0527 0d39 '
PERSON = '4007 333e '
SILK = '300544 520949 0d4b '
FOOT = '1161661611 363c 3969 181d 0d6b '
CART = '0252 300757 343e 0b5a '

# Original hand-plotted strokes, grouped in order of first use in the UI.
STROKES = {
    '启': '6071 23c3c62623 262a1c0e 49c9ce4e49',
    '动': '1161 0474 340c6b 586d 74e4ddceae 90978a6c4e',
    '管': '3003 2161 3143 9063 81e1 a1b3 6374 1615d5d6 373e 37b7b939 3bcbce3e',
    '理': '0151 1656 313b 0d5b 71d1d77771 74d4 a1ad 7ada 5ded',
    '器': '1151541411 91d1d49491 07e7 7577590a 8799ea a5b6 1b5b5e1e1b 9bdbde9e9b',
    '系': 'c06112 622585 a319c8 a6da 797d6e5e 4b1e abde',
    '统': SILK + '9091 63e3 9377d7 b5e8 878b7d5e b7bdceeeec',
    '进': WALK + '54e4 58e8 7078695b b0bb',
    '入': '416284a8cbee 84775a1e',
    '恢': '1316 303e 4456 53e3 8076684c3e a5a98c6e a9bcde 7789 e6c8',
    '复': '4004 32d2 34b4b83834 36b6 580c 3aba8c5d1e 4a7cbdee',
    '模': WOOD + '62e2 8083 c0c3 74d4d87874 76d6 6aea a8aa9c6e aabcee',
    '式': '03e3 9096abccdeec 1676 464b 0d8b b0d2',
    '快': '1316 303e 4456 63c3c8 48e8 9098896c4e 98bbde',
    '速': WALK + '52e2 65d5d86865 909c 985b a8db',
    '重': 'c05111 03e3 25c5c92925 27c7 717e 2bcb 0eee',
    '引': '0171751519 19797d6e4e d0de',
    '导': '21b1b424 212637c7d6d5 09e9 a7ad9e8e 3b5d',
    '关': '3042 b082 13d3 7378593b1e 07e7 7789acde',
    '机': WOOD + '71b1bdceeeec 717a6c4e',
    '高': '6071 02e2 34b4b63634 181e 18d8ddcebe 4aaaac4c4a',
    '级': SILK + '61c1a6e6cb9d6e 8186795e 8599bbde',
    '选': WALK + '7054 63d3 9096 46e6 76795b a6aabbdbebea',
    '项': '0151 313a 0c5a 61e1 a184 747b 74d4db a6aa9c6e bbddee',
    '返': WALK + 'd162 62665a4b 65d5b89a7b 7598bbeb',
    '回': '11d1dd1d11 44a4aa4a44',
    '设': SPEECH + '7281b1b4c5e5 717365 67d7ba9c6e 779bbdee',
    '备': '5004 32b2855607 4275a6e7 383ebeb838 3bbb 787e',
    '信': PERSON + '90a1 53e3 65d5 67d7 69d9dd6d69',
    '息': '7052 32b2b93932 34b4 37b7 2b0e 4b4d5eaebd 6a8c cbee',
    '分': '5017 90b4e7 36b6ad9e7e 565a3d1e',
    '区': '1ede 1e11d1 44bb b44b',
    '调': SPEECH + '616a5d4e 61e1eddece 73d3 a1a6 76d6 89c9cc8c89',
    '试': SPEECH + '53e3 a0a6bbdeec 5686 767b 5d9b c0e2',
    '本': '04e4 707e 74490c 74a9ec 3bbb',
    '次': '1133 0c48 8056 73e3c6 96998b6d4e 98acceee',
    '默': '0161660601 3139 1224 5244 0858 0a6a 0e1c 3c3e 5c5e 75e5 a0a8997e a7bcde c1e3',
    '认': SPEECH + '90968a6c4e 9699bcee',
    '参': '6033b3 91c4 06e6 745708 96b8ea 87693a a96b3c cc9d5e',
    '数': '0123 6143 0464 3037 3407 4466 0969 472b6d 594c0e a076 93e3 c39b6e 86acde',
    '当': '1134 d1a4 7076 16c6ce 19c9 1dcd',
    '前': '3042 b092 03e3 151e 15656d5e4e 1868 1b6b 959b d4ddcebe',
    '槽': WOOD + '61e1 8087 c0c7 63e3e76763 65e5 79d9dd7d79 7bdb',
    '位': PERSON + '90a2 53e3 668b c69d 4ded',
    '音': '6071 12d2 4346 b386 06e6 38b8be3e38 3bbb',
    '量': '30b0b43430 32b2 05e5 27c7cb2b27 29c9 777e 1cdc 0eee',
    '键': '2004 1141 1444 242d4b 0747 517155857a5e 588caded 92d2d696 84e4 b0bc 88d8 8aea',
    '择': HAND + '61d1a467 71a5e7 69e9 5cec a7ae',
    '电': '13d3d91913 16d6 707d8eceedeb',
    '源': WATER + '51e1 51584b3d 9274 74d4d87874 76d6 a8ad9e8e 8a6d cadc',
    '确': '0151 3108 25555c2c25 908265 82c2a5 75e5eddece 757b6e 78e8 7beb a5ae',
    '长': '404e8c 07e7 c18565 77abde',
    '按': HAND + '9091 6462e2e4 57e7 957ade c7aa8c5e',
    '三': '12d2 27c7 0ded',
    '秒': '6102 0555 303e 350a 3658 a0aa 8568 c4e7 d89c5e',
    '后': 'c122 2229190d 25e5 48d8de4e48',
    '松': WOOD + '9167 b0e6 a76dcd b9ee',
    '开': '11d1 07e7 41493b1e a1ae',
    '传': PERSON + '62d2 45e5 9068d8ab 8bde',
    '输': CART + 'a064 a0e4 84c4 666e 6999 66969d8e 6c9c b6bb e5eddece',
    '中': '13d3da1a13 707e',
    '等': '3003 2161 3143 9063 81e1 a1b3 25c5 7377 07e7 0aea a7ad9e8e 3b5d',
    '待': '4004 4409 363e 62d2 9095 45e5 49e9 b5bdae9e 6a8c',
    '连': WALK + '52e2 8056d6 969c 49e9',
    '接': HAND + '9091 62d2 7386 c396 56e6 59e9 976bde c9ab8d5e',
    '已': '11c1c727 252c3dcdedeb',
    '取': '0181 212c 616e 2464 2767 0d8b 83d3c88c6e 83a9ceee',
    '消': WATER + '5173 d1b3 9095 555e 55d5ddcebe 58d8 5bdb',
    '处': '4017 3373592d0e 255a8dbeee 909c a4e8',
    '完': '6071 1412d2d4 35b5 08e8 484b2d0e 989daeceedeb',
    '成': '23e3 232a1d0e 26666b5c4c 80869abddeec d6aa7d5e b0d2',
    '失': '5016 34c4 7078593b1e 08e8 78abde',
    '败': '111a 11555a 333a2c0e 4b6e a066 83e3 c3ba8d6e 76aade',
    '请': SPEECH + '61e1 73d3 55e5 a0a5 676e 67d7ddcebe 69d9 6bdb',
    '操': HAND + '71c1c37371 5585885855 a5e5e8a8a5 5aea 999e 9a5e 9aee',
    '作': PERSON + '8056 73e3 737e 77d7 7bdb',
    '菜': '01e1 4042 a0a2 c34515 2648 6678 d5a8 09e9 787e 794c0e 79acee',
    '单': '3143 b193 24c4ca2a24 27c7 747e 0cec',
    '就': '3041 0282 1474771714 474d3e2e 2a0d 6a7c 85e5 a0a69b7e b7bdceedec d1e3',
    '绪': SILK + '73d3 9096 56e6 d18a5b 89d9de8e89 8bdb',
    '仅': PERSON + '52d2c79b5e 5289abde',
    '有': '02e2 7009 454e 45c5cdbeae 48c8 4bcb',
    '效': '3041 0383 2507 5577 266c 675a3c0e a076 93e3 c3ba8d6e 86aade',
    '上': '707d 76d6 0ded',
    '内': '131e 13d3ddcebe 7076593b 7799bb',
    '核': WOOD + '9091 62e2 9377b6 d59a6c d89c6e abee',
    '跟': FOOT + '81d1d78781 84d4 878eab 98bcee e9bb',
    '踪': FOOT + 'a0b1 7472e2e4 85d5 68e8 a8ad9e8e 8a6d caed',
    '检': WOOD + 'a055 a0e5 85c5 678a 989b d7ad 6ded',
    '测': WATER + '4149 418189 636a5c3e 7a9d b2bb e0eddece',
    '语': SPEECH + '61e1 9167 64d4d7 57e7 69d9de6e69',
    '言': '6071 02e2 24c4 27c7 29c9ce2e29',
    '文': '6072 03e3 33689bde b3875b0e',
    '英': '02e2 4044 a0a4 2926c6c9 7479593b0e 09e9 79acee',
    '自': '7052 32b2be3e32 36b6 3aba',
    '旋': '3041 0373 332a0e 36565d4e3e 9065 82e2 76e6d8 a6ad aada 797c5e 7bacceee',
    '转': CART + '72d2 55e5 a078d8ab 8bde',
    '其': '12d2 404a a0aa 45a5 48a8 0aea 5c1e 9cde',
    '它': '6071 1513d3d5 454d5ecedddb c68849',
    '缺': '2004 1151 0666 313c 181d5c 585d 73d3d8 68e8 a0a8997c5e a8bbde',
    '无': '12d2 06e6 7268492c0e 868d9ecedddb',
    '不': '11d1 91743709 747e 96db',
    '可': '01e1 b1bdae8e 25858a2a25',
    '用': '21291c0e 21d1ddcebe 25d5 29d9 717e',
    '来': '12d2 3446 b496 07e7 707e 774a0d 77aaed',
    '逻': WALK + '51e1e45451 8184 b1b4 856748 76d6b99b5c 789a',
    '辑': CART + '71d1d47471 56e6 868c c6ce 88c8 8aca 6deb',
    '载': '1181 4043 03e3 9096aabcdeec d6bb8e b0d2 0585 431888 565e 0b9a',
    '体': PERSON + '54e4 a0ae a47a4c a4c9ec 7bdb',
    '非': '505e 909e 1353 1656 0959 93d3 96d6 99e9',
    '空': '6071 1412d2d4 5417 94d7 38b8 787d 0ded',
    '标': WOOD + '71d1 56e6 a6ad9e8e 886c c8ed',
    '准': '1133 0d48 8047 636e 90b2 63e3 a3ad 66d6 69d9 6ded',
    '未': '13d3 06e6 707e 764a0d 76aaed',
    '知': '3005 2373 0787 43482b0e 485a7d 93d3dc9c93',
    '容': '6071 1412d2d4 5417 94d7 76490b 76a9eb 3ababe3e3a',
    '白': '7053 23c3cd2d23 28c8',
    '损': HAND + '71d1d47471 666b 66e6eb a8ab9d5e bcee',
    '坏': '0464 303b 0c6a 61e1 b18558 a4ae c6ea',
}


def raster(paths):
    rows = [0] * 16
    for path in paths.split():
        assert len(path) >= 4 and len(path) % 2 == 0, path
        points = [int(v, 16) for v in path]
        assert max(points) < 15, path
        x, y = points[:2]
        rows[y] |= 0x8000 >> x
        for u, v in zip(points[2::2], points[3::2]):
            n = max(abs(u - x), abs(v - y))
            for i in range(1, n + 1):
                a = x + ((u - x) * i + n // 2) // n
                b = y + ((v - y) * i + n // 2) // n
                rows[b] |= 0x8000 >> a
            x, y = u, v
    return tuple(rows)


def generate():
    required = set(''.join(LABELS.split()))
    assert required == STROKES.keys(), required ^ STROKES.keys()
    glyphs = {ch: raster(STROKES[ch]) for ch in sorted(required)}
    assert len(set(glyphs.values())) == len(required)
    entries = []
    for ch, rows in glyphs.items():
        bits = ','.join('0x%04x' % row for row in rows)
        entries.append('\t{0x%04x,{%s}}, /* %s */' % (ord(ch), bits, ch))
    return '''/* Original 16x16 menu lettering. Generated by tools/talih/gen_zh.py. */
#ifndef TALIH_ZH_H
#define TALIH_ZH_H

#include <stdint.h>

/* Top row first, bit 15 at the left. ASCII stays with the existing font. */
static const uint16_t *talih_zh_glyph(unsigned codepoint)
{
	static const struct {
		uint16_t code;
		uint16_t rows[16];
	} glyphs[] = {
%s
	};
	unsigned lo = 0, hi = sizeof(glyphs) / sizeof(glyphs[0]);

	while (lo < hi) {
		unsigned mid = lo + (hi - lo) / 2;
		if (codepoint == glyphs[mid].code)
			return glyphs[mid].rows;
		if (codepoint < glyphs[mid].code)
			hi = mid;
		else
			lo = mid + 1;
	}
	return 0;
}

#endif
''' % '\n'.join(entries)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    text = generate()
    if args.check:
        if HEADER.read_text(encoding='utf-8') != text:
            raise SystemExit('Regenerate ' + str(HEADER))
    else:
        HEADER.write_bytes(text.encode('utf-8'))
    print('%d glyphs, %d bytes of table data' % (len(STROKES), len(STROKES) * 34))
