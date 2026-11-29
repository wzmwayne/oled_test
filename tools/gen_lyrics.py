#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""lyrics.txt -> lyrics_data.h —— PV 的字幕表。

lyrics.txt 每行一句，格式（三种都认）：
    00:15.200<TAB>第一句
    00:15.200 第一句
    [00:15.200]第一句

双语 LRC 用 " | " 分隔原文与译文，**只保留原文**（右边的译文丢弃）：
    [00:15.200]Switch on the power line | 接上电源

时间是从开场算起的 mm:ss.mmm；空行和 # 开头、以及 "作曲 :"/"作词 :"
这类元信息行会被跳过。生成按时间升序的 C 表 { ms, 原文, 译文 }。
"""
import os
import re
import sys

# 两种写法：[mm:ss.mmm]文本   或   mm:ss.mmm<TAB>文本
PAT = re.compile(r'^\s*(?:\[(\d{1,2}):(\d{2})(?:[.,](\d{1,3}))?\]'
                 r'|(\d{1,2}):(\d{2})(?:[.,](\d{1,3}))?[\s\t]+)(.*)$')


def esc(s: str) -> str:
    out = []
    for ch in s:
        if ch == '\\':
            out.append('\\\\')
        elif ch == '"':
            out.append('\\"')
        else:
            out.append(ch)
    return ''.join(out)


def main():
    src = sys.argv[1] if len(sys.argv) > 1 else 'lyrics.txt'
    dst = sys.argv[2] if len(sys.argv) > 2 else 'lyrics_data.h'

    rows = []
    if os.path.exists(src):
        for ln in open(src, encoding='utf-8'):
            ln = ln.rstrip('\n\r')
            if not ln.strip() or ln.lstrip().startswith('#'):
                continue
            m = PAT.match(ln)
            if not m:
                print('跳过无法解析的行: %r' % ln[:40])
                continue
            g = m.groups()
            mm, ss, ms = (g[0], g[1], g[2]) if g[0] is not None else (g[3], g[4], g[5])
            text = g[6]
            ms = (ms or '0').ljust(3, '0')[:3]
            t = int(mm) * 60000 + int(ss) * 1000 + int(ms)
            text = text.strip()
            if ' : ' in text and len(text) < 20:      # 作曲 : 无 / 作词 : 无
                continue
            main, _, _zh = text.partition(' | ')      # 译文不要
            rows.append((t, main.strip()))

    rows.sort(key=lambda r: r[0])
    with open(dst, 'w', encoding='utf-8') as f:
        f.write('// 由 tools/gen_lyrics.py 生成，勿手改（改 lyrics.txt 重新生成）\n')
        f.write('#pragma once\n#include <stdint.h>\n\n')
        f.write('typedef struct { uint32_t ms; const char *txt; } Lyric;\n\n')
        f.write('#define LYR_N %d\n' % len(rows))
        if rows:
            f.write('static const Lyric LYR[LYR_N] = {\n')
            for t, main in rows:
                f.write('  { %u, "%s" },\n' % (t, esc(main)))
            f.write('};\n')
        else:
            f.write('static const Lyric LYR[1] = { { 0, "" } };\n')
    print('lyrics: %d 句 -> %s' % (len(rows), dst))


if __name__ == '__main__':
    main()
