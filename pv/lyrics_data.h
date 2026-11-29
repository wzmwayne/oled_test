// 占位表：没有歌词时编译用。
// 把歌词写进 lyrics.txt，再用 tools/gen_lyrics.py 生成真正的表：
//   python3 tools/gen_lyrics.py lyrics.txt pv/lyrics_data.h
#pragma once
#include <stdint.h>

typedef struct { uint32_t ms; const char *txt; } Lyric;

#define LYR_N 0
static const Lyric LYR[1] = { { 0, "" } };
