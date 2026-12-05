#ifndef WLAN_H
#define WLAN_H

#include <stdint.h>

#define WLAN_SSID_MAX 32
#define WLAN_MAX_APS  8
#define WLAN_PASS_MAX 64

/* 一个模拟接入点（QEMU 没有无线网卡，由内核提供可测试的虚拟 WLAN）。 */
struct wlan_ap_info {
    char    ssid[WLAN_SSID_MAX + 1];
    uint8_t secured;        /* 1 = WPA2-PSK */
    uint8_t connected;
    int8_t  signal;         /* dBm */
    uint8_t channel;
    char    security[12];   /* "WPA2" / "OPEN" */
    uint8_t reserved[3];
};

struct wlan_status {
    uint32_t connected;
    char     ssid[WLAN_SSID_MAX + 1];
    uint8_t  secured;
    int8_t   signal;
    uint8_t  reserved[2];
    char     security[12];
    uint32_t ip_be;
    uint32_t gateway_be;
    uint32_t dns_be;
    uint32_t reserved2;
};

void wlan_init(void);
int  wlan_is_enabled(void);
void wlan_set_enabled(int on);
int  wlan_scan(struct wlan_ap_info *out, int max);
int  wlan_connect(const char *ssid, const char *password);
int  wlan_disconnect(void);
void wlan_get_status(struct wlan_status *out);

#endif
