#!/usr/bin/env python3
"""tools/gen_ascii_pdf.py - 一页 A4 竖版 ASCII/二进制对照卡（双列）

列布局：二进制 / 十六进制 / 十进制 / 字符 / 字符名（只给符号，字母数字没有名字）。
只用标准库拼 HTML，再交给 chromium --headless 打印成 PDF。
"""
import html
import os
import subprocess
import sys

OUT = sys.argv[1] if len(sys.argv) > 1 else "docs/ascii-binary.pdf"

# 只给"看不出叫什么"的符号起名；字母数字本身就有名字，不再重复
NAMES = {
    0x20: "空格",        0x21: "感叹号",    0x22: "双引号",
    0x23: "井号",        0x24: "美元符",    0x25: "百分号",
    0x26: "和号",        0x27: "单引号",    0x28: "左圆括号",
    0x29: "右圆括号",    0x2A: "星号",      0x2B: "加号",
    0x2C: "逗号",        0x2D: "连字符",    0x2E: "句点",
    0x2F: "斜杠",        0x3A: "冒号",      0x3B: "分号",
    0x3C: "小于号",      0x3D: "等号",      0x3E: "大于号",
    0x3F: "问号",        0x40: "at 符",     0x5B: "左方括号",
    0x5C: "反斜杠",      0x5D: "右方括号",  0x5E: "脱字符",
    0x5F: "下划线",      0x60: "反引号",    0x7B: "左花括号",
    0x7C: "竖线",        0x7D: "右花括号",  0x7E: "波浪号",
}


def row(cp, lo, phase):
    bits = format(cp, "08b")
    bits = bits[:4] + "&nbsp;" + bits[4:]
    shown = "&#9251;" if cp == 0x20 else html.escape(chr(cp))
    name = NAMES.get(cp, "")
    cls = "z" if ((cp - lo) % 2) == phase else ""
    chcls = "glyph sym" if name else "glyph"
    return (f'<tr class="{cls}"><td class="b">{bits}</td>'
            f'<td class="h">{cp:02X}</td><td class="d">{cp}</td>'
            f'<td class="c"><span class="{chcls}">{shown}</span></td>'
            f'<td class="n">{name}</td></tr>')


def table(lo, hi, phase):
    """phase=0/1：只决定黑白条纹从哪一行开始，两列错开"""
    rows = "\n".join(row(cp, lo, phase) for cp in range(lo, hi + 1))
    return f"""<table>
    <thead><tr><th class="b">二进制</th><th class="h">HEX</th>
      <th class="d">DEC</th><th class="c">字符</th><th class="n">字符名</th></tr></thead>
    <tbody>
{rows}
    </tbody></table>"""


