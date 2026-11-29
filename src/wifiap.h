/*
 * wifiap.h - WiFi AP 试验（只为验证 SuperMini 的射频能不能用）
 *
 * 目的：把发射功率压到 8.5dBm，起一个 AP，看手机能否扫到/连上。
 * 不做网页、不传文件，纯诊断；验证通过后再决定要不要接回传书/配置。
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>

bool wifiApStart(const char *ssid, const char *pass, int channel);
void wifiApStop();
void wifiApPoll();                 /* 主循环里调，打印状态变化 */
bool wifiApOn();
const char *wifiApIp();
int  wifiApClients();

/* 扫描周边热点，结果写进 out（多行文本），返回数量 */
int  wifiScan(char *out, size_t n);
