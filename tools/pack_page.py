#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""tools/webpage.html -> esp32c3_timer/src/webpage_gz.h（raw deflate + C 数组）。

固件里用 ROM 的 tinfl 解压后再发，比内联明文省一半多 flash。
"""
import os
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def main():
    src = os.path.join(HERE, 'webpage.html')
    dst = os.path.join(ROOT, 'esp32c3_timer', 'src', 'webpage_gz.h')
    raw = open(src, 'rb').read()
    c = zlib.compressobj(9, zlib.DEFLATED, -14)     # raw deflate，与 tinfl 对应
    blob = c.compress(raw) + c.flush()

    with open(dst, 'w', encoding='utf-8') as f:
        f.write('// 由 tools/pack_page.py 生成，勿手改（改 tools/webpage.html 重新生成）\n')
        f.write('#pragma once\n#include <stdint.h>\n\n')
        f.write('#define WEBPAGE_LEN    %d\n' % len(raw))
        f.write('#define WEBPAGE_GZ_LEN %d\n\n' % len(blob))
        f.write('static const uint8_t WEBPAGE_GZ[WEBPAGE_GZ_LEN] = {\n')
        for i in range(0, len(blob), 16):
            f.write('  ' + ','.join(str(b) for b in blob[i:i + 16]) + ',\n')
        f.write('};\n')
    print('page %d -> %d bytes (%.0f%%)' % (len(raw), len(blob), 100.0 * len(blob) / len(raw)))


if __name__ == '__main__':
    main()
