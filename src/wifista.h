/*
 * wifista.h - WiFi 站点（STA）连接、扫描、校时、下载
 *
 * 与网页配置（AP 模式）共用同一套射频：进入 WiFi 应用 / 网页配置前必须
 * 先把另一个关掉（webcfgEnd() / wifiStaAbort()），否则会互相踢掉。
 *
 * 已保存网络存在 LittleFS 的 /wifi.json（最多 WF_MAX_SAVED 个）：
 *   {"n":[{"s":"ssid","p":"pass"}]}
 * 口令可以为空（开放网络）。
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

#define WF_MAX_SAVED 4
#define WF_SSID_MAX  32
#define WF_PASS_MAX  63
#define WF_SCAN_MAX  24

/* 挂载 LittleFS 之后调用一次：读 /wifi.json 与"被禁用"标记 */
void wifiStaBegin();

/* ---- 手动禁用（存 NVS）----
 * 禁用后：不自动连、不扫描、不校时、不拉课表；射频也会关掉。
 * 只有再进来点"启用"才恢复。 */
bool wifiStaDisabled();
void wifiStaSetDisabled(bool off);
/* 主循环调用：连接状态机。不要在读大文件/画帧里调，很快 */
void wifiStaPoll();
/* 主循环调用：连上后若还没校时，做一次 SNTP（最多阻塞 3 秒） */
void wifiStaSyncStep();

/* ---- 已保存网络 ---- */
int         wifiStaCount();
const char *wifiStaSsid(int i);
const char *wifiStaPass(int i);
int         wifiStaFind(const char *ssid);          /* 没存过返回 -1 */
bool        wifiStaAdd(const char *ssid, const char *pass, bool connectNow);
bool        wifiStaDel(int i);

/* ---- 连接 ---- */
bool        wifiStaRadioOn();        /* 射频正在被 STA 用（连接中/已连） */
bool        wifiStaConnected();
const char *wifiStaCurSsid();
const char *wifiStaIp();
int         wifiStaRssi();          /* dBm，没连返回 0 */
int         wifiStaLastStatus();    /* WL_* 状态码，诊断用 */
int         wifiStaStateText(char *buf, size_t n);  /* 写状态文案，返回状态码 */
bool        wifiStaConnecting();

int  wifiStaConnectIndex(int i);     /* 0 已发起，-1 参数错 */
void wifiStaConnectBest();           /* 开机自动连：按保存顺序试第一个 */
void wifiStaAbort();                 /* 放弃连接（不动射频，调用方负责模式） */

/* ---- 扫描（同步，1~2 秒）----
 * 结果自己存一份拷贝后立刻释放驱动侧内存，避免占住几十 KB 堆。 */
int         wifiStaScan();
int         wifiStaScanCount();
const char *wifiStaScanSsid(int i);
int         wifiStaScanRssi(int i);
bool        wifiStaScanOpen(int i);  /* true = 不需要口令 */

/* ---- 校时 ---- */
bool wifiTimeSync();

/* ---- 下载到文件（只支持 http://；https 返回 -2 占位）----
 * 返回写入字节数；负值：-1 没联网 -2 只支持 http -3 连接失败 -4 空间不足 -5 内存不足 */
int  netFetchToFile(const char *url, const char *path);
bool netHttpsReady();               /* TLS 占位，恒 false */
bool netReaderSyncProgress();       /* 阅读进度同步占位，恒 false */