doc = f"""<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<title>ASCII 二进制对照表</title>
<style>
  @page {{ size: A4 portrait; margin: 0; }}
  html, body {{ margin: 0; padding: 0; }}
  body {{ color: #111; -webkit-print-color-adjust: exact; print-color-adjust: exact;
         font-family: "DejaVu Sans Mono", "Noto Sans Mono CJK SC", monospace; }}
  .page {{ width: 210mm; height: 297mm; box-sizing: border-box; padding: 8mm 12mm 5mm 12mm;
           display: flex; flex-direction: column; }}
  h1 {{ font-family: "DejaVu Sans", "Noto Sans CJK SC", sans-serif;
        font-size: 17pt; font-weight: 700; margin: 0 0 1.6mm 0; }}
  .sub {{ font-family: "DejaVu Sans", "Noto Sans CJK SC", sans-serif;
          font-size: 8.6pt; color: #555; margin: 0 0 3.4mm 0; }}
  .ctl {{ display: grid; grid-template-columns: 24mm repeat(4, 1fr); gap: 1.6mm;
          align-items: center; margin: 0 0 2.8mm 0; padding: 1.2mm 1.6mm;
          background: #f2f2f2; border-left: .9mm solid #333;
          font-family: "DejaVu Sans Mono", "Noto Sans CJK SC", monospace;
          font-size: 7.9pt; white-space: nowrap; }}
  .ctlt {{ font-family: "DejaVu Sans", "Noto Sans CJK SC", sans-serif;
           font-size: 7.2pt; color: #666; }}
  .chip b {{ font-weight: 700; }}
  .chip em {{ font-family: "Noto Sans CJK SC", "DejaVu Sans", sans-serif;
              font-style: normal; font-size: 7.8pt; }}
  .cols {{ display: flex; gap: 6mm; }}
  table {{ border-collapse: collapse; table-layout: fixed; width: 90mm; }}
  th {{ font-family: "DejaVu Sans", "Noto Sans CJK SC", sans-serif;
        font-size: 7.2pt; font-weight: 600; color: #777; text-align: left;
        padding: 0 0 1.1mm 0; border-bottom: .4mm solid #333; }}
  th.b {{ width: 22.5mm; }} th.h {{ width: 10mm; }} th.d {{ width: 10mm; }}
  th.c {{ width: 10mm; text-align: center; }} th.n {{ width: 37.5mm; }}
  td {{ font-size: 10.4pt; height: 5.45mm; line-height: 5.45mm; padding: 0 0 0 1.4mm;
        vertical-align: middle; }}
  /* 列分割线：二进制 | HEX | DEC | 字符 | 字符名 */
  th + th, td + td {{ border-left: .22mm solid #c2c2c2; }}
  th.b, td.b {{ padding-left: 0; }}
  th:last-child, td:last-child {{ padding-right: 1mm; }}
  td.b {{ letter-spacing: .3px; }}
  td.h, td.d {{ color: #333; }}
  td.c {{ text-align: center; }}
  .glyph {{ font-family: "DejaVu Sans", "DejaVu Sans Mono", monospace;
            font-size: 12pt; font-weight: 600; }}
  .sym {{ color: #000; }}
  td.n {{ font-family: "Noto Sans CJK SC", "DejaVu Sans", sans-serif;
          font-size: 8pt; color: #4a4a4a; }}
  tr.z {{ background: #d9d9d9; }}
  .note {{ font-family: "DejaVu Sans", "Noto Sans CJK SC", sans-serif;
           font-size: 7.4pt; color: #333; margin-top: auto; padding-top: 3mm;
           line-height: 1.65; }}
  .note b {{ font-family: "DejaVu Sans Mono", monospace; font-weight: 700; }}
  .sig {{ font-family: "DejaVu Sans", "Noto Sans CJK SC", sans-serif;
          font-size: 6.8pt; color: #999; margin-top: 1.6mm; }}
</style></head>
<body><div class="page">
  <h1>ASCII 二进制对照表</h1>
  <div class="ctl">
    <span class="ctlt">控制字符</span>
    <span class="chip"><b>0000 1000</b> 08 <em>退格 BS</em></span>
    <span class="chip"><b>0000 1010</b> 0A <em>换行 LF</em></span>
    <span class="chip"><b>0000 1101</b> 0D <em>回车 CR</em></span>
    <span class="chip"><b>0111 1111</b> 7F <em>删除 DEL</em></span>
  </div>
  <div class="cols">
    {table(0x20, 0x4F, 1)}
    {table(0x50, 0x7E, 0)}
  </div>
</div></body></html>
"""

html_path = os.path.splitext(OUT)[0] + ".html"
os.makedirs(os.path.dirname(OUT) or ".", exist_ok=True)
with open(html_path, "w", encoding="utf-8") as f:
    f.write(doc)

cmd = ["chromium", "--headless=new", "--disable-gpu", "--no-sandbox",
       "--hide-scrollbars", "--no-pdf-header-footer",
       "--print-to-pdf=" + os.path.abspath(OUT),
       "file://" + os.path.abspath(html_path)]
r = subprocess.run(cmd, capture_output=True, text=True)
if r.returncode != 0:
    print(r.stdout[-800:]); print(r.stderr[-800:]); sys.exit(1)
print("wrote", OUT, os.path.getsize(OUT), "bytes")
