/*
 * webcfg.h - WiFi 网页配置（AP + 极简 HTTP）
 *
 * 和蓝牙配置等价的一套 HTTP 接口：设备信息、时间、课表、书籍。
 * AP 固定 8.5dBm（见 wifiap.cpp），WPA2 密码显示在屏幕上。
 */
#pragma once
#include <stdbool.h>

void webcfgBegin();                 /* 起 AP + HTTP 服务（随机 SSID/口令） */
void webcfgBeginEx(const char *ssid, const char *pass);   /* 用指定 SSID/口令 */
void webcfgPoll();                  /* 主循环每轮调：处理 HTTP 请求 */
void webcfgEnd();                   /* 关服务、关 AP */
bool webcfgOn();
bool webcfgFailed();                /* 上次启动是否失败 */
const char *webcfgSsid();
const char *webcfgPass();
const char *webcfgIp();
int  webcfgClients();
