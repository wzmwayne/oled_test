#!/bin/sh
# 编译 esp32c3_timer 固件 -> 合并字库 -> 同步到 /sdcard/Download
# 用法: ./refresh.sh    或   ./refresh.sh &   （后台）
set -e

FQBN="esp32:esp32:esp32c3:CDCOnBoot=cdc"
ROOT="/home/wayne/date/oled_test"
SKETCH="$ROOT/esp32c3_timer"
BUILD="$ROOT/.build"
DEST="/sdcard/Download/esp32c3timer/bin"
ESTOOL="$HOME/.arduino15/packages/esp32/tools/esptool_py/5.3.0-cn/esptool"
export PATH="$HOME/bin:$PATH"

MAXSIZE=1638400          # 自定义分区表 app0 = 1.5625MB（写大了会盖掉 font 分区）
CACHE=ccache             # platform.txt 已插入 {compiler.cache_cmd} 占位符

echo "==> 编译"
S=$(date +%s)
arduino-cli compile -j "$(nproc)" --build-path "$BUILD" \
    --build-property "upload.maximum_size=$MAXSIZE" \
    --build-property "compiler.cache_cmd=$CACHE" \
    --fqbn "$FQBN" "$SKETCH"
E=$(date +%s)
echo "==> 编译完成，用时 $((E-S)) 秒"
ccache -s 2>/dev/null | grep -E 'Hits|Misses|cache size' | sed 's/^/    /'

[ -f "$BUILD/esp32c3_timer.ino.bin" ] || { echo "找不到 app 产物"; exit 1; }
[ -f "$ROOT/font.bin" ]            || { echo "找不到 font.bin"; exit 1; }

echo "==> 合并字库进完整镜像"
"$ESTOOL" --chip esp32c3 merge-bin \
    -o "$BUILD/esp32c3timer-full-font.bin" \
    --pad-to-size 4MB \
    --flash-mode dio --flash-freq 80m --flash-size 4MB \
    0x0      "$BUILD/esp32c3_timer.ino.bootloader.bin" \
    0x8000   "$BUILD/esp32c3_timer.ino.partitions.bin" \
    0xe000   "$BUILD/boot_app0.bin" \
    0x10000  "$BUILD/esp32c3_timer.ino.bin" \
    0x1A0000 "$ROOT/font.bin" >/dev/null

mkdir -p "$DEST"
cp -f "$BUILD/esp32c3timer-full-font.bin" "$DEST/esp32c3timer-full.bin"
cp -f "$BUILD/esp32c3_timer.ino.bin"     "$DEST/esp32c3timer-app.bin"
cp -f "$BUILD/boot_app0.bin"             "$DEST/boot_app0.bin"
cp -f "$ROOT/font.bin"                   "$DEST/font.bin"

echo "==> 已同步到 $DEST"
ls -lh "$DEST"

