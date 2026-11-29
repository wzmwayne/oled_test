#!/usr/bin/env python3
"""tools/gen_ascii_pdf.py - 生成一页 A4 竖版的 ASCII/二进制对照表

只用标准库拼 HTML，再用 chromium --headless 打成 PDF（见 refresh.sh 里的用法）。
"""
import html
import os
import subprocess
import sys

OUT = sys.argv[1] if len(sys.argv) > 1 else "docs/ascii-binary.pdf"

NAMES = {
    0x08: "退格", 0x0A: "换行", 0x0D: "回车", 0x7F: "删除",
}

rows = []
for cp in range(0x20, 0x7F):
    ch = chr(cp)
    bits = format(cp, "08b")
    bits = bits[:4] + "&nbsp;" + bits[4:]
    shown = "&#9251;" if cp == 0x20 else html.escape(ch)   # ␣ 表示空格
    cls = "z" if ((cp - 0x20) // 8) % 2 else ""
    rows.append(
        f'<tr class="{cls}"><td class="b">{bits}</td>'
        f'<td class="h">{cp:02X}</td><td class="d">{cp}</td>'
        f'<td class="c">{shown}</td></tr>'
    )

body = "\n".join(rows)

doc = f"""<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<title>ASCII 二进制对照表</title>
<style>
  @page {{ size: A4 portrait; margin: 0; }}
  html, body {{ margin: 0; padding: 0; }}
  body {{
    font-family: "DejaVu Sans Mono", "Noto Sans Mono CJK SC", monospace;
    color: #111; -webkit-print-color-adjust: exact; print-color-adjust: exact;
  }}
  .page {{ width: 210mm; height: 297mm; box-sizing: border-box;
           padding: 7mm 14mm 6mm 14mm; }}
  h1 {{ font-family: "DejaVu Sans", "Noto Sans CJK SC", sans-serif;
        font-size: 15pt; font-weight: 700; margin: 0 0 1.2mm 0; letter-spacing: .2px; }}
  .sub {{ font-family: "DejaVu Sans", "Noto Sans CJK SC", sans-serif;
          font-size: 7.6pt; color: #555; margin: 0 0 2.4mm 0; }}
  table {{ border-collapse: collapse; width: 120mm; table-layout: fixed; }}
  th {{ font-family: "DejaVu Sans", "Noto Sans CJK SC", sans-serif;
        font-size: 6.4pt; font-weight: 600; color: #666; text-align: left;
        padding: 0 0 1mm 0; border-bottom: .35mm solid #333; }}
  th.b {{ width: 44mm; }} th.h {{ width: 17mm; }} th.d {{ width: 17mm; }} th.c {{ width: 40mm; }}
  td {{ font-size: 7.2pt; line-height: 2.68mm; height: 2.68mm; padding: 0;
        vertical-align: middle; }}
  td.b {{ letter-spacing: .35px; }}
  td.c {{ font-size: 7.9pt; }}
  tr.z {{ background: #f0f0f0; }}
  .cjk {{ font-family: "Noto Sans CJK SC", sans-serif; }}
  .note {{ font-family: "DejaVu Sans", "Noto Sans CJK SC", sans-serif;
           font-size: 6.8pt; color: #333; margin-top: 2.6mm; line-height: 1.5; }}
  .note b {{ font-family: "DejaVu Sans Mono", monospace; font-weight: 700; }}
  .sig {{ font-family: "DejaVu Sans", "Noto Sans CJK SC", sans-serif;
          font-size: 6.2pt; color: #999; margin-top: 1.6mm; }}
</style></head>
<body><div class="page">
  <h1>ASCII 二进制对照表</h1>
  <p class="sub">可打印区 0x20–0x7E（十进制 32–126），按码位顺序纵向排列；二进制共 8 位，高位在左。</p>
  <table>
    <tr><th class="b">二进制（128 64 32 16 8 4 2 1）</th><th class="h">十六进制</th>
        <th class="d">十进制</th><th class="c">字符</th></tr>
    {body}
  </table>
  <p class="note">
    <b>&#9251;</b> 表示空格（0x20）。设备输入法：凑满 8 位按 <b>#</b> 转成一个字符；<br>
    转出 <b>00001000</b>（0x08 退格）或 <b>01111111</b>（0x7F 删除）删掉最后一个字符，
    转出 <b>00001101</b>（0x0D 回车）或 <b>00001010</b>（0x0A 换行）为提交。
  </p>
  <p class="sig">OLED 桌面时钟 · 4 键二进制输入法参考卡</p>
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
