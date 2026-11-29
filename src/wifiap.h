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
/* 用给定口令起 AP（口令为空=开放网络，短于 8 位会被自动置空） */
void wifiApStop();
void wifiApPoll();                 /* 主循环里调，打印状态变化 */
bool wifiApOn();
const char *wifiApIp();
int  wifiApClients();
