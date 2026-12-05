/* 虚拟 WLAN 驱动 / 管理。
 *
 * QEMU 默认没有无线网卡，因此这里实现一个可测试的软件 WLAN：
 *   - 提供固定的接入点列表（开放 / WPA2-PSK）；
 *   - 密码校验通过后进入"已连接"状态；
 *   - 供设置应用通过系统调用扫描与连接。
 * 真正接入网络仍使用 eth0 的 net_proto 栈，无线状态只影响 UI。
 */
#include <wlan.h>
#include <net_proto.h>
#include <string.h>
#include <errno.h>

struct wlan_ap {
    const char *ssid;
    const char *password;
    int secured;
    int signal;
    int channel;
};

static const struct wlan_ap g_aps[] = {
    { "HeliumOS-5G", "helium123",  1, -42, 149 },
    { "MethylLab",   "methyl2026", 1, -58,  44 },
    { "Cafe-Guest",  "",           0, -66,   6 },
    { "HOME-2.4G",   "12345678",   1, -73,  11 },
    { "PRINTER-3F",  "print4321",  1, -81,   1 },
};
#define AP_COUNT ((int)(sizeof(g_aps) / sizeof(g_aps[0])))

static int g_enabled = 1;
static int g_connected = -1;     /* 索引；-1 = 未连接 */

void wlan_init(void) {
    g_enabled = 1;
    g_connected = -1;
}

int wlan_is_enabled(void) { return g_enabled; }

void wlan_set_enabled(int on) {
    g_enabled = on ? 1 : 0;
    if (!g_enabled) g_connected = -1;
}

int wlan_scan(struct wlan_ap_info *out, int max) {
    if (!out || max <= 0) return 0;
    if (!g_enabled) return 0;
    int n = AP_COUNT < max ? AP_COUNT : max;
    for (int i = 0; i < n; i++) {
        memset(&out[i], 0, sizeof(out[i]));
        strncpy(out[i].ssid, g_aps[i].ssid, WLAN_SSID_MAX);
        out[i].secured = (uint8_t)g_aps[i].secured;
        out[i].connected = (uint8_t)(g_connected == i);
        out[i].signal = (int8_t)g_aps[i].signal;
        out[i].channel = (uint8_t)g_aps[i].channel;
        strncpy(out[i].security, g_aps[i].secured ? "WPA2" : "OPEN", 11);
    }
    return n;
}

int wlan_connect(const char *ssid, const char *password) {
    if (!g_enabled) return ENODEV;
    if (!ssid || !ssid[0]) return EINVAL;
    if (strlen(ssid) > WLAN_SSID_MAX) return EINVAL;

    int idx = -1;
    for (int i = 0; i < AP_COUNT; i++) {
        if (strcmp(ssid, g_aps[i].ssid) == 0) { idx = i; break; }
    }
    if (idx < 0) return ENOENT;

    if (g_aps[idx].secured) {
        if (!password) return EACCES;
        size_t plen = strlen(password);
        if (plen < 8 || plen > 63) return EACCES;
        if (strcmp(password, g_aps[idx].password) != 0) return EACCES;
    }
    g_connected = idx;
    return 0;
}

int wlan_disconnect(void) {
    if (g_connected < 0) return ENOENT;
    g_connected = -1;
    return 0;
}

void wlan_get_status(struct wlan_status *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->ip_be = net_get_ip();
    out->gateway_be = net_get_gw();
    out->dns_be = net_get_dns();
    if (g_connected >= 0 && g_connected < AP_COUNT) {
        out->connected = 1;
        strncpy(out->ssid, g_aps[g_connected].ssid, WLAN_SSID_MAX);
        out->secured = (uint8_t)g_aps[g_connected].secured;
        out->signal = (int8_t)g_aps[g_connected].signal;
        strncpy(out->security,
                g_aps[g_connected].secured ? "WPA2" : "OPEN", 11);
    }
}
