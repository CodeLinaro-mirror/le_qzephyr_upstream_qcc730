/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "zephyr/kernel.h"
#include "zephyr/sys/clock.h"
#define DT_DRV_COMPAT qcom_qwifi_drv

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(qwifi_drv, CONFIG_WIFI_LOG_LEVEL);

#include <string.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_utils.h>
#include <zephyr/device.h>
#include <soc.h>
#include "qapi_lowpower.h"
#ifdef CONFIG_PM_DEVICE
#include <zephyr/pm/device.h>
#endif
#ifdef CONFIG_PM
#include <zephyr/pm/policy.h>
#include <zephyr/pm/pm.h>
#endif

#include "qapi_status.h"
#include <qwifi_api.h>
#include <libwifi.h>
#include <libwifi/wlan_defs.h>
#include "inc/qcom_wifi_mgmt.h"
#include "wlan_drv.h"
#include "wlan_qapi_helper.h"

#ifdef CONFIG_WIFI_NM
#include <zephyr/net/wifi_nm.h>
#endif
#include "wlan_qapi_helper.h"

#ifdef CONFIG_WIFI_QCOM_ENTERPRISE
#include "inc/qcom_wifi_enterprise_glue.h"
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE
#include "supp_api.h"
#endif
#endif

#ifdef CONFIG_WIFI_QCOM_WPS
#include "inc/qcom_wps_glue.h"
#endif

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN_USD
#include "qcc730_nan_de_glue.h"
#endif

#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT) && !defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_MINIMAL)
#include "supp_main.h"
#endif

#ifdef CONFIG_WIFI_QCOM_HOSTAP_ELOOP
#include "inc/qcom_hostap_eloop.h"
#endif

#define SCAN_MODE_BLOCKING 1
#define SCAN_MODE_UNBLOCKING 2
#define QCOM_MAX_DEVICES 2
#define EDGE_BAND_10MHz 10
#define CONFIG_WIFI_SAP_PRIORITY 81
/* Make sure the waiting time is less than 30ms to make zephyr policy block the suspending process when slab is exhausted.*/
#define WAIT_TIME_FOR_ALLOC_RX_BUF_MS 20

/* RSN Capabilities bits defined by IEEE 802.11.  Keep these local to the
 * driver because the public QAPI status exposes the raw FW RSN capability
 * value, while Zephyr exposes the derived MFP policy enum. */
#define QCOM_RSN_CAP_MFPR 0x0040U
#define QCOM_RSN_CAP_MFPC 0x0080U

static enum wifi_mfp_options qcom_rsn_cap_to_mfp(uint16_t rsn_cap)
{
    /* MFPR implies that PMF is required; check it before MFPC. */
    if (rsn_cap & QCOM_RSN_CAP_MFPR) {
        return WIFI_MFP_REQUIRED;
    }

    if (rsn_cap & QCOM_RSN_CAP_MFPC) {
        return WIFI_MFP_OPTIONAL;
    }

    return WIFI_MFP_DISABLE;
}

struct qwifi_bss_status_t {
    bool connected;
    uint8_t bssid[NET_ETH_ADDR_LEN];
    int ssid_length;
    char ssid[WIFI_SSID_MAX_LEN + 1];
};

struct qwifi_ap_status_t {
    int status;
    char ssid[WIFI_SSID_MAX_LEN + 1];
};

struct qwifi_drv_dev_data_t {
    uint8_t wlan_enabled;
    uint8_t active_device;
    qapi_WLAN_Crypt_Type_e e_cipher;
    scan_result_cb_t scan_cb;
    struct wifi_connect_req_params cfg_connect;
    struct qwifi_bss_status_t bss_status;
    struct qwifi_ap_status_t ap_status;
    struct net_if *iface;
    const struct device *dev;
    struct qcom_wifi_mgmt_ops qcom_wifi_cmd;
    k_timeout_t timeout;
    /* Persistent buffers for WPS PSK reconnect — cfg_connect.ssid/psk
     * point here so the pointers remain valid after wps_sync_cfg_connect(). */
    uint8_t wps_ssid_buf[WIFI_SSID_MAX_LEN];
    uint8_t wps_psk_buf[WIFI_PSK_MAX_LEN];
};

/* Ensure wps_psk_buf can hold the maximum WPS PSK key length.
 * wifi_connect_req_params.psk_length is documented as "Max 64" bytes. */
_Static_assert(sizeof(((struct qwifi_drv_dev_data_t *)0)->wps_psk_buf) >= WIFI_PSK_MAX_LEN,
               "wps_psk_buf must be at least 64 bytes (WPS PSK max)");

struct qwifi_drv_dev_cfg_t {
    int32_t scan_mode;
    int reserved;
};

static struct qwifi_drv_dev_data_t g_wifi_dev_data;
static struct qwifi_drv_dev_cfg_t g_wifi_dev_cfg = {
    .scan_mode = SCAN_MODE_UNBLOCKING,
};

#ifdef CONFIG_WIFI_QCOM_AUTO_DHCPV4
/*
 * DHCP work contexts.
 *
 * net_dhcpv4_start() / net_dhcpv4_stop() must NOT be called directly from
 * the WiFi driver event callbacks because those run in a context where the
 * net_mgmt callback lock may already be held, which would cause a deadlock.
 * Offload the calls to the system work queue instead.
 *
 * Each context embeds the target iface so that start and stop always
 * operate on the same interface.
 */
struct dhcp_start_work_ctx {
    struct k_work_delayable work;
    struct net_if *iface;
};

struct dhcp_stop_work_ctx {
    struct k_work work;
    struct net_if *iface;
};

static struct dhcp_start_work_ctx g_dhcp_start_ctx;
static struct dhcp_stop_work_ctx  g_dhcp_stop_ctx;

static void dhcp_start_work_handler(struct k_work *work)
{
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct dhcp_start_work_ctx *ctx =
        CONTAINER_OF(dwork, struct dhcp_start_work_ctx, work);

    if (ctx->iface) {
        LOG_INF("Starting DHCP client on iface %p", ctx->iface);
        net_dhcpv4_start(ctx->iface);
    }
}

static void dhcp_stop_work_handler(struct k_work *work)
{
    struct dhcp_stop_work_ctx *ctx =
        CONTAINER_OF(work, struct dhcp_stop_work_ctx, work);

    if (ctx->iface) {
        LOG_INF("Stopping DHCP client on iface %p", ctx->iface);
        net_dhcpv4_stop(ctx->iface);
    }
}
#endif /* CONFIG_WIFI_QCOM_AUTO_DHCPV4 */

void clear_wifi_busy(void);
#ifdef CONFIG_PM_DEVICE
static void wifi_activity_cb(PM_WLAN_ACTIVITY_STATUS activity);
extern qapi_Status_t qapi_WLAN_Activity_Register_CB(void (*callback)(PM_WLAN_ACTIVITY_STATUS));
#endif

static const uint32_t rate_index_to_kbps[] = {
    /* RateIndex 0-7, 802.11b rates */
    1000,   /* HAL_RT_IDX_11B_LONG_1_MBPS */
    2000,   /* HAL_RT_IDX_11B_LONG_2_MBPS */
    5500,   /* HAL_RT_IDX_11B_LONG_5_5_MBPS */
    11000,  /* HAL_RT_IDX_11B_LONG_11_MBPS */
    1000,   /* HAL_RT_IDX_11B_LONG_1_MBPS_DUP */
    2000,   /* HAL_RT_IDX_11B_SHORT_2_MBPS */
    5500,   /* HAL_RT_IDX_11B_SHORT_5_5_MBPS */
    11000,  /* HAL_RT_IDX_11B_SHORT_11_MBPS */
    
    /* RateIndex 8-15, 802.11a/g rates */
    6000,   /* HAL_RT_IDX_11A_6_MBPS */
    9000,   /* HAL_RT_IDX_11A_9_MBPS */
    12000,  /* HAL_RT_IDX_11A_12_MBPS */
    18000,  /* HAL_RT_IDX_11A_18_MBPS */
    24000,  /* HAL_RT_IDX_11A_24_MBPS */
    36000,  /* HAL_RT_IDX_11A_36_MBPS */
    48000,  /* HAL_RT_IDX_11A_48_MBPS */
    54000,  /* HAL_RT_IDX_11A_54_MBPS */
    
    /* RateIndex 16-23, 802.11n HT20 MCS0-7 (Long GI) */
    6500,   /* HAL_RT_IDX_MCS_1NSS_MM_6_5_MBPS */
    13000,  /* HAL_RT_IDX_MCS_1NSS_MM_13_MBPS */
    19500,  /* HAL_RT_IDX_MCS_1NSS_MM_19_5_MBPS */
    26000,  /* HAL_RT_IDX_MCS_1NSS_MM_26_MBPS */
    39000,  /* HAL_RT_IDX_MCS_1NSS_MM_39_MBPS */
    52000,  /* HAL_RT_IDX_MCS_1NSS_MM_52_MBPS */
    58500,  /* HAL_RT_IDX_MCS_1NSS_MM_58_5_MBPS */
    65000,  /* HAL_RT_IDX_MCS_1NSS_MM_65_MBPS */
    
    /* RateIndex 24-31, 802.11n HT20 MCS0-7 (Short GI) */
    7200,   /* HAL_RT_IDX_MCS_1NSS_MM_SG_7_2_MBPS */
    14400,  /* HAL_RT_IDX_MCS_1NSS_MM_SG_14_4_MBPS */
    21700,  /* HAL_RT_IDX_MCS_1NSS_MM_SG_21_7_MBPS */
    28900,  /* HAL_RT_IDX_MCS_1NSS_MM_SG_28_9_MBPS */
    43300,  /* HAL_RT_IDX_MCS_1NSS_MM_SG_43_3_MBPS */
    57800,  /* HAL_RT_IDX_MCS_1NSS_MM_SG_57_8_MBPS */
    65000,  /* HAL_RT_IDX_MCS_1NSS_MM_SG_65_MBPS */
    72200,  /* HAL_RT_IDX_MCS_1NSS_MM_SG_72_2_MBPS */
};
#define MAX_RATE_INDEX (sizeof(rate_index_to_kbps) / sizeof(rate_index_to_kbps[0]))

#ifdef CONFIG_PM_DEVICE
static void wifi_activity_cb(PM_WLAN_ACTIVITY_STATUS activity)
{
    const struct device *wifi_dev = device_get_binding("qwifi_sta");
    if (!wifi_dev) {
        LOG_ERR("qwifi_sta not found\r\n");
        return ;
    }
    if (!device_is_ready(wifi_dev)) {
        LOG_ERR("WiFi device not ready\r\n");
        return ;
    }

    //if wifi do not busy in check period, clear it
    if (activity == PM_WLAN_ACTIVITY_IDLE) {
        if(pm_device_is_busy(wifi_dev)) {
            pm_device_busy_clear(wifi_dev);
        }
    } else {
        pm_device_busy_set(wifi_dev);
    }
}
#endif

static struct qwifi_drv_dev_data_t g_wifi_dev_data_sap;
static struct qwifi_drv_dev_cfg_t g_wifi_dev_cfg_sap = {
    .scan_mode = SCAN_MODE_UNBLOCKING,
};

static const struct device *g_qwifi_dev_by_id[2] = {NULL, NULL};

const struct qcom_wifi_mgmt_ops *const get_qcom_wifi_api(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct qcom_wifi_mgmt_ops *off_api;

	if (dev == NULL) {
		return NULL;
	}
	struct qwifi_drv_dev_data_t *dev_data = dev->data;
	off_api = &dev_data->qcom_wifi_cmd;

	return off_api ? off_api : NULL;
}

static void qwifi_scan_complete_event(struct device *dev, qapi_WLAN_Scan_Comp_Evt_t *scan_result)
{
    struct wifi_scan_result res;
    int n_bss = scan_result->num_bss_cur;
    struct qwifi_drv_dev_data_t *dev_data = dev->data;

    LOG_DBG("scan result report:");
    LOG_DBG("bss num: %d", n_bss);

    for (int k = 0; k < n_bss; k++) {
        memset(&res, 0, sizeof(struct wifi_scan_result));
        qapi_WLAN_BSS_Scan_Info_t *bss = &scan_result->scan_bss_info[k];

        /* Firmware reports RSSI as a positive magnitude; real dBm = value - 100 */
        res.rssi = (int)bss->rssi - 100;
        res.channel = bss->channel;
        res.ssid_length = bss->ssid_Length;
        strlcpy(res.ssid, bss->ssid, WIFI_SSID_MAX_LEN);
        memcpy(res.mac, bss->bssid, WIFI_MAC_ADDR_LEN);
        res.mac_length = WIFI_MAC_ADDR_LEN;
        res.band = bss->band;

        if (bss->security_Enabled) {
            if ((bss->rsn_Cipher & __QAPI_WLAN_CIPHER_TYPE_WEP) || (bss->wpa_Cipher & __QAPI_WLAN_CIPHER_TYPE_WEP)) {
                res.security = WIFI_SECURITY_TYPE_WEP;
            } else if (bss->rsn_Auth & __QAPI_WLAN_SECURITY_AUTH_PSK) {
                res.security = WIFI_SECURITY_TYPE_PSK;
            } else if (bss->rsn_Auth & __QAPI_WLAN_SECURITY_AUTH_SAE) {
                res.security = bss->sae_h2e ? WIFI_SECURITY_TYPE_SAE_H2E
                                            : WIFI_SECURITY_TYPE_SAE_HNP;
            } else if (bss->wpa_Auth & __QAPI_WLAN_SECURITY_AUTH_PSK) {
                res.security = WIFI_SECURITY_TYPE_WPA_PSK;
            } else {
                res.security = WIFI_SECURITY_TYPE_UNKNOWN;
            }
        } else {
            res.security = WIFI_SECURITY_TYPE_NONE;
        }

        if (dev_data->scan_cb) {
            dev_data->scan_cb(dev_data->iface, 0, &res);
            k_yield();
        }
    }

    if (dev_data->scan_cb) {
        dev_data->scan_cb(dev_data->iface, 0, NULL);
        dev_data->scan_cb = NULL;
    }
}

static int station_connect_event(struct device *dev, qapi_WLAN_Join_Comp_Evt_t *info)
{
    int connect_status = WIFI_STATUS_CONN_SUCCESS;
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    struct net_if *iface = dev_data->iface;
    struct qwifi_bss_status_t *bss = &dev_data->bss_status;
    uint8_t *mac = info->bssid;

    bss->ssid_length = info->ssid_Length;
    memcpy(bss->bssid, info->bssid, NET_ETH_ADDR_LEN);

    LOG_DBG("Connection result:");
    if (bss->ssid_length) {
        strlcpy(bss->ssid, info->ssid, WIFI_SSID_MAX_LEN);
        LOG_DBG("ssid: %s", bss->ssid);
    }
    LOG_DBG("mac addr: %02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    LOG_DBG("security: %d", dev_data->cfg_connect.security);
    LOG_DBG("connection status: %d", info->bss_Connection_Status);
    LOG_DBG("status: %d", info->evt_hdr.status);
    LOG_DBG("reason code: %d", info->reason_code);

    if (info->evt_hdr.status == QAPI_OK) {
        connect_status = WIFI_STATUS_CONN_SUCCESS;
        bss->connected = true;
    } else {
        connect_status = WIFI_STATUS_CONN_FAIL;
        bss->connected = false;
    }

#ifdef CONFIG_WIFI_QCOM_ENTERPRISE
    /* Enterprise flow has two firmware callbacks:
     *   RECEIVED_ASSOC_RESP (0x01): 802.11 assoc done → post EVENT_ASSOC to
     *       wpa_supplicant so the EAP state machine starts.
     *   FOURWAY_HANDSHAKE_SUCCESS (0x02): firmware 4-way HS complete, keys
     *       installed → raise connect event and start DHCP. */
    switch (dev_data->cfg_connect.security) {
    case WIFI_SECURITY_TYPE_EAP_TLS:
    case WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2:
    case WIFI_SECURITY_TYPE_EAP_PEAP_GTC:
    case WIFI_SECURITY_TYPE_EAP_TTLS_MSCHAPV2:
    case WIFI_SECURITY_TYPE_EAP_PEAP_TLS:
        /*
         * RECEIVED_ASSOC_RESP only means 802.11 association succeeded —
         * EAP has not run yet (or, on a PMKSA cache-hit, the 4-way HS has
         * not run yet either).  The generic QAPI_OK check above already
         * set bss->connected=true from this same event, which makes
         * "wifi status" report COMPLETED before authentication actually
         * finished.  Undo that here; only FOURWAY_HANDSHAKE_SUCCESS below
         * (real key install) is a true completion.
         */
        if (info->reason_code == RECEIVED_ASSOC_RESP) {
            bss->connected = false;
            LOG_INF("station_connect_event: Enterprise assoc done (auth pending)");
            qcom_ent_assoc_event(dev, info->bssid,
                                 connect_status == WIFI_STATUS_CONN_SUCCESS,
                                 dev_data->active_device);
        } else if (info->reason_code == FOURWAY_HANDSHAKE_SUCCESS) {
            LOG_INF("station_connect_event: Enterprise 4-way HS done, raising connect");
            bss->connected = true;
            qcom_ent_4way_hs_done(iface);
        }
        return 0;
    default:
        break;
    }
#endif /* CONFIG_WIFI_QCOM_ENTERPRISE */

#ifdef CONFIG_WIFI_QCOM_WPS
    /* WPS flow: firmware open assoc → EAP hook → M1-M8 → PSK reconnect.
     * qcom_wps_connect_in_progress() returns true only during the connect
     * phase (PBC active, scan complete), so the check is precise. */
    if (qcom_wps_connect_in_progress()) {
        qcom_wps_assoc_event(dev, info->bssid,
                             connect_status == WIFI_STATUS_CONN_SUCCESS,
                             dev_data->active_device,
                             info->reason_code);
        /* Skip normal connect path — credentials come via EAP-WSC (M1-M8). */
        return 0;
    }
    /* The PSK reconnect that follows WPS runs with the WPS session already
     * cancelled, so the check above misses it and its failures used to go
     * nowhere. Hand the result back so that stage can retry. On success fall
     * through: this is a normal connection and the stack should see it. */
    if (qcom_wps_psk_reconnect_in_progress()) {
        bool ok = (connect_status == WIFI_STATUS_CONN_SUCCESS);

        qcom_wps_psk_reconnect_result(ok, info->reason_code);
        if (!ok) {
            return 0;
        }
    }
#endif /* CONFIG_WIFI_QCOM_WPS */

#ifdef CONFIG_WIFI_QCOM_P2P
    qcom_p2p_join_done();
#endif
    wifi_mgmt_raise_connect_result_event(iface, connect_status);
    if (bss->connected) {
#ifdef CONFIG_WIFI_QCOM_WPS
        /* The WPS PSK reconnect re-arms connect_pending (relaxed scan-time
         * profile match) and the WPS session is already torn down by then,
         * so this is the only place left to drop it. Leaving it set would
         * keep later ordinary scans on the relaxed path. */
        wlan_clear_wps_open_connect();
#endif
#if defined(CONFIG_WIFI_QCOM_AUTO_DHCPV4)
        /* Schedule DHCP start via work queue to avoid potential deadlock */
        g_dhcp_start_ctx.iface = iface;
        k_work_schedule(&g_dhcp_start_ctx.work, K_MSEC(1));
#endif
    }

    return 0;
}

static int ap_station_connect_event(struct device *dev, qapi_WLAN_Join_Comp_Evt_t *info)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    struct net_if *iface = dev_data->iface;
    uint8_t *mac_addr = info->bssid;
    bool success = info->evt_hdr.status == QAPI_OK;

    /* filter ap itself connection event. */
    struct net_linkaddr *link_addr = net_if_get_link_addr(iface);
    if (!memcmp(link_addr->addr, mac_addr, link_addr->len)) {
        if (success) {
            dev_data->ap_status.status = WIFI_SAP_IFACE_ENABLED;
            /* Bring the SoftAP iface up so downlink TX is not rejected with
             * -ENETDOWN; AP path has no Q_LINKCHANGE_ADD to set carrier. */
            net_eth_carrier_on(iface);
            wifi_mgmt_raise_ap_enable_result_event(iface, WIFI_STATUS_AP_SUCCESS);
        } else {
            dev_data->ap_status.status = WIFI_SAP_IFACE_DISABLED;
            wifi_mgmt_raise_ap_enable_result_event(iface, WIFI_STATUS_AP_FAIL);
        }
        return 0;
    }

    if (!success) {
        return -EPERM;
    }

    struct wifi_ap_sta_info sta_info = {0};
    memcpy(&sta_info.mac, mac_addr, sizeof(sta_info.mac));
    sta_info.mac_length = sizeof(sta_info.mac);

    wifi_mgmt_raise_ap_sta_connected_event(iface, &sta_info);

    return 0;
}

static void qwifi_connect_event(struct device *dev, qapi_WLAN_Join_Comp_Evt_t *info)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t dev_id = dev_data->active_device;

    qapi_WLAN_DEV_Mode_e dev_mode = DEV_MODE_STATION_E;
    uint32_t size = sizeof(dev_mode);
    qapi_WLAN_Get_Param(dev_id, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
                        &dev_mode, &size);

    if (dev_mode == DEV_MODE_STATION_E) {
        station_connect_event(dev, info);
    } else if (dev_mode == DEV_MODE_AP_E) {
        ap_station_connect_event(dev, info);
    } else {
        LOG_ERR("Unknown dev mode %d", dev_mode);
    }
}

static void station_disconnect_event(struct device *dev, qapi_WLAN_Join_Comp_Evt_t *private)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    struct qwifi_bss_status_t *bss = &dev_data->bss_status;
    uint8_t dev_id = dev_data->active_device;

    qapi_WLAN_DEV_Mode_e dev_mode = DEV_MODE_STATION_E;
    uint32_t size = sizeof(dev_mode);
    qapi_WLAN_Get_Param(dev_id, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
                        &dev_mode, &size);

    LOG_DBG("disconnect event report:");
    LOG_DBG("ssid = %s", dev_data->bss_status.ssid);

    bss->connected = false;

    /* A WPS session re-enrolling after M2D is still the same group join:
     * leave the P2P action TX block in place until it really ends. */
    bool wps_reenroll = false;
#ifdef CONFIG_WIFI_QCOM_WPS
    wps_reenroll = qcom_wps_link_lost(private->reason_code);
#endif
#ifdef CONFIG_WIFI_QCOM_P2P
    if (!wps_reenroll) {
        qcom_p2p_join_done();
    }
#endif
    (void)wps_reenroll;

#ifdef CONFIG_WIFI_QCOM_WPS
    /* A WPA2-PSK join reports success at assoc-response time, so a 4-way
     * handshake failure during the post-WPS reconnect arrives here as a
     * disconnect, not as a failed connect. Without this the attempt gets no
     * retry and in_flight is left set for the next ordinary connect to trip
     * over. The event below is still raised -- we never had a link to lose,
     * so it is cosmetic, but suppressing it would change plain-STA behaviour. */
    if (qcom_wps_psk_reconnect_in_progress()) {
        qcom_wps_psk_reconnect_result(false, private->reason_code);
    }
#endif

    wifi_mgmt_raise_disconnect_result_event(dev_data->iface, WIFI_REASON_DISCONN_SUCCESS);

    if (dev_mode == DEV_MODE_STATION_E) {
#if defined(CONFIG_WIFI_QCOM_AUTO_DHCPV4)
        /* Schedule DHCP stop via work queue to avoid potential deadlock */
        g_dhcp_stop_ctx.iface = dev_data->iface;
        k_work_submit(&g_dhcp_stop_ctx.work);
#endif
    }
}

static void ap_station_disconnect_event(struct device *dev, qapi_WLAN_Join_Comp_Evt_t *info)
{
    struct wifi_ap_sta_info sta_info = {0};
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    struct net_if *iface = dev_data->iface;
    uint8_t *sta_mac = info->bssid;

    /* filter ap itself connection event. */
    struct net_linkaddr * link_addr = net_if_get_link_addr(iface);
    if (!memcmp(link_addr->addr, sta_mac, link_addr->len)) {
        net_eth_carrier_off(iface);
        wifi_mgmt_raise_ap_disable_result_event(iface, WIFI_STATUS_AP_SUCCESS);
        dev_data->ap_status.status = WIFI_SAP_IFACE_DISABLED;
        return ;
    }

    memcpy(&sta_info.mac, sta_mac, sizeof(sta_info.mac));
    sta_info.mac_length = sizeof(sta_info.mac);

    wifi_mgmt_raise_ap_sta_disconnected_event(iface, &sta_info);
}

static void qwifi_disconnect_event(struct device *dev, qapi_WLAN_Join_Comp_Evt_t *info)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t dev_id = dev_data->active_device;

    qapi_WLAN_DEV_Mode_e dev_mode = DEV_MODE_STATION_E;
    uint32_t size = sizeof(dev_mode);
    qapi_WLAN_Get_Param(dev_id, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
                        &dev_mode, &size);

    if (dev_id == QCOM_DEV_STA_ID) {
        station_disconnect_event(dev, info);
    } else if (dev_id == QCOM_DEV_AP_ID) {
        ap_station_disconnect_event(dev, info);
    } else {
        LOG_ERR("Unknown dev mode %d", dev_mode);
    }
}

#ifdef SUPPORT_TWT_STA
/* Mirrors wlan_twt_setup_evt_t / wlan_twt_teardown_evt_t in
 * prop/libwifiqcc730/sme/inc/nt_twt.h (not on driver include path). */
typedef struct {
    uint16_t msg_id;
    uint8_t  network_id;
    uint8_t  status;
    uint16_t reserved_1;
    uint8_t  dialog_id;
    uint8_t  negotiation_type;
    uint32_t wake_duration;
    uint32_t wake_interval;
    uint32_t twt_start_tsf_lo;
    uint32_t twt_start_tsf_hi;
    uint8_t  flow_type;
    uint8_t  trigger_type;
    uint8_t  reason_code;
    uint8_t  flow_id;
} __attribute__((packed)) qwifi_twt_setup_evt_t;

typedef struct {
    uint16_t msg_id;
    uint8_t  network_id;
    uint8_t  status;
    uint8_t  flow_id;          /* negotiated individual TWT flow ID */
    uint8_t  host_initiated;
    uint8_t  dialog_id;
    uint8_t  reason_code;
} __attribute__((packed)) qwifi_twt_teardown_evt_t;

enum qwifi_twt_evt_status {
    QWIFI_TWT_EVT_STATUS_OK = 0,
    QWIFI_TWT_EVT_DIALOG_ID_NOT_EXIST = 1,
    QWIFI_TWT_EVT_INVALID_PARAM = 2,
    QWIFI_TWT_EVT_NO_RESOURCE = 3,
    QWIFI_TWT_EVT_FW_NOT_READY = 4,
    QWIFI_TWT_EVT_NO_ACK = 5,
    QWIFI_TWT_EVT_NO_RESPONSE = 6,
    QWIFI_TWT_EVT_DENIED = 7,
    QWIFI_TWT_EVT_UNKNOWN_ERROR = 8,
    QWIFI_TWT_EVT_STA_NOT_ASSOCIATED = 9,
    QWIFI_TWT_EVT_SETUP_IN_PROGRESS = 10,
    QWIFI_TWT_EVT_SESSION_ALREADY_EXISTS = 11,
};

static void qwifi_twt_setup_event(struct device *dev, void *private)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    struct net_if *iface = dev_data->iface;
    qwifi_twt_setup_evt_t *evt = (qwifi_twt_setup_evt_t *)private;
    struct wifi_twt_params twt_params = {0};

    if (!iface || !evt) {
        LOG_ERR("TWT setup event: invalid iface/private");
        return;
    }

    twt_params.operation = WIFI_TWT_SETUP;
    twt_params.dialog_token = evt->dialog_id;
    twt_params.flow_id = evt->flow_id;
    twt_params.negotiation_type = (evt->negotiation_type == 0) ?
                                  WIFI_TWT_INDIVIDUAL : WIFI_TWT_BROADCAST;

    switch (evt->reason_code) {
    case QWIFI_TWT_EVT_STATUS_OK:
        twt_params.resp_status = WIFI_TWT_RESP_RECEIVED;
        twt_params.setup_cmd = WIFI_TWT_SETUP_CMD_ACCEPT;
        break;
    case QWIFI_TWT_EVT_DENIED:
        twt_params.resp_status = WIFI_TWT_RESP_RECEIVED;
        twt_params.setup_cmd = WIFI_TWT_SETUP_CMD_REJECT;
        twt_params.fail_reason = WIFI_TWT_FAIL_UNSPECIFIED;
        break;
    case QWIFI_TWT_EVT_NO_ACK:
    case QWIFI_TWT_EVT_NO_RESPONSE:
        twt_params.resp_status = WIFI_TWT_RESP_NOT_RECEIVED;
        twt_params.setup_cmd = WIFI_TWT_SETUP_CMD_REJECT;
        twt_params.fail_reason = WIFI_TWT_FAIL_CMD_EXEC_FAIL;
        break;
    case QWIFI_TWT_EVT_STA_NOT_ASSOCIATED:
        twt_params.resp_status = WIFI_TWT_RESP_NOT_RECEIVED;
        twt_params.setup_cmd = WIFI_TWT_SETUP_CMD_REJECT;
        twt_params.fail_reason = WIFI_TWT_FAIL_DEVICE_NOT_CONNECTED;
        break;
    case QWIFI_TWT_EVT_SETUP_IN_PROGRESS:
    case QWIFI_TWT_EVT_FW_NOT_READY:
        twt_params.resp_status = WIFI_TWT_RESP_NOT_RECEIVED;
        twt_params.setup_cmd = WIFI_TWT_SETUP_CMD_REJECT;
        twt_params.fail_reason = WIFI_TWT_FAIL_OPERATION_IN_PROGRESS;
        break;
    case QWIFI_TWT_EVT_SESSION_ALREADY_EXISTS:
    case QWIFI_TWT_EVT_NO_RESOURCE:
        twt_params.resp_status = WIFI_TWT_RESP_NOT_RECEIVED;
        twt_params.setup_cmd = WIFI_TWT_SETUP_CMD_REJECT;
        twt_params.fail_reason = WIFI_TWT_FAIL_FLOW_ALREADY_EXISTS;
        break;
    case QWIFI_TWT_EVT_DIALOG_ID_NOT_EXIST:
        twt_params.resp_status = WIFI_TWT_RESP_NOT_RECEIVED;
        twt_params.setup_cmd = WIFI_TWT_SETUP_CMD_REJECT;
        twt_params.fail_reason = WIFI_TWT_FAIL_INVALID_FLOW_ID;
        break;
    case QWIFI_TWT_EVT_INVALID_PARAM:
    case QWIFI_TWT_EVT_UNKNOWN_ERROR:
    default:
        twt_params.resp_status = WIFI_TWT_RESP_NOT_RECEIVED;
        twt_params.setup_cmd = WIFI_TWT_SETUP_CMD_REJECT;
        twt_params.fail_reason = WIFI_TWT_FAIL_CMD_EXEC_FAIL;
        break;
    }

    /* lib reports wake_duration/interval in us; Zephyr expects us. */
    twt_params.setup.twt_wake_interval = evt->wake_duration;
    twt_params.setup.twt_interval = (uint64_t)evt->wake_interval;
    twt_params.setup.announce = (evt->flow_type == 0);
    twt_params.setup.trigger  = (evt->trigger_type != 0);
    twt_params.setup.implicit = true;
    twt_params.setup.responder = false;

    LOG_INF("TWT setup evt: dlg=%d flow=%d neg=%d wake_dur_us=%u interval_us=%llu status=%d",
            evt->dialog_id, evt->flow_id, evt->negotiation_type,
            twt_params.setup.twt_wake_interval,
            twt_params.setup.twt_interval, evt->reason_code);

    wifi_mgmt_raise_twt_event(iface, &twt_params);
}

static void qwifi_twt_teardown_event(struct device *dev, void *private)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    struct net_if *iface = dev_data->iface;
    qwifi_twt_teardown_evt_t *evt = (qwifi_twt_teardown_evt_t *)private;
    struct wifi_twt_params twt_params = {0};

    if (!iface || !evt) {
        LOG_ERR("TWT teardown event: invalid iface/private");
        return;
    }

    twt_params.operation = WIFI_TWT_TEARDOWN;
    twt_params.dialog_token = evt->dialog_id;
    twt_params.flow_id = evt->flow_id;
    twt_params.negotiation_type = WIFI_TWT_INDIVIDUAL;
    twt_params.teardown_status = (evt->reason_code == 0) ?
                                 WIFI_TWT_TEARDOWN_SUCCESS :
                                 WIFI_TWT_TEARDOWN_FAILED;

    LOG_INF("TWT teardown evt: dlg=%d host_init=%d status=%d",
            evt->dialog_id, evt->host_initiated, evt->reason_code);

    wifi_mgmt_raise_twt_event(iface, &twt_params);
}

static void qwifi_twt_ext_wakeup_event(struct device *dev, void *private)
{
    qapi_WLAN_TWT_Ext_Wakeup_Evt_t *evt =
            (qapi_WLAN_TWT_Ext_Wakeup_Evt_t *)private;

    if (!dev || !evt) {
        LOG_ERR("TWT external wake event: invalid device/payload");
        return;
    }

    LOG_INF("TWT external wake event: enable=%d status=%d",
            evt->enable, evt->reason_code);
}
#endif /* SUPPORT_TWT_STA */

static void qwifi_drv_event_handler(uint8_t dev_id, uint32_t event, void *context, void *private, uint32_t length)
{
    struct device *target_dev = NULL;

    if (dev_id < 2) {
        target_dev = (struct device *)g_qwifi_dev_by_id[dev_id];
    }
    if (target_dev == NULL) {
        target_dev = (struct device *)context;
    }

    switch (event) {
    case QAPI_WLAN_SCAN_COMPLETE_CB_E:
        qwifi_scan_complete_event(target_dev, private);
        break;
    case QAPI_WLAN_CONNECT_CB_E:
        qwifi_connect_event(target_dev, private);
        break;
    case QAPI_WLAN_DISCONNECT_CB_E:
        qwifi_disconnect_event(target_dev, private);
        break;
    case QAPI_WLAN_CHANNEL_SWITCH_CB_E:
        LOG_INF("CSA Done.");
        break;
#ifdef CONFIG_WIFI_QCOM_WPS
    case QAPI_WLAN_WPS_SCAN_AP_CB_E:
    case QAPI_WLAN_WPS_SCAN_COMP_CB_E:
        qwifi_wps_scan_event(event, private, length);
        break;
#endif
#ifdef SUPPORT_TWT_STA
    case QAPI_WLAN_TWT_SETUP_CB_E:
        qwifi_twt_setup_event(target_dev, private);
        break;
    case QAPI_WLAN_TWT_TEARDOWN_CB_E:
        qwifi_twt_teardown_event(target_dev, private);
        break;
    case QAPI_WLAN_TWT_EXT_WAKEUP_CB_E:
        qwifi_twt_ext_wakeup_event(target_dev, private);
        break;
#endif
    default:
        LOG_WRN("%s:%d event: %d, ignored.", __FUNCTION__, __LINE__, event);
        break;
    }

#ifdef CONFIG_PM_DEVICE
    qapi_WLAN_Start_Check_Activity();

#endif

}

static int qwifi_drv_disconnect(const struct device *dev)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;

#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
    qapi_WLAN_Stop_Check_Activity();
#endif

    qapi_WLAN_Disconnect(deviceId);

    return 0;
}

static int qwifi_drv_set_connect_chans(const struct device *dev, struct qcom_wifi_set_connect_chans_params *params);
static int qwifi_drv_get_connect_chans(const struct device *dev, struct qcom_wifi_set_connect_chans_params *params);
static int qwifi_drv_set_connect_chan_once(const struct device *dev, struct qcom_wifi_set_connect_chans_params *params);

/* A rejected connect request raises no firmware event, so nothing would restart
 * the activity check and the device would stay busy (no BMPS sleep). */
static void qwifi_drv_connect_abort(const struct device *dev)
{
#ifdef CONFIG_PM_DEVICE
    pm_device_busy_clear(dev);
    qapi_WLAN_Start_Check_Activity();
#else
    ARG_UNUSED(dev);
#endif
}

static int qwifi_drv_connect(const struct device *dev, struct wifi_connect_req_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;

    uint8_t deviceId = dev_data->active_device;
    qapi_WLAN_Auth_Mode_e e_wpa_ver = QAPI_WLAN_AUTH_NONE_E;
    qapi_WLAN_Crypt_Type_e e_cipher;
    const uint8_t *psk = NULL;
    uint8_t psk_length = 0;
    bool is_eap = false;
    wlan_qapi_cxt_t *p_cxt = gp_wlan_qapi_cxt;

#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
    qapi_WLAN_Stop_Check_Activity();
#endif

    LOG_DBG("%s", __FUNCTION__);
    memcpy(&dev_data->cfg_connect, params, sizeof(struct wifi_connect_req_params));

    switch (params->security) {
    case WIFI_SECURITY_TYPE_PSK:
        e_wpa_ver = QAPI_WLAN_AUTH_WPA2_PSK_E;
	e_cipher = QAPI_WLAN_CRYPT_AES_CRYPT_E;
        break;
    case WIFI_SECURITY_TYPE_WPA_PSK:
        e_wpa_ver = QAPI_WLAN_AUTH_WPA_PSK_E;
        break;
    case WIFI_SECURITY_TYPE_SAE:
    case WIFI_SECURITY_TYPE_SAE_H2E:
    case WIFI_SECURITY_TYPE_SAE_AUTO:
        e_wpa_ver = QAPI_WLAN_AUTH_WPA3_SAE_E;
	e_cipher = QAPI_WLAN_CRYPT_AES_CRYPT_E;
        break;
    case WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL:
        e_wpa_ver = QAPI_WLAN_AUTH_WPA_WPA2_SAE_MIXED_E;
	e_cipher = QAPI_WLAN_CRYPT_AUTO;
        break;
    case WIFI_SECURITY_TYPE_NONE:
        e_wpa_ver = QAPI_WLAN_AUTH_NONE_E;
        break;
#ifdef CONFIG_WIFI_QCOM_ENTERPRISE
    case WIFI_SECURITY_TYPE_EAP_TLS:
    case WIFI_SECURITY_TYPE_EAP_PEAP_MSCHAPV2:
    case WIFI_SECURITY_TYPE_EAP_PEAP_GTC:
    case WIFI_SECURITY_TYPE_EAP_TTLS_MSCHAPV2:
    case WIFI_SECURITY_TYPE_EAP_PEAP_TLS:
        /* wpa3_ent_mode is the sole AKM discriminator; mfp is intentionally ignored here —
         * Zephyr's default OPTIONAL must not silently upgrade WPA2-Enterprise to AKM5. */
        if (qcom_ent_setup_supplicant(dev, params)) {
            qwifi_drv_connect_abort(dev);
            return -EINVAL;
        }
        if (params->wpa3_ent_mode == WIFI_WPA3_ENTERPRISE_ONLY) {
            e_wpa_ver = QAPI_WLAN_AUTH_WPA3_ENT_ONLY_E;
        } else if (params->wpa3_ent_mode == WIFI_WPA3_ENTERPRISE_TRANSITION) {
            e_wpa_ver = QAPI_WLAN_AUTH_WPA2_E_SHA256_E;
        } else {
            e_wpa_ver = QAPI_WLAN_AUTH_WPA2_E;
        }
        e_cipher = QAPI_WLAN_CRYPT_AES_CRYPT_E;
        is_eap = true;
        break;
#endif /* CONFIG_WIFI_QCOM_ENTERPRISE */
    default:
        LOG_ERR("Authentication method not supported");
        qwifi_drv_connect_abort(dev);
        return -EIO;
    }

    if (p_cxt->conc_mode == DEV_MODE_NO_CONC_E) {
        qapi_WLAN_DEV_Mode_e mode = DEV_MODE_STATION_E;
        qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId, __QAPI_WLAN_PARAM_GROUP_WIRELESS, __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
                                            &mode, sizeof(mode), false);
        if (ret) {
            LOG_ERR("set station mode fail");
            qwifi_drv_connect_abort(dev);
            return -EINVAL;
        }
    }

    if (params->ssid_length) {
        qapi_WLAN_Set_Param(deviceId, __QAPI_WLAN_PARAM_GROUP_WIRELESS, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SSID,
                            (void *)params->ssid, params->ssid_length, false);
        LOG_DBG("ssid=%s", params->ssid);
    }

    if(deviceId == QCOM_DEV_STA_ID) {
	if (params->bssid[0] || params->bssid[1] || params->bssid[2] ||
	    params->bssid[3] || params->bssid[4] || params->bssid[5]) {
		qapi_WLAN_Set_Param(deviceId, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
				__QAPI_WLAN_PARAM_GROUP_WIRELESS_BSSID,
				(void *)params->bssid, __QAPI_WLAN_MAC_LEN, false);
	}
    }

    if (params->channel != WIFI_CHANNEL_ANY && params->band != WIFI_FREQ_BAND_UNKNOWN &&
        !wifi_utils_validate_chan(params->band, params->channel)) {
        LOG_ERR("channel %u does not belong to the requested band %d", params->channel, params->band);
        qwifi_drv_connect_abort(dev);
        return -EINVAL;
    }

    if (params->channel != WIFI_CHANNEL_ANY) {
        uint32_t channel[2] = {0, 0};
        channel[0] = params->channel;
        channel[1] = params->band == WIFI_FREQ_BAND_6_GHZ;
        qapi_WLAN_Set_Param(deviceId, __QAPI_WLAN_PARAM_GROUP_WIRELESS, __QAPI_WLAN_PARAM_GROUP_WIRELESS_CHANNEL,
                            (void *)&channel, sizeof(channel), false);
    }

    /* [-b, --band] / [-c, --channel]: restrict this connect only. The list is
     * intersected with the user's connect filter (qwifi set_connect_chans), which
     * is read but never modified. The firmware drops channels not valid in the
     * current regulatory domain. */
    if (deviceId == QCOM_DEV_STA_ID) {
        struct qcom_wifi_set_connect_chans_params once = {0};
        uint8_t ch;

        if (params->channel != WIFI_CHANNEL_ANY) {
            once.chans[once.num_chans++] = params->channel;
        } else if (params->band == WIFI_FREQ_BAND_2_4_GHZ) {
            for (ch = 1; ch <= 14; ch++) {
                once.chans[once.num_chans++] = ch;
            }
        } else if (params->band == WIFI_FREQ_BAND_5_GHZ) {
            static const uint8_t chans_5g[] = {36,  40,  44,  48,  52,  56,  60,  64,  100, 104, 108, 112, 116, 120,
                                               124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165, 169, 173, 177};
            for (ch = 0; ch < ARRAY_SIZE(chans_5g); ch++) {
                once.chans[once.num_chans++] = chans_5g[ch];
            }
        } else if (params->band != WIFI_FREQ_BAND_UNKNOWN) {
            LOG_WRN("band %d not supported for connect, not restricting", params->band);
        }

        if (once.num_chans) {
            struct qcom_wifi_set_connect_chans_params user = {0};
            uint8_t n = 0;
            int err = qwifi_drv_get_connect_chans(dev, &user);

            if (!err && user.num_chans) {
                for (ch = 0; ch < once.num_chans; ch++) {
                    if (memchr(user.chans, once.chans[ch], user.num_chans)) {
                        once.chans[n++] = once.chans[ch];
                    }
                }
                if (!n) {
                    LOG_ERR("-b/-c has no channel in the connect filter, see 'qwifi set_connect_chans get'");
                    err = -EINVAL;
                }
                once.num_chans = n;
            }
            if (err) {
                qwifi_drv_connect_abort(dev);
                return err;
            }
        }
        /* num_chans == 0 clears the previous connect's list */
        if (qwifi_drv_set_connect_chan_once(dev, &once)) {
            qwifi_drv_connect_abort(dev);
            return -EIO;
        }
    }

    if (e_wpa_ver && !is_eap) {
        psk = params->psk;
        psk_length = params->psk_length;
        if (((params->security == WIFI_SECURITY_TYPE_SAE)
		||(params->security == WIFI_SECURITY_TYPE_SAE_H2E)
		||(params->security == WIFI_SECURITY_TYPE_SAE_AUTO)
		||(params->security == WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL))
			&& (params->sae_password)) {
            psk = params->sae_password;
            psk_length = params->sae_password_length;
        }

        qapi_WLAN_Set_Param(deviceId, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE, (void *)&e_wpa_ver,
                            sizeof(qapi_WLAN_Auth_Mode_e), false);
        qapi_WLAN_Set_Param(deviceId, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE, (void *)&e_cipher,
                            sizeof(qapi_WLAN_Crypt_Type_e), false);
        qapi_WLAN_Set_Param(deviceId, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_PASSPHRASE, (void *)psk, psk_length, false);
    } else if (is_eap) {
        /* WPA2-Enterprise: set auth mode and cipher, no passphrase */
        qapi_WLAN_Set_Param(deviceId, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE, (void *)&e_wpa_ver,
                            sizeof(qapi_WLAN_Auth_Mode_e), false);
        qapi_WLAN_Set_Param(deviceId, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY,
                            __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE, (void *)&e_cipher,
                            sizeof(qapi_WLAN_Crypt_Type_e), false);
    } else {
        wlan_clear_privacy(deviceId);
    }

    qapi_Status_t ret = qapi_WLAN_Commit(deviceId);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to request connection (%d)", ret);
        qwifi_drv_connect_abort(dev);
        return (ret == QAPI_WLAN_ERR_EBUSY) ? -EBUSY : -EIO;
    }

    return 0;
}

#ifdef CONFIG_WIFI_QCOM_WPS

/*
 * qwifi_wps_sync_connect_params — update cfg_connect with WPS-negotiated
 * credentials so that "wifi status" and net_mgmt events reflect the correct
 * SSID, security type and PSK after the PSK reconnect triggered by WPS M8.
 * Must be called before qapi_WLAN_Commit() in the PSK reconnect path.
 */
void qwifi_wps_sync_connect_params(const struct device *dev,
                                    const uint8_t *ssid, uint8_t ssid_len,
                                    enum wifi_security_type security,
                                    const uint8_t *psk, uint8_t psk_len)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    struct wifi_connect_req_params *p     = &dev_data->cfg_connect;

    memset(p, 0, sizeof(*p));

    /* SSID — copy into persistent buffer owned by dev_data */
    ssid_len = (ssid_len <= WIFI_SSID_MAX_LEN) ? ssid_len : WIFI_SSID_MAX_LEN;
    memcpy(dev_data->wps_ssid_buf, ssid, ssid_len);
    p->ssid        = dev_data->wps_ssid_buf;
    p->ssid_length = ssid_len;

    p->security = security;

    /* PSK — copy into persistent buffer owned by dev_data */
    if (security != WIFI_SECURITY_TYPE_NONE && psk && psk_len > 0) {
        psk_len = (psk_len <= sizeof(dev_data->wps_psk_buf))
                  ? psk_len : sizeof(dev_data->wps_psk_buf);
        memcpy(dev_data->wps_psk_buf, psk, psk_len);
        p->psk        = dev_data->wps_psk_buf;
        p->psk_length = psk_len;
    }
}

static int qwifi_drv_wps_config(const struct device *dev,
                                  struct wifi_wps_config_params *params)
{
    if (!dev || !params) {
        return -EINVAL;
    }

    switch (params->oper) {
    case WIFI_WPS_PBC: {
        static const uint8_t zero_bssid[WIFI_MAC_ADDR_LEN] = {0};
        const uint8_t  *bssid    = (memcmp(params->bssid, zero_bssid,
                                            WIFI_MAC_ADDR_LEN) == 0) ?
                                    NULL : params->bssid;
        const uint16_t *channels = params->channel_count > 0 ?
                                    params->channels : NULL;
        return qcom_wps_start_pbc(dev, bssid, channels, params->channel_count);
    }
    case WIFI_WPS_CANCEL:
        qcom_hostap_lock();
        qcom_wps_cancel(dev);
        qcom_hostap_unlock();
        return 0;
    default:
        LOG_WRN("qwifi_drv_wps_config: unsupported op=%d", params->oper);
        return -ENOTSUP;
    }
}
#endif /* CONFIG_WIFI_QCOM_WPS */

static int qwifi_drv_scan(const struct device *dev, struct wifi_scan_params *params, scan_result_cb_t cb)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;

    qapi_WLAN_Start_Scan_Params_t scan_param = {0};
    qapi_WLAN_DEV_Mode_e opmode;
    uint32_t length = sizeof(qapi_WLAN_DEV_Mode_e);
    qapi_Status_t ret = QAPI_OK;
    uint8_t deviceId = dev_data->active_device;

    LOG_DBG("%s", __FUNCTION__);
    if (params->scan_type != WIFI_SCAN_TYPE_ACTIVE) {
	LOG_WRN("Currently only supports active scanning...");
        return -EINVAL;
    }

    /* params->bands is a bitmap of BIT(enum wifi_frequency_bands). The firmware
     * can scan 2.4 GHz only, 5 GHz only, or both at once (6 GHz not supported). */
    if (params->bands) {
        bool b2g = params->bands & BIT(WIFI_FREQ_BAND_2_4_GHZ);
        bool b5g = params->bands & BIT(WIFI_FREQ_BAND_5_GHZ);

        if (params->bands & ~(BIT(WIFI_FREQ_BAND_2_4_GHZ) | BIT(WIFI_FREQ_BAND_5_GHZ))) {
            LOG_WRN("[-b, --bands]: only 2.4 GHz and 5 GHz bands are supported");
            return -EINVAL;
        }
        if (b2g && !b5g) {
            scan_param.scan_Type = QAPI_WLAN_SCAN_TYPE_2G_ONLY;
        } else if (b5g && !b2g) {
#ifndef SUPPORT_5GHZ
            LOG_WRN("5G scan requested but this build has no 5G support");
            return -ENOTSUP;
#else
            scan_param.scan_Type = QAPI_WLAN_SCAN_TYPE_5G_ONLY;
#endif
        }
    }

    if (params->dwell_time_active > 0) {
	LOG_WRN("Currently Not support [-a, --dwell_time_active <val_in_ms>] option");
        return -EINVAL;
    }

    if (params->dwell_time_passive > 0) {
	LOG_WRN("Currently Not support [-p, --dwell_time_passive <val_in_ms>] option");
        return -EINVAL;
    }

    if (params->max_bss_cnt > 0) {
	LOG_WRN("Currently not supports [-m, --max_bss <val>] option");
        return -EINVAL;
    }

    /* [-c, --chans]: up to WIFI_MGMT_SCAN_CHAN_MAX_MANUAL channels, 2.4G/5G only.
     * Also used for targeted single-channel scans (e.g. CH6 only during
     * WiFiPAF commissioning), which complete in ~100 ms instead of the
     * default full-band scan (~10-15 s). */
    for (uint8_t i = 0; i < WIFI_MGMT_SCAN_CHAN_MAX_MANUAL; i++) {
	    const struct wifi_band_channel *bc = &params->band_chan[i];

	    if (bc->channel == 0) {
		continue;
	    }
	    if (scan_param.num_Channels >= ARRAY_SIZE(scan_param.channel_List)) {
		LOG_WRN("Too many channels in [-c, --chans]");
		return -EINVAL;
	    }
	    if ((bc->band != WIFI_FREQ_BAND_2_4_GHZ && bc->band != WIFI_FREQ_BAND_5_GHZ) ||
		(params->bands != 0 && !(params->bands & BIT(bc->band)))) {
		LOG_WRN("[-c, --chans] band %u not supported or not in [-b, --bands]", bc->band);
		return -EINVAL;
	    }
	    scan_param.channel_List[scan_param.num_Channels++] = bc->channel;
    }

    dev_data->scan_cb = cb;
    qapi_WLAN_Get_Param(deviceId, __QAPI_WLAN_PARAM_GROUP_WIRELESS, __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
                        &opmode, &length);
    if (opmode != DEV_MODE_STATION_E) {
        LOG_WRN("%s current operation mode %d do not support scan, need to set station mode", __FUNCTION__, opmode);
        return -EINVAL;
    }

#if (CONFIG_WIFI_MGMT_SCAN_SSID_FILT_MAX == 1)
    if (params->ssids[0]) {
        strlcpy(scan_param.ssid, params->ssids[0], WIFI_SSID_MAX_LEN);
        scan_param.ssid_Length = strnlen(params->ssids[0], WIFI_SSID_MAX_LEN);
        LOG_INF("scan ssid = %s", params->ssids[0]);
    }
#endif

    /* Only mark the device busy once the request has passed validation: a rejected
     * request raises no firmware event, so nothing would restart the activity check
     * and the device would stay busy (no BMPS sleep). */
#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
    qapi_WLAN_Stop_Check_Activity();
#endif

    if (scan_param.ssid_Length || scan_param.num_Channels > 0 ||
            scan_param.scan_Type != QAPI_WLAN_SCAN_TYPE_ALL_BANDS) {
        /* scan_param must still be passed when only a band restriction
         * (-b/--bands) or a channel list (-c/--chans) was requested, even
         * without an SSID filter, or wlan_set_scan_param() sees a NULL
         * scan_Params and falls back to scanning every channel. */
        ret = qapi_WLAN_Start_Scan(deviceId, &scan_param);
    } else {
        ret = qapi_WLAN_Start_Scan(deviceId, NULL);
    }

    if (ret != QAPI_OK) {
#ifdef CONFIG_PM_DEVICE
        /* No scan started, so no end event will restart the activity check */
        qapi_WLAN_Start_Check_Activity();
#endif
        return -EAGAIN;
    }
    return 0;
};

static int qwifi_drv_set_tx_power(const struct device *dev, struct qcom_wifi_set_tx_power_params *params)
{
    int ret = 0;
    qapi_WLAN_Set_Txpower_Params_t set_tx_power_cfg;
    set_tx_power_cfg.txpower = params->txpower;
    set_tx_power_cfg.policy = params->policy;

    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;

    ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_TX_POWER_IN_DBM,
                        &set_tx_power_cfg,
                        sizeof(set_tx_power_cfg),
                        false);

    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set tx power for device %d", deviceId);
        return -EIO;
    }

    return 0;
}

static int qwifi_drv_get_tx_power(const struct device *dev, struct qcom_wifi_get_tx_power_params *params)
{
    qapi_WLAN_Get_Power_Evt_t power;
    uint32_t length = sizeof(power);

    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;

    if(0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_TX_POWER_IN_DBM,
                        &power,
                        &length)) {
        LOG_ERR("get tx power fail for device %d",deviceId);
        return -EIO;
    }

    /* real_power is only valid once a TX power has been set; until then the
     * firmware leaves it at the RESTORE_DEFAULT sentinel (100). In that case
     * the effective TX power is the minimum of the regulatory, CTL and target
     * limits, so report that instead. */
    if (power.real_power == 100) {
        uint16_t eff = power.reg_power;
        if (power.ctl_power < eff)
            eff = power.ctl_power;
        if (power.target_power < eff)
            eff = power.target_power;
        power.real_power = eff;
    }

    LOG_INF("get real_power: %d dbm", power.real_power);
    LOG_INF("get ctl_power: %d dbm", power.ctl_power);
    LOG_INF("get reg_power: %d dbm", power.reg_power);
    LOG_INF("get target_power: %d dbm", power.target_power);

    params->reg_power = power.reg_power;
    params->ctl_power = power.ctl_power;
    params->target_power = power.target_power;
    params->real_power = power.real_power;

    return 0;
}

static int ap_enable(const struct device *dev, struct wifi_connect_req_params *params)
{
    qapi_Status_t ret;
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    struct qwifi_ap_status_t *ap_status = &dev_data->ap_status;
    const uint8_t dev_id = dev_data->active_device;

#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
#endif

    qapi_WLAN_DEV_Mode_e mode = DEV_MODE_AP_E;
    ret = qapi_WLAN_Set_Param(dev_id,
            __QAPI_WLAN_PARAM_GROUP_WIRELESS, __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
            &mode, sizeof(mode), false);
    if (ret) {
        LOG_ERR("set soft ap mode fail");
        return -EINVAL;
    }

    ret = qapi_WLAN_Set_Param(dev_id,
            __QAPI_WLAN_PARAM_GROUP_WIRELESS, __QAPI_WLAN_PARAM_GROUP_WIRELESS_SSID,
            params->ssid, params->ssid_length, false);
    if (ret) {
        if (params->ssid) {
            LOG_WRN("ssid = %s", params->ssid);
        } else {
            LOG_WRN("ssid =");
        }
        LOG_WRN("ssid length = %d", params->ssid_length);
        return -EINVAL;
    }

    uint32_t channel[2] = {0, 0};
    channel[0] = params->channel;
    channel[1] = params->band == WIFI_FREQ_BAND_6_GHZ;
    ret = qapi_WLAN_Set_Param(dev_id,
            __QAPI_WLAN_PARAM_GROUP_WIRELESS, __QAPI_WLAN_PARAM_GROUP_WIRELESS_CHANNEL,
            &channel, sizeof(channel), false);
    if (ret) {
        LOG_WRN("channel = %d, %d", channel[0], channel[1]);
        return -EINVAL;
    }

    qapi_WLAN_Auth_Mode_e auth_mode = QAPI_WLAN_AUTH_NONE_E;
    qapi_WLAN_Crypt_Type_e cipher = QAPI_WLAN_CRYPT_NONE_E;
    if (params->security == WIFI_SECURITY_TYPE_NONE) {
        auth_mode = QAPI_WLAN_AUTH_NONE_E;
        cipher = QAPI_WLAN_CRYPT_NONE_E;
    } else if (params->security == WIFI_SECURITY_TYPE_PSK) {
        auth_mode = QAPI_WLAN_AUTH_WPA2_PSK_E;
        cipher = QAPI_WLAN_CRYPT_AES_CRYPT_E;
    } else {
        LOG_WRN("Not Support = %d", params->security);
        return -EINVAL;
    }
    ret = qapi_WLAN_Set_Param(dev_id,
            __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY, __QAPI_WLAN_PARAM_GROUP_SECURITY_AUTH_MODE,
            (void *) &auth_mode, sizeof(auth_mode), false);
    if (ret) {
        LOG_WRN("auth mode = %d, %d ret = %d", channel[0], channel[1], ret);
        return -EINVAL;
    }

    qapi_WLAN_Set_Param(dev_id,
                __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY, __QAPI_WLAN_PARAM_GROUP_SECURITY_ENCRYPTION_TYPE,
                &cipher, sizeof(cipher), false);

    ret = qapi_WLAN_Set_Param(dev_id,
            __QAPI_WLAN_PARAM_GROUP_WIRELESS_SECURITY, __QAPI_WLAN_PARAM_GROUP_SECURITY_PASSPHRASE,
            params->psk, params->psk_length, false);
    if (ret) {
        if (params->psk) {
            LOG_WRN("psk = %s", params->psk);
        } else {
            LOG_WRN("psk =");
        }
        LOG_WRN("psk length = %d", params->psk_length);
        return -EINVAL;
    }

    uint8_t hidden_flag = !!params->ignore_broadcast_ssid;
    ret = qapi_WLAN_Set_Param(dev_id,
            __QAPI_WLAN_PARAM_GROUP_WIRELESS, __QAPI_WLAN_PARAM_GROUP_WIRELESS_AP_ENABLE_HIDDEN_MODE,
            &hidden_flag, sizeof(hidden_flag), false);
    if (ret) {
        LOG_WRN("hidden ssid = %d, ret = %d", params->ignore_broadcast_ssid, ret);
        return -EINVAL;
    }

    qapi_WLAN_11n_HT_Config_e htconfig = QAPI_WLAN_11N_HT20_E;
    ret = qapi_WLAN_Set_Param(dev_id,
            __QAPI_WLAN_PARAM_GROUP_WIRELESS, __QAPI_WLAN_PARAM_GROUP_WIRELESS_11N_HT,
            &htconfig, sizeof(htconfig), false);

    qapi_WLAN_Phy_Mode_e phymode = QAPI_WLAN_11ABGN_HT20_MODE_E;
    ret = qapi_WLAN_Set_Param(dev_id,
            __QAPI_WLAN_PARAM_GROUP_WIRELESS, __QAPI_WLAN_PARAM_GROUP_WIRELESS_PHY_MODE,
            &phymode, sizeof(phymode), false);

    dev_data->ap_status.status = WIFI_SAP_IFACE_DISABLED;
    ret = qapi_WLAN_Commit(dev_id);
    if (ret) {
        LOG_WRN("ret = %d, commit fail.", ret);
        return -EAGAIN;
    }

    /* save ssid for `wifi ap status` command. */
    strlcpy(ap_status->ssid, params->ssid, sizeof(ap_status->ssid));

    return 0;
}

static int ap_disable(const struct device *dev)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t dev_id = dev_data->active_device;

#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
#endif

    qapi_WLAN_Disconnect(dev_id);

    /* swtch to station mode. */
    qapi_WLAN_DEV_Mode_e mode = DEV_MODE_STATION_E;
    qapi_WLAN_Set_Param(dev_id, __QAPI_WLAN_PARAM_GROUP_WIRELESS, __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
                        &mode, sizeof(mode), false);

    return 0;
}

static int ap_sta_disconnect(const struct device *dev, const uint8_t *mac)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t dev_id = dev_data->active_device;

#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
#endif

    qapi_WLAN_AP_Disconnect_Station(dev_id, mac, NET_ETH_ADDR_LEN);

    return 0;
}

static int ap_config_params(const struct device *dev, struct wifi_ap_config_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t dev_id = dev_data->active_device;

    if (params->type != WIFI_AP_CONFIG_PARAM_MAX_INACTIVITY) {
        return -EINVAL;
    }

    uint32_t inactive_time = params->max_inactivity;
    qapi_Status_t ret = qapi_WLAN_Set_Param(dev_id, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_AP_INACTIVITY_TIME_IN_SECONDS,
                        &inactive_time, sizeof(inactive_time), false);
    if (ret) {
        LOG_ERR("Fail to set AP inactivity time %u. %d", inactive_time, ret);
        return -EIO;
    }

    return 0;
}

static int qwifi_drv_unit_test(const struct device *dev, struct qcom_wifi_unit_test_params *params)
{
    qapi_Status_t ret = QAPI_WLAN_ERROR;
	struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t dev_id = dev_data->active_device;
    ret = qapi_WLAN_Unit_Test(dev_id, params, sizeof(struct qcom_wifi_unit_test_params));
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to send unit test command via QAPI");
        return -EIO;
    }
    return 0;
}

/**
 * @brief Enable or disable RTS/CTS protection on the active WLAN device.
 *
 * Controls RTS/CTS protection via qapi_WLAN_Set_Param for the currently active
 * WLAN interface. When enabled, RTS/CTS handshaking can reduce collisions in
 * congested or hidden-node scenarios by requiring a request-to-send and
 * clear-to-send exchange before data transmission.
 *
 * @param rts_cts RTS/CTS control flag:
 *        - 1: enable RTS/CTS protection
 *        - 0: disable RTS/CTS protection
 *
 * @return 0 on success; -1 on failure.
 */
static int qwifi_drv_set_rts_cts(const struct device *dev, struct qcom_wifi_set_rts_cts_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t enable = params->enable;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_RTS,
                        &enable,
                        sizeof(enable),
                        FALSE);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set RTS/CTS (enable=%u) for device %d: %d", enable, deviceId, ret);
        return -EIO;
    }

    return 0;
}

/**
 * @brief Set the RTS control frame transmit rate on the active WLAN device (2.4 GHz).
 *
 * Configures the transmit rate used for RTS/CTS control frames via qapi_WLAN_Set_Param
 * on the currently active interface. Adjusting the RTS rate can influence airtime and
 * robustness of the RTS/CTS protection mechanism, particularly on 2.4 GHz links.
 *
 * Preconditions:
 * - Operates on the active device.
 * - Intended for 2.4 GHz operation (uses __QAPI_WLAN_PARAM_GROUP_WIRELESS_RTS_RATE_2G).
 *   The accompanying comment suggests using this after a 2G connection.
 *
 * @param rate RTS rate selector (indexed mapping):
 *        - 0: 1 Mbps (802.11b long)
 *        - 1: 6 Mbps (OFDM)
 *        - 2: 12 Mbps (OFDM)
 *   Note: Valid values and their mapping are defined by the underlying firmware/QAPI
 *   and may be limited to the options shown above.
 *
 * @return 0 on success; -1 on failure.
 */
static int qwifi_drv_set_rts_rate(const struct device *dev, struct qcom_wifi_set_rts_rate_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t rts_rate = params->rts_rate;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_RTS_RATE_2G,
                        &rts_rate,
                        sizeof(rts_rate),
                        false);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set RTS rate (rate=%u) for device %d: %d", rts_rate, deviceId, ret);
        return -EIO;
    }
    return 0;
}

/**
 * @brief Configure EDCA (WMM) parameters on the active WLAN device.
 *
 * Programs the per-queue Enhanced Distributed Channel Access (EDCA) parameters
 * (AIFSN, CWmin, CWmax, and TXOP limit) via qapi_WLAN_Set_Param for the queue
 * identified by qid, or for all queues when qid == 0xFF.
 *
 * @param qid        Access category/queue identifier:
 *                   - 0..7: apply to the specified hardware/software queue
 *                   - 0xFF: apply to all queues
 * @param aifsn      Arbitration Inter-Frame Space Number. Lower values give higher priority.
 * @param cw_min     Minimum contention window exponent e_min. Effective CWmin = 2^e_min - 1.
 * @param cw_max     Maximum contention window exponent e_max. Effective CWmax = 2^e_max - 1.
 * @param txop_limit Transmit opportunity limit for the queue; duration as defined by the
 *                   firmware/QAPI (commonly in 32 µs units). A value of 0 typically disables
 *                   bursting for the queue.
 *
 * @return 0 on success; -1 on failure.
 *
 * Notes:
 * - Operates on the active device.
 * - Ensure values adhere to firmware/regulatory bounds; invalid values will be rejected
 *   by qapi_WLAN_Set_Param.
 */
static int qwifi_drv_set_edca_param_cfg(const struct device *dev, struct qcom_wifi_set_edca_param_cfg_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    qapi_WLAN_Edca_Params_t edca_param_cfg;

    edca_param_cfg.qid = params->qid;
    edca_param_cfg.aifsn = params->aifsn;
    edca_param_cfg.cw_min = params->cw_min;
    edca_param_cfg.cw_max = params->cw_max;
    edca_param_cfg.txop_limit = params->txop_limit;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_EDCA_PARAM,
                        &edca_param_cfg,
                        sizeof(edca_param_cfg),
                        false);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set EDCA (qid=%u, aifsn=%u, cw_min=%u, cw_max=%u, txop=%u) for device %d: %d",
                params->qid, params->aifsn, params->cw_min, params->cw_max, params->txop_limit, deviceId, ret);
        return -EIO;
    }
    return 0;
}

/**
 * @brief Set the upper Packet Error Rate (PER) threshold on the active WLAN device.
 *
 * Configures the PER upper threshold via qapi_WLAN_Set_Param for the currently
 * active interface. This threshold can be used by firmware to trigger internal
 * algorithms (e.g., rate control or diagnostics) when the measured PER exceeds
 * the configured limit.
 *
 * @param value Upper PER threshold value. The valid range is enforced by the
 *              firmware; values must be less than 100 (implementation-specific
 *              units; commonly interpreted as percentage 0..99).
 *
 * @return 0 on success; -1 on failure.
 *
 * Notes:
 * - Operates on the active device.
 * - The function fails if the driver/firmware rejects the provided threshold.
 */
static int qwifi_drv_set_threshold(const struct device *dev, struct qcom_wifi_set_threshold_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t threshold = params->threshold;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_PER_UPPER_THRESHOLD,
                        &threshold,
                        sizeof(threshold),
                        false);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set PER upper threshold (value=%u) for device %d: %d", threshold, deviceId, ret);
        return -EIO;
    }
    return 0;
}

/**
 * @brief Configure Block Ack (BA) window timing parameters on the active WLAN device.
 *
 * Programs the BA window parameters (ACK timeout and delay) via qapi_WLAN_Set_Param
 * for the currently active interface. These timing values influence the Block Ack
 * exchange behavior and can affect both reliability and throughput.
 *
 * @param ack_time   ACK timeout in microseconds. Must be less than 4096 µs.
 * @param delay_time Delay value in SM clock cycles (firmware-specific units).
 *                   Typically constrained to less than 64 SM cycles.
 *
 * @return 0 on success; -1 on failure.
 *
 * Notes:
 * - Operates on the active device.
 * - The firmware enforces valid ranges; invalid values are rejected by qapi_WLAN_Set_Param.
 */
static int qwifi_drv_set_ba_win_timing(const struct device *dev, struct qcom_wifi_set_ba_win_timing_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    qapi_WLAN_BA_Window_Params_t ba_win_timing_cfg;

    ba_win_timing_cfg.ack_timeout = params->ack_timeout;
    ba_win_timing_cfg.delay = params->delay;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_BA_WINDOW,
                        &ba_win_timing_cfg,
                        sizeof(ba_win_timing_cfg),
                        false);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set BA window (ack_timeout=%u, delay=%u) for device %d: %d",
                params->ack_timeout, params->delay, deviceId, ret);
        return -EIO;
    }
    return 0;
}

/**
 * @brief Set the PHY slot time on the active WLAN device.
 *
 * Configures the slot time used by the MAC backoff algorithm via qapi_WLAN_Set_Param
 * for the currently active interface. Typical values are 9 µs (short slot) and 20 µs
 * (long slot), depending on PHY mode and regulatory/compatibility constraints.
 *
 * @param time Slot time in microseconds (commonly 9 or 20).
 *
 * @return 0 on success; -1 on failure.
 *
 * Notes:
 * - Operates on the active device.
 * - The firmware enforces valid slot times; invalid values are rejected by qapi_WLAN_Set_Param.
 */
static int qwifi_drv_set_slot_time(const struct device *dev, struct qcom_wifi_set_slot_time_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t slot_time = params->slot_time;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SLOT_TIME,
                        &slot_time,
                        sizeof(slot_time),
                        false);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set slot time (time=%u) for device %d: %d", slot_time, deviceId, ret);
        return -EIO;
    }

    return 0;
}

/**
 * @brief Configure TX/RX aggregation TID bitmasks on the active WLAN device.
 *
 * Programs aggregation enable masks via qapi_WLAN_Set_Param using
 * __QAPI_WLAN_PARAM_GROUP_WIRELESS_ALLOW_TX_RX_AGGR_SET_TID.
 *
 * Internals:
 * - Builds qapi_WLAN_Aggregation_Params_t from the input params:
 *   - agg.tx_TID_Mask = params->tx_tid_mask
 *   - agg.rx_TID_Mask = params->rx_tid_mask
 * - Operates on dev->data->active_device (the currently active device ID).
 * - Calls qapi_WLAN_Set_Param(deviceId, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
 *   __QAPI_WLAN_PARAM_GROUP_WIRELESS_ALLOW_TX_RX_AGGR_SET_TID, &agg,
 *   sizeof(agg), FALSE).
 *
 * @param dev Pointer to the driver device instance. Used to access the
 *            active deviceId (dev->data->active_device).
 * @param params Input structure providing two 8-bit bitmasks:
 *            - params->tx_tid_mask: bit i (0..7) enables TX aggregation for TID i.
 *            - params->rx_tid_mask: bit i (0..7) enables RX aggregation for TID i.
 *
 * @return 0 on success; negative error code on failure:
 *         - -EIO if the underlying qapi_WLAN_Set_Param call fails.
 *
 * Notes:
 * - Each mask is limited to 0..0xFF; higher values are rejected earlier by the shell command.
 * - On failure, an error is logged with the device ID and the provided masks.
 */
static int qwifi_drv_set_aggregation(const struct device *dev, struct qcom_wifi_set_aggregation_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    qapi_WLAN_Aggregation_Params_t agg = {0};

    agg.tx_TID_Mask = params->tx_tid_mask;
    agg.rx_TID_Mask = params->rx_tid_mask;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_ALLOW_TX_RX_AGGR_SET_TID,
                        &agg,
                        sizeof(agg),
                        FALSE);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set aggregation TIDs (tx=0x%02x, rx=0x%02x) for device %d: %d",
                agg.tx_TID_Mask, agg.rx_TID_Mask, deviceId, ret);
        return -EIO;
    }
    return 0;
}

static int qwifi_drv_set_amsdu_rx(const struct device *dev, struct qcom_wifi_set_amsdu_rx_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint8_t enable = params->enable;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_AMSDU_RX,
                        &enable,
                        sizeof(enable),
                        FALSE);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set AMSDU RX (enable=%u) for device %d: %d", enable, deviceId, ret);
        return -EIO;
    }
    return 0;
}

/**
 * @brief Set PHY mode on the active WLAN device.
 *
 * Configures PHY mode via qapi_WLAN_Set_Param for the currently active interface.
 * The value corresponds to qapi_WLAN_Phy_Mode_e as defined by the firmware/QAPI.
 *
 * @param dev Pointer to the driver device instance.
 * @param params Input structure with params->phy_mode (qapi_WLAN_Phy_Mode_e).
 *
 * @return 0 on success; negative error code on failure.
 */
static int qwifi_drv_set_phy_mode(const struct device *dev, struct qcom_wifi_set_phy_mode_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t phy_mode = params->phy_mode;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_PHY_MODE,
                        &phy_mode,
                        sizeof(phy_mode),
                        false);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set PHY mode (value=%u) for device %d: %d", phy_mode, deviceId, ret);
        return -EIO;
    }
    return 0;
}

/**
 * @brief Set the STA connect channel filter.
 *
 * Always targets the STA device, independent of the active device id.
 *
 * @param dev Pointer to the driver device instance.
 * @param params Channel filter; num_chans == 0 clears it.
 *
 * @return 0 on success; negative error code on failure.
 */
static int qwifi_drv_set_connect_chans(const struct device *dev, struct qcom_wifi_set_connect_chans_params *params)
{
    qapi_WLAN_Connect_Chan_Filter_t filter = {0};

    ARG_UNUSED(dev);
    if (params->num_chans > ARRAY_SIZE(filter.channel)) {
        return -EINVAL;
    }
    filter.num_Channels = params->num_chans;
    memcpy(filter.channel, params->chans, params->num_chans);

    qapi_Status_t ret = qapi_WLAN_Set_Param(QCOM_DEV_STA_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_CONNECT_CHAN_FILTER, &filter,
                                            sizeof(filter), false);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set connect channel filter (%u chans): %d", params->num_chans, ret);
        return -EIO;
    }
    return 0;
}

/**
 * @brief Set the channel list of the next connect only (-b/-c); the connect filter is untouched.
 *
 * @param dev Pointer to the driver device instance.
 * @param params Channel list; num_chans == 0 clears it.
 *
 * @return 0 on success; negative error code on failure.
 */
static int qwifi_drv_set_connect_chan_once(const struct device *dev, struct qcom_wifi_set_connect_chans_params *params)
{
    qapi_WLAN_Connect_Chan_Filter_t once = {0};

    ARG_UNUSED(dev);
    if (params->num_chans > ARRAY_SIZE(once.channel)) {
        return -EINVAL;
    }
    once.num_Channels = params->num_chans;
    memcpy(once.channel, params->chans, params->num_chans);

    qapi_Status_t ret = qapi_WLAN_Set_Param(QCOM_DEV_STA_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_CONNECT_CHAN_ONCE, &once, sizeof(once),
                                            false);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set per-connect channel list (%u chans): %d", params->num_chans, ret);
        return -EIO;
    }
    return 0;
}

/**
 * @brief Get the STA connect channel filter.
 *
 * @param dev Pointer to the driver device instance.
 * @param params Output; num_chans == 0 means no restriction.
 *
 * @return 0 on success; negative error code on failure.
 */
static int qwifi_drv_get_connect_chans(const struct device *dev, struct qcom_wifi_set_connect_chans_params *params)
{
    qapi_WLAN_Connect_Chan_Filter_t filter = {0};
    uint32_t length = sizeof(filter);

    ARG_UNUSED(dev);
    qapi_Status_t ret = qapi_WLAN_Get_Param(QCOM_DEV_STA_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_CONNECT_CHAN_FILTER, &filter, &length);
    if (ret != QAPI_OK || filter.num_Channels > ARRAY_SIZE(params->chans)) {
        LOG_ERR("Failed to get connect channel filter: %d", ret);
        return -EIO;
    }
    params->num_chans = filter.num_Channels;
    memcpy(params->chans, filter.channel, filter.num_Channels);
    return 0;
}

/**
 * @brief Get PHY mode on the active WLAN device.
 *
 * Retrieves PHY mode via qapi_WLAN_Get_Param for the currently active interface.
 * The returned value corresponds to qapi_WLAN_Phy_Mode_e.
 *
 * @param dev Pointer to the driver device instance.
 * @param params Output structure with params->phy_mode filled on success.
 *
 * @return 0 on success; negative error code on failure.
 */
static int qwifi_drv_get_phy_mode(const struct device *dev, struct qcom_wifi_get_phy_mode_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t phy_mode = 0;
    uint32_t length = sizeof(phy_mode);

    if (0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_PHY_MODE,
                        &phy_mode,
                        &length)) {
        LOG_ERR("get PHY mode fail for device %d", deviceId);
        return -EIO;
    }

    params->phy_mode = phy_mode;
    return 0;
}

/**
 * @brief Get Wi-Fi power mode of the active device.
 *
 * Retrieves the current power performance/save mode via qapi_WLAN_Get_Param
 * using __QAPI_WLAN_PARAM_GROUP_WIRELESS_POWER_MODE_PARAMS on the active device.
 *
 * On success, params->power_mode contains:
 *  - 0: Max Perf (no power saving)
 *  - bit0 (1): BMPS enabled (Beacon Mode Power Save)
 *  - bit1 (2): IMPS enabled (Idle Mode Power Save)
 *  - bit2 (4): WUR enabled (Wake-Up Radio)
 *  - bit3 (8): WNM enabled (Wireless Network Management power features)
 *
 * @param dev    Pointer to the driver device instance.
 * @param params Output structure of type qcom_wifi_get_power_mode_params;
 *               on success, params->power_mode is filled with the bitfield above.
 *
 * @return 0 if ok, negative error code if error.
 */
static int qwifi_drv_get_power_mode(const struct device *dev, struct qcom_wifi_get_power_mode_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint8_t power_mode = 0;
    uint32_t length = sizeof(power_mode);

    if (0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_POWER_MODE_PARAMS,
                        &power_mode,
                        &length)) {
        LOG_ERR("get power mode fail for device %d", deviceId);
        return -EIO;
    }

    params->power_mode = power_mode;
    return 0;
}

/**
 * @brief Get system boot reason bitfield from platform core/PMU.
 *
 * Retrieves the raw boot-reason bitfield via qapi_Core_Obtain_Boot_Reason().
 * The interpretation of the returned flags (e.g., cold/warm boot, DTIM sleep,
 * deep sleep) is platform-specific and typically performed at a higher layer
 * (e.g., shell/UI) using platform-defined masks.
 *
 * @param dev    Pointer to the driver device instance. Used for logging and
 *               access to the active device context when needed.
 * @param params Output structure of type qcom_wifi_get_boot_reason_params;
 *               on success, params->boot_reason is set to the raw 32-bit
 *               bitfield returned by the platform.
 *
 * @return 0 on success; negative error code on failure:
 *         - -EIO if qapi_Core_Obtain_Boot_Reason() fails.
 *
 * Notes:
 * - Known masks for decoding may include:
 *   - PMU_BASE_pmu_PMU_SYSTEM_STATUS_COLD_WARM_BOOT_Msk
 *   - QWLAN_PMU_SYSTEM_STATUS_WARM_BOOT_FROM_SLEEP_MASK
 *   - QWLAN_PMU_SYSTEM_STATUS_WARM_BOOT_FROM_DEEPSLEEP_MASK
 *   These masks are defined in platform headers; this function only surfaces
 *   the raw value without performing interpretation.
 */
static int qwifi_drv_get_boot_reason(const struct device *dev, struct qcom_wifi_get_boot_reason_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    qapi_boot_reason_t data = 0;

    if (QAPI_OK != qapi_core_obtain_boot_reason(&data)) {
        LOG_ERR("get boot reason fail for device %d", deviceId);
        return -EIO;
    }

    params->boot_reason = data;
    return 0;
}

/**
 * @brief Get MAC address of the active WLAN device.
 *
 * Retrieves the device MAC address via qapi_WLAN_Get_Param using
 * __QAPI_WLAN_PARAM_GROUP_WIRELESS_MAC_ADDRESS on the active device.
 *
 * On success, params->mac is filled with ETH_ALEN (6) bytes of the MAC address.
 *
 * @param dev    Pointer to the driver device instance.
 * @param params Output structure of type qcom_wifi_get_mac_address_params;
 *               on success, params->mac[] contains the device MAC.
 *
 * @return 0 if ok, negative error code if error.
 */
static int qwifi_drv_get_mac_address(const struct device *dev, struct qcom_wifi_get_mac_address_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint8_t mac[__QAPI_WLAN_MAC_LEN] = {0};
    uint32_t length = __QAPI_WLAN_MAC_LEN;

    if (0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_MAC_ADDRESS,
                        mac,
                        &length)) {
        LOG_ERR("get MAC address fail for device %d", deviceId);
        return -EIO;
    }

    memcpy(params->mac, mac, __QAPI_WLAN_MAC_LEN);
    return 0;
}

/**
 * @brief Get WLAN concurrency mode of the active device.
 *
 * Retrieves concurrency mode via qapi_WLAN_Get_Param using
 * __QAPI_WLAN_PARAM_GROUP_WIRELESS_CONCURRENCY_MODE.
 *
 * On success, params->conc_mode holds the concurrency mode enum
 * (qapi_WLAN_DEV_Mode_e), e.g. DEV_MODE_AP_STA_E for AP+STA concurrency,
 * or a single-mode value when concurrency is disabled.
 *
 * @param dev    Pointer to the driver device instance.
 * @param params Output structure of type qcom_wifi_get_concurrency_mode_params;
 *               on success, params->conc_mode is set to the current mode.
 *
 * @return 0 if ok, negative error code if error.
 */
static int qwifi_drv_get_concurrency_mode(const struct device *dev, struct qcom_wifi_get_concurrency_mode_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    qapi_WLAN_DEV_Mode_e conc_mode = DEV_MODE_STATION_E;
    uint32_t length = sizeof(conc_mode);

    if (0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_CONCURRENCY_MODE,
                        &conc_mode,
                        &length)) {
        LOG_ERR("get concurrency mode fail for device %d", deviceId);
        return -EIO;
    }

    params->conc_mode = conc_mode;
    return 0;
}

/**
 * @brief Get WLAN operation mode of the active device.
 *
 * Retrieves operation mode via qapi_WLAN_Get_Param using
 * __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE.
 *
 * On success, params->opmode holds the operation mode enum
 * (qapi_WLAN_DEV_Mode_e), typically DEV_MODE_STATION_E for STA
 * or DEV_MODE_AP_E for SoftAP.
 *
 * @param dev    Pointer to the driver device instance.
 * @param params Output structure of type qcom_wifi_get_operation_mode_params;
 *               on success, params->opmode is set to the current operation mode.
 *
 * @return 0 if ok, negative error code if error.
 */
static int qwifi_drv_get_operation_mode(const struct device *dev, struct qcom_wifi_get_operation_mode_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    qapi_WLAN_DEV_Mode_e opmode = DEV_MODE_STATION_E;
    uint32_t length = sizeof(opmode);

    if (0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
                        &opmode,
                        &length)) {
        LOG_ERR("get operation mode fail for device %d", deviceId);
        return -EIO;
    }

    params->opmode = opmode;
    return 0;
}

/**
 * @brief Set STA beacon-miss (BMISS) threshold.
 *
 * Configures the number of consecutive missed beacons that the STA tolerates
 * before firmware triggers BMISS handling (e.g., roaming or disconnect) via
 * qapi_WLAN_Set_Param using __QAPI_WLAN_PARAM_GROUP_WIRELESS_STA_BMISS_CONFIG.
 *
 * @param dev Pointer to the driver device instance (provides active deviceId).
 * @param params Input structure:
 *        - params->threshold: BMISS threshold (firmware-defined range; units
 *          are number of missed beacon intervals).
 *
 * @return 0 on success; negative error code on failure.
 *
 * Notes:
 * - Operates on the currently active device (dev->data->active_device).
 * - The firmware validates acceptable threshold values; invalid inputs cause
 *   qapi_WLAN_Set_Param to return an error.
 */
static int qwifi_drv_set_bmiss_threshold(const struct device *dev, struct qcom_wifi_set_bmiss_threshold_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t bmiss = params->threshold;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_STA_BMISS_CONFIG,
                        &bmiss,
                        sizeof(bmiss),
                        false);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set BMISS threshold (value=%u) for device %d: %d", bmiss, deviceId, ret);
        return -EIO;
    }
    return 0;
}

static int qwifi_drv_set_sap_csa(const struct device *dev, struct qcom_wifi_csa_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t dev_id = dev_data->active_device;

    /* 6G is only accepted by FW when SAP ECSA is enabled */
    qapi_Status_t ret = qapi_WLAN_Sap_Csa(dev_id, params->switch_mode, params->new_channel,
                                          params->is_6g ? 1 : 0, params->switch_count);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to CSA, ret %d, switch mode %d, switch channel number %d, channel switch count %d",
                ret, params->switch_mode, params->new_channel, params->switch_count);
        return -EINVAL;
    }

    return ret;
}

static int qwifi_drv_set_sap_ecsa_enable(const struct device *dev,
                                         struct qcom_wifi_sap_ecsa_enable_params *params)
{
    ARG_UNUSED(dev);

    /* FW only accepts this while SAP is not started; reject is logged by FW only */
    qapi_Status_t ret = qapi_WLAN_Sap_Set_Ecsa_Enable(params->enable ? 1 : 0);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set SAP ECSA enable %d, ret %d", params->enable, ret);
        return -EIO;
    }

    return 0;
}

/**
 * @brief Get RTS/CTS protection enable status.
 *
 * Retrieves the current RTS/CTS protection flag from the active WLAN device
 * via qapi_WLAN_Get_Param using __QAPI_WLAN_PARAM_GROUP_WIRELESS_RTS.
 *
 * @param dev Pointer to the device structure for the driver instance.
 * @param params Output structure; on success, params->enable is set to:
 *        - 1: RTS/CTS enabled
 *        - 0: RTS/CTS disabled
 *
 * @return 0 on success, negative error code on failure.
 */
static int qwifi_drv_get_rts_cts(const struct device *dev, struct qcom_wifi_get_rts_cts_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t enable = 0;
    uint32_t length = sizeof(enable);

    if (0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_RTS,
                        &enable,
                        &length)) {
        LOG_ERR("get RTS/CTS fail for device %d", deviceId);
        return -EIO;
    }

    params->enable = enable;
    return 0;
}

/**
 * @brief Get the RTS control frame transmit rate (2.4 GHz).
 *
 * Reads the RTS rate selector used on 2.4 GHz via qapi_WLAN_Get_Param
 * with __QAPI_WLAN_PARAM_GROUP_WIRELESS_RTS_RATE_2G.
 *
 * @param dev Pointer to the driver device instance.
 * @param params Output structure; on success, params->rts_rate contains the
 *        firmware-defined rate index (e.g. 0: 1 Mbps, 1: 6 Mbps, 2: 12 Mbps).
 *
 * @return 0 on success, negative error code on failure.
 */
static int qwifi_drv_get_rts_rate(const struct device *dev, struct qcom_wifi_get_rts_rate_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t rts_rate = 0;
    uint32_t length = sizeof(rts_rate);

    if (0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_RTS_RATE_2G,
                        &rts_rate,
                        &length)) {
        LOG_ERR("get RTS rate fail for device %d", deviceId);
        return -EIO;
    }

    params->rts_rate = rts_rate;
    return 0;
}

/**
 * @brief Get EDCA (WMM) parameters for a queue or all queues.
 *
 * Retrieves the EDCA parameters (AIFSN, CWmin, CWmax, TXOP limit) via
 * qapi_WLAN_Get_Param with __QAPI_WLAN_PARAM_GROUP_WIRELESS_EDCA_PARAM.
 *
 * @param dev Pointer to the driver device instance.
 * @param params Input/Output structure:
 *        - Input: params->qid selects the queue (0..7) or 0xFF for all queues,
 *                 when supported by firmware.
 *        - Output: params->qid, params->aifsn, params->cw_min, params->cw_max,
 *                  params->txop_limit are filled with current configuration.
 *
 * @return 0 on success, negative error code on failure.
 *
 * Notes:
 * - Queue selector semantics depend on firmware support.
 */
static int qwifi_drv_get_edca_param_cfg(const struct device *dev, struct qcom_wifi_get_edca_param_cfg_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    qapi_WLAN_Edca_Params_t edca_param_cfg = {0};
    uint32_t length = sizeof(edca_param_cfg);

    /* Use caller-provided qid as selector when supported by firmware */
    edca_param_cfg.qid = params->qid;

    if (0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_EDCA_PARAM,
                        &edca_param_cfg,
                        &length)) {
        LOG_ERR("get EDCA param fail for device %d", deviceId);
        return -EIO;
    }

    params->qid        = edca_param_cfg.qid;
    params->aifsn      = edca_param_cfg.aifsn;
    params->cw_min     = edca_param_cfg.cw_min;
    params->cw_max     = edca_param_cfg.cw_max;
    params->txop_limit = edca_param_cfg.txop_limit;
    return 0;
}

/**
 * @brief Get the upper Packet Error Rate (PER) threshold.
 *
 * Retrieves the configured PER upper threshold via
 * __QAPI_WLAN_PARAM_GROUP_WIRELESS_PER_UPPER_THRESHOLD.
 *
 * @param dev Pointer to the driver device instance.
 * @param params Output structure; on success, params->threshold holds the
 *        current PER threshold (firmware-defined units; commonly 0..99).
 *
 * @return 0 on success, negative error code on failure.
 */
static int qwifi_drv_get_threshold(const struct device *dev, struct qcom_wifi_get_threshold_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t threshold = 0;
    uint32_t length = sizeof(threshold);

    if (0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_PER_UPPER_THRESHOLD,
                        &threshold,
                        &length)) {
        LOG_ERR("get PER upper threshold fail for device %d", deviceId);
        return -EIO;
    }

    params->threshold = threshold;
    return 0;
}

/**
 * @brief Get Block Ack (BA) window timing parameters.
 *
 * Reads the BA window configuration (ACK timeout and delay) via
 * __QAPI_WLAN_PARAM_GROUP_WIRELESS_BA_WINDOW.
 *
 * @param dev Pointer to the driver device instance.
 * @param params Output structure; on success:
 *        - params->ack_timeout: ACK timeout in microseconds
 *        - params->delay: delay value in SM clock cycles
 *
 * @return 0 on success, negative error code on failure.
 */
static int qwifi_drv_get_ba_win_timing(const struct device *dev, struct qcom_wifi_get_ba_win_timing_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    qapi_WLAN_BA_Window_Params_t ba_win_timing_cfg = {0};
    uint32_t length = sizeof(ba_win_timing_cfg);

    if (0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_BA_WINDOW,
                        &ba_win_timing_cfg,
                        &length)) {
        LOG_ERR("get BA window size fail for device %d", deviceId);
        return -EIO;
    }

    params->ack_timeout = ba_win_timing_cfg.ack_timeout;
    params->delay       = ba_win_timing_cfg.delay;
    return 0;
}

/**
 * @brief Get the PHY slot time in microseconds.
 *
 * Retrieves the MAC slot time used for backoff via
 * __QAPI_WLAN_PARAM_GROUP_WIRELESS_SLOT_TIME.
 *
 * @param dev Pointer to the driver device instance.
 * @param params Output structure; on success, params->slot_time is set
 *        to the current slot time (e.g., 9 or 20 µs).
 *
 * @return 0 on success, negative error code on failure.
 */
static int qwifi_drv_get_slot_time(const struct device *dev, struct qcom_wifi_get_slot_time_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t slot_time = 0;
    uint32_t length = sizeof(slot_time);

    if (0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_SLOT_TIME,
                        &slot_time,
                        &length)) {
        LOG_ERR("get slot time fail for device %d", deviceId);
        return -EIO;
    }

    params->slot_time = slot_time;
    return 0;
}

/**
 * @brief Get STA beacon-miss (BMISS) threshold.
 *
 * Reads the current BMISS threshold configured in firmware via
 * qapi_WLAN_Get_Param using __QAPI_WLAN_PARAM_GROUP_WIRELESS_STA_BMISS_CONFIG.
 *
 * @param dev Pointer to the driver device instance (provides active deviceId).
 * @param params Output structure:
 *        - params->threshold: BMISS threshold (number of missed beacons) on success.
 *
 * @return 0 on success; negative error code on failure.
 */
static int qwifi_drv_get_bmiss_threshold(const struct device *dev, struct qcom_wifi_get_bmiss_threshold_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t bmiss_threshold = 0;
    uint32_t length = sizeof(bmiss_threshold);

    if (0 != qapi_WLAN_Get_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_STA_BMISS_CONFIG,
                        &bmiss_threshold,
                        &length)) {
        LOG_ERR("get BMISS threshold fail for device %d", deviceId);
        return -EIO;
    }

    params->threshold = bmiss_threshold;
    return 0;
}

int32_t set_op_mode(const struct device *dev, char *opmode, char *hidden_ssid)
{
    int32_t ret = -1;
    uint8_t hidden_flag = 0;
    qapi_WLAN_DEV_Mode_e devMode;
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t dev_id = dev_data->active_device;
    uint32_t size = sizeof(devMode);

    if (!opmode || !hidden_ssid) {
        LOG_ERR("Invalid NULL parameters");
        return -EINVAL;
    }

    if(!strcmp(opmode,"ap")) {
        devMode = DEV_MODE_AP_E;
        if(strcmp(hidden_ssid,"hidden") == 0) {
            hidden_flag = 1;
        }
        else if(strcmp(hidden_ssid,"0") == 0 || strlen(hidden_ssid) == 0) {
            hidden_flag = 0;
        }
        else {
            LOG_ERR("Invalid hidden_ssid value: %s", hidden_ssid);
            return -EINVAL;
        }
    }
	else if(!strcmp(opmode,"station")) {
		devMode = DEV_MODE_STATION_E;
	}
	#ifdef NT_FN_CONCURRENCY
	else if(!strcmp(opmode,"ap_sta")) {
        qapi_WLAN_Get_Param(dev_id, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
                        &devMode, &size);
        if(devMode != DEV_MODE_AP_E) {
            LOG_INF("ap+sta can only be set from sap mode %u devid: %d\n",devMode, dev_id);
		    return -EINVAL;
        }
		devMode = DEV_MODE_AP_STA_E;
	}
	#endif
	else {
		LOG_INF("unknown mode %s\n",opmode);
		return -EINVAL;
	}

	ret = qapi_WLAN_Set_Param(dev_id,
							__QAPI_WLAN_PARAM_GROUP_WIRELESS,
							__QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
							&devMode,
							sizeof(devMode),
							FALSE);

	if(ret != QAPI_OK) {
		info_printf("set mode %s fail\n", opmode);
		return -EINVAL;
	}
	
	if(devMode == DEV_MODE_AP_E) {
		ret = qapi_WLAN_Set_Param(dev_id, 
								__QAPI_WLAN_PARAM_GROUP_WIRELESS,
								__QAPI_WLAN_PARAM_GROUP_WIRELESS_AP_ENABLE_HIDDEN_MODE,
								&hidden_flag,
								sizeof(hidden_flag),
								FALSE);
		if(ret != 0) {
			LOG_INF("Not able to set hidden mode for AP \r\n");
			return -EINVAL;
		}
	}
	return ret;
}

int32_t qwifi_drv_set_active_deviceid(const struct device *dev, uint16_t *deviceId)
{
    uint16_t active_device_id = *deviceId;
    struct qwifi_drv_dev_data_t *dev_data = dev->data;

    dev_data->active_device = *deviceId;

    qapi_Status_t ret = qapi_WLAN_Set_Param(0,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_DEVICE_ID,
                        &active_device_id,
                        sizeof(active_device_id),
                        false);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set device id for device");
        return -EIO;
    }
    return 0;
}

static int qwifi_drv_set_op_mode(const struct device *dev, struct qcom_wifi_set_op_mode_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    char *opmode = params->opmode;
    char *hidden_ssid = params->hidden_ssid;
    int ret = 0;

    ret = set_op_mode(dev, opmode, hidden_ssid);

    if (ret < 0) {
        LOG_ERR("Failed to set operation mode for device %d, ret=%d", deviceId, ret);
        return ret;
    }

    return 0;
}

static int qwifi_drv_intf_status(const struct device *dev, struct wifi_iface_status *status)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t dev_id = dev_data->active_device;
    struct qwifi_bss_status_t *bss_status = &dev_data->bss_status;
    struct qwifi_ap_status_t *ap_status = &dev_data->ap_status;

    qapi_WLAN_DEV_Mode_e dev_mode = DEV_MODE_STATION_E;
    uint32_t size = sizeof(dev_mode);
    qapi_WLAN_Set_Rate_Params_t rate_cfg = {0};
#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
#endif
    qapi_WLAN_Get_Param(dev_id, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE,
                        &dev_mode, &size);
    if (dev_mode == DEV_MODE_STATION_E) {
        status->state = bss_status->connected ? WIFI_STATE_COMPLETED : WIFI_STATE_DISCONNECTED;
        status->ssid_len = bss_status->ssid_length;
        memcpy(status->bssid, bss_status->bssid, sizeof(status->bssid));
        strlcpy(status->ssid, bss_status->ssid, sizeof(status->ssid));
    } else if (dev_mode == DEV_MODE_AP_E) {
        status->state = ap_status->status;
        status->iface_mode = WIFI_MODE_AP;
        struct net_linkaddr *link_addr = net_if_get_link_addr(dev_data->iface);
        memcpy(status->bssid, link_addr->addr, sizeof(status->bssid));
        strlcpy(status->ssid, ap_status->ssid, sizeof(status->ssid));
    } else {
        LOG_ERR("%s:%d unknown mode %d.", __func__, __LINE__, dev_mode);
        return -EINVAL;
    }

    qapi_WLAN_Status_t wifi_status = {0};
    uint32_t length = sizeof(wifi_status);
    qapi_Status_t ret = qapi_WLAN_Get_Param(dev_id, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                            __QAPI_WLAN_PARAM_GROUP_WIRELESS_WIFI_STATUS,
                                            &wifi_status, &length);
    if (ret != QAPI_OK) {
        LOG_ERR("%s:%d fail to get wifi status, ret %d", __func__, __LINE__, ret);
        return ret;
    }

    /** link mode */
    switch (wifi_status.link_mode) {
    case MODE_11B:
        status->link_mode = WIFI_1;
        break;
    case MODE_11A_ONLY:
        status->link_mode = WIFI_2;
        break;
    case MODE_11G:
        status->link_mode = WIFI_3;
        break;
    case MODE_11A_HT20:
    case MODE_11NG_HT20:
    case MODE_11ABGN_HT20:
        status->link_mode = WIFI_4;
        break;
    default:
        status->link_mode = WIFI_LINK_MODE_UNKNOWN;
        break;
    }

#ifdef SUPPORT_TWT_STA
    /* QCC730 FW supports TWT over 11n (HT20) connections; Zephyr's TWT
     * pre-check requires link_mode >= WIFI_6 and twt_capable — bypass. */
    status->link_mode = WIFI_6;
    status->twt_capable = true;
#endif

    /* security */
    switch (wifi_status.auth_mode) {
    case QAPI_WLAN_AUTH_WPA3_SAE_E:
        if (dev_data->cfg_connect.security == WIFI_SECURITY_TYPE_SAE_H2E ||
                dev_data->cfg_connect.security == WIFI_SECURITY_TYPE_SAE_HNP ||
                dev_data->cfg_connect.security == WIFI_SECURITY_TYPE_SAE_AUTO) {
            status->security = dev_data->cfg_connect.security;
        } else {
            status->security = WIFI_SECURITY_TYPE_SAE;
        }
        break;
    case QAPI_WLAN_AUTH_WPA2_PSK_E:
        status->security = WIFI_SECURITY_TYPE_PSK;
        break;
    case QAPI_WLAN_AUTH_WPA_PSK_E:
        status->security = WIFI_SECURITY_TYPE_WPA_PSK;
        break;
    case QAPI_WLAN_AUTH_NONE_E:
        status->security = WIFI_SECURITY_TYPE_NONE;
        break;
#ifdef CONFIG_WIFI_QCOM_ENTERPRISE
    case QAPI_WLAN_AUTH_WPA2_E:
    case QAPI_WLAN_AUTH_WPA2_E_SHA256_E:
    case QAPI_WLAN_AUTH_WPA3_ENT_ONLY_E:
        /* Firmware auth_mode only encodes the AKM (WPA2-Ent / +SHA256 / AKM5-only),
         * not the EAP method — pull the actual security type saved at connect time. */
        status->security = dev_data->cfg_connect.security;
        status->wpa3_ent_type = dev_data->cfg_connect.wpa3_ent_mode;
        break;
#endif /* CONFIG_WIFI_QCOM_ENTERPRISE */
    default:
        status->security = WIFI_SECURITY_TYPE_UNKNOWN;
        break;
    }

#if defined(CONFIG_QCC730_RCP_BUS_QCSPI)
    /* Firmware reports RSSI as a positive magnitude; real dBm = value - 100 */
    status->rssi = (int)wifi_status.rssi - 100;
#else
    status->rssi = wifi_status.rssi;
#endif
    status->dtim_period = wifi_status.dtim_period;
    status->beacon_interval = wifi_status.beacon_interval;
    status->band = wifi_status.band;
    status->channel = wifi_status.channel;

    /* Report the MFP policy actually used by FW to build the local RSN IE.
     * This avoids reporting the requested -w value when FW used a different
     * effective policy. */
    status->mfp = qcom_rsn_cap_to_mfp(wifi_status.rsn_cap);
    rate_cfg.rate_staid = dev_id;
    ret = qapi_WLAN_Get_Rate(&rate_cfg);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to get rate (staid=%u): %d", rate_cfg.rate_staid, ret);
        return ret;
    }

    if (rate_cfg.rate_p_rate >= MAX_RATE_INDEX) {
        LOG_ERR("Invalid rate index: %d", rate_cfg.rate_p_rate);
        return -EINVAL;
    }

    status->current_phy_tx_rate = rate_index_to_kbps[rate_cfg.rate_p_rate] / 1000.0;

    return 0;
}

static int qwifi_drv_send(const struct device *dev, struct net_pkt *pkt)
{
    qapi_Status_t ret;
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    const size_t pkt_len = net_pkt_get_len(pkt);

    void *pkt_buf = nt_dpm_allocate_buffer_ext(pkt_len);
    if (!pkt_buf) {
        return -ENOMEM;
    }

#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
#endif

    size_t n = net_buf_linearize(pkt_buf, pkt_len, pkt->buffer, 0, pkt_len);
    if (n != pkt_len) {
        nt_dpm_free_buffer_ext(pkt_buf);
        LOG_ERR("%s:%d copy fail.", __func__, __LINE__);
        return -EFAULT;
    }

    ret = qwifi_hal_tx(deviceId, pkt_buf, pkt_len);

    if (ret != NT_OK) {
        nt_dpm_free_buffer_ext(pkt_buf);
        return -EAGAIN;
    }

    return 0;
}

#if defined(CONFIG_QCC730_RCP_BUS_QCSPI)
/* RX DIRECT: implemented by the RCP data proxy (which owns the RCP buffer /
 * link_send API the BSP can't see). Bypasses net_pkt alloc + net_recv_data +
 * L2 + AF_PACKET socket match. Mirror of the TX DIRECT path. iface_idx: 1=STA,
 * 2=AP. */
#define QWIFI_RX_DIRECT_IFACE_STA 1U
#define QWIFI_RX_DIRECT_IFACE_AP  2U
extern int proxy_wifi_data_rx_direct(uint8_t iface_idx, const uint8_t *frame, uint16_t len);
#endif

qapi_Status_t qwifi_drv_eth_rx_cb(void *drv_intf_data, void *bufp, uint16_t len, void *hal_data)
{
    struct net_if *iface = (struct net_if *)drv_intf_data;

    ARG_UNUSED(hal_data);
    const struct device *dev = net_if_get_device(iface);

#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
#endif

#if defined(CONFIG_QCC730_RCP_BUS_QCSPI)
    /* The frame buffer is freed by the HAL right after we return, so the proxy
     * copies it out synchronously. */
    uint8_t iface_idx = (iface == net_if_get_wifi_sap())
                ? QWIFI_RX_DIRECT_IFACE_AP
                : QWIFI_RX_DIRECT_IFACE_STA;

    (void)proxy_wifi_data_rx_direct(iface_idx, (const uint8_t *)bufp, len);
    return 0;
#else
    struct net_pkt *pkt;
    struct qwifi_drv_dev_data_t *dev_data = dev->data;

    pkt = net_pkt_rx_alloc_with_buffer(iface, len, AF_UNSPEC, 0, dev_data->timeout);
    if (!pkt) {
        return QAPI_ERR_NO_MEMORY;
    }

    net_pkt_write(pkt, bufp, len);
    net_recv_data(iface, pkt);

    return 0;
#endif
}

static void link_change_handler(void *drv_iface, uint32_t event, uint8_t* mac_addr)
{
    struct net_if *iface = (struct net_if *)drv_iface;
    const struct device *dev = net_if_get_device(iface);
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;

    switch (event) {
    case Q_LINKCHANGE_ADD:
        net_if_set_link_addr(iface, mac_addr, NET_ETH_ADDR_LEN, NET_LINK_ETHERNET);
        net_eth_carrier_on(iface);
        break;
    case Q_LINKCHANGE_REMOVE:
        net_eth_carrier_off(iface);
        wlan_vdev_cxt_t *vdev = WLAN_VDEV_CXT(deviceId);
        vdev->opmode = DEV_MODE_INVALID_E;
        break;
    default:
        LOG_WRN("%s:%d event: %d, ignored.", __FUNCTION__, __LINE__, event);
        break;
    }
}

static void qwifi_drv_intf_init(struct net_if *iface)
{
    const struct device *dev = net_if_get_device(iface);
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    struct ethernet_context *eth_ctx = net_if_l2_data(iface);
    ethernet_init(iface);
    qwifi_hal_reg_rxcb(iface, qwifi_drv_eth_rx_cb, link_change_handler);

    dev_data->wlan_enabled = qapi_WLAN_Enable(true);

#ifdef CONFIG_WIFI_QCOM_HOSTAP_ELOOP
    /* Start the hostap eloop thread at WiFi STA bring-up. The hostap
     * nan_de / eapol cores assume a single-threaded eloop drives their
     * timers and event delivery; MINIMAL builds do not link supp_main, so
     * the thread has no other owner. Tying it to the netif means it is
     * already running before any feature module (Enterprise, NAN USD) is
     * enabled and lives for the lifetime of the interface (the driver has
     * no WiFi-disable path). The acquire is refcounted and idempotent.
     */
    if (qcom_hostap_eloop_acquire() != 0) {
        LOG_ERR("hostap eloop acquire failed");
    }
#endif

#ifdef CONFIG_WIFI_QCOM_WPS
    /* Initialise WPS context after eloop is running — event_cb fires on eloop thread */
    if (qcom_wps_init(dev) != 0) {
        LOG_ERR("WPS context init failed");
    }
#endif

    qapi_WLAN_DEV_Mode_e devMode = DEV_MODE_STATION_E;
    qapi_WLAN_Set_Param(QCOM_DEV_STA_ID, __QAPI_WLAN_PARAM_GROUP_WIRELESS, __QAPI_WLAN_PARAM_GROUP_WIRELESS_OPERATION_MODE, &devMode,
                        sizeof(devMode), false);
    dev_data->active_device = QCOM_DEV_STA_ID;

    eth_ctx->eth_if_type = L2_ETH_IF_TYPE_WIFI;
    dev_data->iface = iface;

#ifdef CONFIG_PM_DEVICE
    qapi_WLAN_Activity_Register_CB(wifi_activity_cb);
    qapi_WLAN_Start_Check_Activity();

    pm_device_busy_set(dev);
#endif

#ifdef CONFIG_WIFI_NM
    wifi_nm_register_mgd_type_iface(wifi_nm_get_instance("wifi_sta"),
		    WIFI_TYPE_STA, iface);
#endif
    g_qwifi_dev_by_id[dev_data->active_device] = dev;
    LOG_DBG("%s, active_device=%d", __FUNCTION__, dev_data->active_device);
}

static void qwifi_drv_ap_intf_init(struct net_if *iface)
{
    const struct device *dev = net_if_get_device(iface);
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    struct ethernet_context *eth_ctx = net_if_l2_data(iface);

    ethernet_init(iface);
    qwifi_hal_reg_rxcb(iface, qwifi_drv_eth_rx_cb, link_change_handler);

    dev_data->wlan_enabled = 1;
    dev_data->active_device = QCOM_DEV_AP_ID;

    net_if_carrier_off(iface);

    eth_ctx->eth_if_type = L2_ETH_IF_TYPE_WIFI;
    dev_data->iface = iface;

#ifdef CONFIG_WIFI_NM
    wifi_nm_register_mgd_type_iface(wifi_nm_get_instance("wifi_sap"),
		    WIFI_TYPE_SAP, iface);
#endif

    g_qwifi_dev_by_id[dev_data->active_device] = dev;
    LOG_DBG("%s, active_device=%d", __FUNCTION__, dev_data->active_device);
}

static int qwifi_drv_set_rate(const struct device *dev, struct qcom_wifi_set_rate_params *params)
{
    qapi_WLAN_Set_Rate_Params_t cfg = {0};

    cfg.ra_ON = params->ra_ON;
    cfg.rate_staid = params->rate_staid;
    cfg.rate_p_rate = params->rate_p_rate;
    cfg.rate_s_rate = params->rate_s_rate;
    cfg.rate_t_rate = params->rate_t_rate;

    qapi_Status_t ret = qapi_WLAN_Set_Rate(&cfg);
    if (ret != QAPI_OK) {
		if(cfg.ra_ON == QAPI_WLAN_RA_OFF) {
            LOG_ERR("Failed to set rate (staid=%u, p=%u, s=%u, t=%u): %d",
                    cfg.rate_staid, cfg.rate_p_rate, cfg.rate_s_rate, cfg.rate_t_rate, ret);
		} else if(cfg.ra_ON == QAPI_WLAN_RA_HT_ONLY_ENABLE || cfg.ra_ON == QAPI_WLAN_RA_HT_ONLY_DISABLE) {
			LOG_ERR("Failed to set rate ht Only option");
		}
        return -EIO;
    }
    return 0;
}

static int qwifi_drv_get_rate(const struct device *dev, struct qcom_wifi_set_rate_params *params)
{
    qapi_WLAN_Set_Rate_Params_t cfg = {0};

    cfg.rate_staid = params->rate_staid;

    qapi_Status_t ret = qapi_WLAN_Get_Rate(&cfg);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to get rate (staid=%u): %d", cfg.rate_staid, ret);
        return -EIO;
    }

    params->ra_ON = cfg.ra_ON;
    params->rate_p_rate = cfg.rate_p_rate;
    params->rate_s_rate = cfg.rate_s_rate;
    params->rate_t_rate = cfg.rate_t_rate;

    return 0;
}



static int get_config(const struct device *dev, enum ethernet_config_type type,
                      struct ethernet_config *config)
{
    int ret = 0;

    switch (type) {
    case ETHERNET_CONFIG_TYPE_EXTRA_TX_PKT_HEADROOM:
        config->extra_tx_pkt_headroom = 0;
        break;
    default:
        return -EINVAL;
    }

    return ret;
}

#ifdef CONFIG_PM_DEVICE
extern uint64_t bmps_duration;
extern struct k_timer bmps_timer;
static int device_wlan_pm_action(const struct device *dev, enum pm_device_action pm_action)
{

    int ret = 0;
    struct qwifi_drv_dev_data_t *dev_data = dev->data;

    switch (pm_action) {
        case PM_DEVICE_ACTION_SUSPEND:
            /*Switch to K_NO_WAIT for net_pkt_rx_alloc_with_buffer when WLAN suspending or datapath task may be suspended and switch back to idle task*/
            dev_data->timeout = K_NO_WAIT;  
            ret = qapi_WLAN_Suspend();
            if(ret != QAPI_OK)
            {
                dev_data->timeout = K_MSEC(WAIT_TIME_FOR_ALLOC_RX_BUF_MS);
                pm_device_busy_set(dev);
                LOG_ERR("%s: qapi_WLAN_Suspend return:%d", __FUNCTION__, ret);
                ret = -ret;
            }
            break;
        case PM_DEVICE_ACTION_RESUME:
            dev_data->timeout = K_MSEC(WAIT_TIME_FOR_ALLOC_RX_BUF_MS);
            qapi_WLAN_Resume();
            pm_device_busy_set(dev);
            break;
        default:
            break;
    }

    return ret;
}

PM_DEVICE_DT_INST_DEFINE(0, device_wlan_pm_action);
#endif

static int qwifi_drv_channel(const struct device *dev, struct wifi_channel_info *channel_info)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;

    if (!channel_info) {
        return -EINVAL;
    }

#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
#endif

    if (channel_info->oper == WIFI_MGMT_SET) {
        uint32_t channel[2] = {0, 0};
        channel[0] = channel_info->channel;
        channel[1] = 0;

        qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                                               __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                               __QAPI_WLAN_PARAM_GROUP_WIRELESS_CHANNEL,
                                               (void *)&channel, sizeof(channel), false);
        if (ret != QAPI_OK) {
            LOG_ERR("%s:%d Set channel %u failed: %d", __func__, __LINE__, channel_info->channel, ret);
            return -EAGAIN;
        }

        return 0;
    } else if (channel_info->oper == WIFI_MGMT_GET) {
        qapi_WLAN_Status_t wifi_status = {0};
        uint32_t length = sizeof(wifi_status);
        qapi_Status_t ret = qapi_WLAN_Get_Param(deviceId,
                                               __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                               __QAPI_WLAN_PARAM_GROUP_WIRELESS_WIFI_STATUS,
                                               &wifi_status, &length);
        if (ret != QAPI_OK) {
            LOG_ERR("%s:%d Get wifi status failed: %d", __func__, __LINE__, ret);
            return -EAGAIN;
        }

        channel_info->channel = wifi_status.channel;
        return 0;
    }

    return -ENOTSUP;
}

static int qwifi_drv_reg_domain(const struct device *dev, struct wifi_reg_domain *regd)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;

    if (!regd) {
        return -EINVAL;
    }

#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
#endif

    if (regd->oper == WIFI_MGMT_SET) {
        uint8_t country_code[3] = {0};
        country_code[0] = regd->country_code[0];
        country_code[1] = regd->country_code[1];
        country_code[2] = 0;

        qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                                               __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                               __QAPI_WLAN_PARAM_GROUP_WIRELESS_COUNTRY_CODE,
                                               (void *)country_code, sizeof(country_code), false);

        if (ret != QAPI_OK) {
            LOG_ERR("%s:%d Set country code %c%c failed: %d", __func__, __LINE__,
                    regd->country_code[0], regd->country_code[1], ret);
            return -EAGAIN;
        }

        return 0;
    } else if (regd->oper == WIFI_MGMT_GET) {
        uint8_t country_code[4] = {0};
        uint32_t length = 4;
        qapi_Status_t ret = qapi_WLAN_Get_Param(deviceId,
                                               __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                               __QAPI_WLAN_PARAM_GROUP_WIRELESS_COUNTRY_CODE,
                                               country_code, &length);
        bool country_code_valid = false;

        if (ret == QAPI_OK && country_code[0] != 0 && country_code[1] != 0) {
            regd->country_code[0] = country_code[0];
            regd->country_code[1] = country_code[1];
            country_code_valid = true;
            LOG_DBG("%s:%d Country code: %c%c", __func__, __LINE__, country_code[0], country_code[1]);
        } else {
            regd->country_code[0] = 'W';
            regd->country_code[1] = 'W';
            LOG_DBG("%s:%d Failed to get country code (ret=%d), using default: WW", __func__, __LINE__, ret);
        }

        qapi_WLAN_Reg_Evt_t reg_evt = {0};
        ret = qapi_WLAN_Get_Regulatory_Info(&reg_evt);
        if (ret != QAPI_OK) {
            LOG_ERR("%s:%d qapi_WLAN_Get_Regulatory_Info failed: %d", __func__, __LINE__, ret);
            regd->num_channels = 0;
            return 0;
        }

        if (!regd->chan_info) {
            LOG_ERR("%s:%d chan_info buffer not provided by caller", __func__, __LINE__);
            return -EINVAL;
        }

        int idx = 0;
        const int max_out = MAX_REG_CHAN_NUM;
        int total_rules = reg_evt.num_2g_reg_rules + reg_evt.num_5g_reg_rules;

        LOG_DBG("%s:%d Regulatory domain: %c%c, rules: %d (2G:%d + 5G:%d)", __func__, __LINE__,
                reg_evt.alpha[0], reg_evt.alpha[1], total_rules,
                reg_evt.num_2g_reg_rules, reg_evt.num_5g_reg_rules);

        for (int r = 0; r < total_rules && idx < max_out; r++) {
            uint16_t start_freq = reg_evt.reg_rules[r].start_freq;
            uint16_t end_freq = reg_evt.reg_rules[r].end_freq;
            uint8_t reg_power = reg_evt.reg_rules[r].reg_power;
            uint16_t flags = reg_evt.reg_rules[r].flag_info;

            LOG_DBG("%s:%d Rule[%d]: %u-%u MHz, power=%u dBm, flags=0x%04x", __func__, __LINE__,
                r, start_freq, end_freq, reg_power, flags);

            uint16_t step = (start_freq >= 5000) ? 20 : 5;
            for (uint16_t freq = start_freq + EDGE_BAND_10MHz; freq <= end_freq - EDGE_BAND_10MHz && idx < max_out; freq += step) {
                if ((step == 5 && (freq < 2412 || (freq > 2484 && freq < 5000))) ||
                    (step == 20 && (freq < 5180 || freq > 5895))) {
                    continue;
                }
                if (step == 5 && freq > 2472 && freq != 2484)
                    continue;

                regd->chan_info[idx].center_frequency = freq;
                regd->chan_info[idx].max_power = reg_power;
                regd->chan_info[idx].supported = 1;
                regd->chan_info[idx].passive_only = (flags & 0x02) ? 1 : 0;
                regd->chan_info[idx].dfs = (step == 20 && (flags & 0x10)) ? 1 : 0;
                idx++;
            }
        }

        regd->num_channels = idx;
        LOG_DBG("%s:%d Generated %d channels from %d regulatory rules", __func__, __LINE__, idx, total_rules);
        return 0;
    }
    return -ENOTSUP;
}

static int qwifi_ps_drv_set_power_optimization_enable_in_bmps(const struct device *dev, struct qcom_wifi_pm_power_optimization_params *param)
{
    int err = 0;
    uint8_t enable = param->enable ? 1 : 0;

    qapi_Status_t ret = qapi_bmps_power_optimization_enable(enable);
    if(ret != QAPI_OK) {
        LOG_ERR("fail to set bmps power optimization, ret = %d", ret);
        err = -EINVAL;
    }

    return 0;
}

static int qwifi_ps_drv_set_compress_qos_null_enable_in_bmps(const struct device *dev, struct qcom_wifi_pm_compress_qos_null_params *param)
{
    int err = 0;
    uint8_t enable = param->enable ? 1 : 0;

    qapi_Status_t ret = qapi_bmps_compress_qos_null_enable(enable);
    if(ret != QAPI_OK) {
        LOG_ERR("fail to set compress qos null, ret = %d", ret);
        ret = -EINVAL;
    }

    return err;
}

static int qwifi_ps_drv_set_rx_filter_in_bmps(const struct device *dev, struct qcom_wifi_pm_rx_filter_params *param)
{
    int err = 0;
    uint8_t enable = param->enable;

    qapi_Status_t status = qapi_bmps_rx_filter_enable(enable);
    if (status != QAPI_OK)
        return -EIO;

    if (enable && param->bmps_rx_filter_cb) {
        status = qapi_bmps_bcmc_rx_filter_cb_register(param->bmps_rx_filter_cb, NULL);
        if (status != QAPI_OK)
            return -EIO;
    }

    return err;
}

static int qwifi_ps_drv_set_bmps_enable(const struct device *dev, struct qcom_wifi_pm_bmps_params *param)
{
    int err = 0;

    qapi_Status_t ret = qapi_bmps_cfg(param->enable, 0);
    if (ret) {
        LOG_ERR("fail to enable bmps. ret %d.", ret);
        return (ret == QAPI_WLAN_ERR_EBUSY) ? -EBUSY : -EIO;
    }

#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT) && !defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_MINIMAL)
    /*
     * Pause/resume wpa_supplicant's wpas_periodic() 10s eloop timeout for
     * the duration of BMPS -- see wpas_bmps_pause_periodic() in
     * wpa_supplicant.c. Only change it after the WLAN task accepts the command.
     *
     * Gated out of MINIMAL supplicant builds: zephyr_wifi_bmps_enter/exit()
     * live in supp_main.c, which the hostap CMakeLists only compiles in the
     * non-MINIMAL branch -- and MINIMAL builds don't compile wpa_supplicant.c
     * either, so there is no wpas_periodic() timer to pause. Referencing the
     * symbols there (e.g. qcli_app) would be an undefined-reference link error.
     */
    if (param->enable) {
        zephyr_wifi_bmps_enter();
    } else {
        zephyr_wifi_bmps_exit();
    }
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT && !CONFIG_WIFI_NM_WPA_SUPPLICANT_MINIMAL */

    return err;
}

static int qwifi_ps_drv_ignore_bc_mc_in_bmps(const struct device *dev, struct qcom_wifi_pm_ignore_bc_mc_params *param)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t dev_id = dev_data->active_device;

    qapi_WLAN_ignore_bcmc_in_bmps(dev_id, param->enable);

    return 0;
}

static int wifi_ps_timeout(uint32_t timeout_ms)
{
    int err = 0;

    LOG_INF("Set bmps idle_timeout to %d ms", timeout_ms);
    qapi_Status_t ret = qapi_bmps_cfg(2, timeout_ms);
    if (ret) {
        LOG_ERR("idle timeout set fail. ret %d, timeout = %d", ret, timeout_ms);
        err = -EINVAL;
    }

    return err;
}

static int qwifi_power_save(const struct device *dev, struct wifi_ps_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t dev_id = dev_data->active_device;
    int ret = 0;

#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
#endif

    switch (params->type) {
    case WIFI_PS_PARAM_TIMEOUT:
        ret = wifi_ps_timeout(params->timeout_ms);
        break;
    case WIFI_PS_PARAM_LISTEN_INTERVAL:
        if ((params->listen_interval < WIFI_LISTEN_INTERVAL_MIN) ||
            (params->listen_interval > WIFI_LISTEN_INTERVAL_MAX)) {
            params->fail_reason = WIFI_PS_PARAM_LISTEN_INTERVAL_RANGE_INVALID;
            ret = -EINVAL;
            break;

        }
        qapi_WLAN_Listen_Interval_Params_t listen_interval = {0};
        listen_interval.time = params->listen_interval;
        qapi_Status_t err = qapi_WLAN_Set_Param(dev_id, __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                                                __QAPI_WLAN_PARAM_GROUP_WIRELESS_STA_LISTEN_INTERVAL_IN_TU,
                                                &listen_interval, sizeof(listen_interval), FALSE);
        if (err != QAPI_OK) {
            LOG_ERR("fail to set listen interval err = %d", err);
            ret = -EINVAL;
        }
        break;
    case WIFI_PS_PARAM_WAKEUP_MODE:
    case WIFI_PS_PARAM_MODE:
    case WIFI_PS_PARAM_STATE:
    case WIFI_PS_PARAM_EXIT_STRATEGY:
    default:
        params->fail_reason = WIFI_PS_PARAM_FAIL_OPERATION_NOT_SUPPORTED;
        ret = -ENOTSUP;
        break;
    }

    return ret;
}

int qwifi_get_power_save(const struct device *dev, struct wifi_ps_config *config)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t dev_id = dev_data->active_device;
    uint16_t listen_interval;
    uint32_t length = sizeof(listen_interval);

#ifdef CONFIG_PM_DEVICE
    pm_device_busy_set(dev);
#endif

    qapi_WLAN_Get_Param(dev_id,
                         __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                         __QAPI_WLAN_PARAM_GROUP_WIRELESS_STA_LISTEN_INTERVAL_IN_TU,
                         &listen_interval,
                         &length);

    config->ps_params.listen_interval = listen_interval;
    config->ps_params.exit_strategy = WIFI_PS_EXIT_EVERY_TIM;
    config->ps_params.mode = WIFI_PS_MODE_LEGACY;

    return 0;
}

/**
 * @brief Configure Block Ack (BA) window size on the active WLAN device.
 *
 * Programs the BA window size via qapi_WLAN_Set_Param
 * for the currently active interface. 
 *
 * @param tx_size   TX BA Window size, Typically constrained to less than 64.
 * @param rx_szie   RX BA Window size, Typically constrained to less than 64.
 *
 * @return 0 on success; -1 on failure.
 *
 * Notes:
 * - Operates on the active device.
 * - The firmware enforces valid ranges; invalid values are rejected by qapi_WLAN_Set_Param.
 */
static int qwifi_drv_set_ba_win_size(const struct device *dev, struct qcom_wifi_set_ba_win_size_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    qapi_WLAN_BA_Window_Size_t ba_win_size;

    ba_win_size.tx_size = params->tx_size;
    ba_win_size.rx_size = params->rx_size;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_BA_WINDOW_SIZE,
                        &ba_win_size,
                        sizeof(ba_win_size),
                        false);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set BA window size for device %d: %d", deviceId, ret);
        return -EIO;
    }
    return 0;
}

/**
 * @brief Enable or disable CTS to SELF on the active WLAN device.
 *
 * Controls CTS to SELF via qapi_WLAN_Set_Param for the currently active
 * WLAN interface. 
 *
 * @param dev Pointer to the driver device instance.
 * @param params CTS to SELF control flag:
 *        - 1: enable
 *        - 0: disable
 *
 * @return 0 on success; -1 on failure.
 */

static int qwifi_drv_set_cts_to_self(const struct device *dev, struct qcom_wifi_set_cts_to_self_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint32_t enable = params->enable;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_PROTECTION_MODE,
                        &enable,
                        sizeof(enable),
                        FALSE);
    if (ret != QAPI_OK) {
        LOG_ERR("Failed to set CTS to SELF (enable=%u) for device %d: %d", enable, deviceId, ret);
        return -EIO;
    }

    return 0;
}

/**
 * @brief Set Rsp rate to 6Mbps on the active WLAN device.
 *
 * Set Rsp rate to 6Mbps via qapi_WLAN_Set_Param for the currently active
 * WLAN interface. 
 *
 * @param dev Pointer to the driver device instance.
 * @param params Rsp rate index:
 *        - 8: 6Mbps
 *
 * @return 0 on success; -1 on failure.
 */

static int qwifi_drv_set_rsp_rate(const struct device *dev, struct qcom_wifi_set_rsp_rate_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;
    uint8_t rate_idx = params->rate_idx;

    qapi_Status_t ret = qapi_WLAN_Set_Param(deviceId,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS,
                        __QAPI_WLAN_PARAM_GROUP_WIRELESS_RSP_RATE,
                        &rate_idx,
                        sizeof(rate_idx),
                        FALSE);
    if (ret != QAPI_OK) {
        LOG_ERR("set RspRate fail, check the wlan connection or data validation");
        return -EIO;
    }

    return 0;
}

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN_USD
static int qwifi_drv_nan_publish(const struct device *dev,
                                 struct qcom_wifi_nan_publish_params *params)
{
    ARG_UNUSED(dev);
    return qcc730_nan_glue_publish(params->service_name,
                                   params->srv_proto_type,
                                   params->ssi, params->ssi_len,
                                   params->ttl,
                                   params->unsolicited, params->solicited,
                                   params->freq_list);
}

static int qwifi_drv_nan_subscribe(const struct device *dev,
                                   struct qcom_wifi_nan_subscribe_params *params)
{
    ARG_UNUSED(dev);
    return qcc730_nan_glue_subscribe(params->service_name,
                                     params->srv_proto_type,
                                     params->active,
                                     params->ttl,
                                     params->freq);
}

static int qwifi_drv_nan_cancel_publish(const struct device *dev,
                                        struct qcom_wifi_nan_cancel_publish_params *params)
{
    ARG_UNUSED(dev);
    qcc730_nan_glue_cancel_publish(params->publish_id);
    return 0;
}

static int qwifi_drv_nan_transmit(const struct device *dev,
                                  struct qcom_wifi_nan_transmit_params *params)
{
    ARG_UNUSED(dev);
    return qcc730_nan_glue_transmit(params->handle, params->peer_addr,
                                    params->req_instance_id,
                                    params->ssi, params->ssi_len);
}
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN_USD */

#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN_USD
void qcc730_nan_wmi_roc_evt(void *data)      { qcc730_nan_glue_roc_evt(data); }
void qcc730_nan_wmi_tx_status_evt(void *data) { qcc730_nan_glue_tx_status_evt(data); }
void qcc730_nan_wmi_rx_sdf_evt(void *data)   { qcc730_nan_glue_rx_sdf_evt(data); }
#endif /* CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN_USD */

/*
 * WNM Sleep — routed through qapi → wmi_cmd_send → WLAN task message queue,
 * following the same pattern as qwifi_drv_set_rate → qapi_WLAN_Set_Rate.
 */

static int qwifi_drv_wnm_sleep(const struct device *dev,
				struct wifi_wnm_sleep_params *params)
{
	if (params->action == WIFI_WNM_SLEEP_ENTER) {
		uint8_t sleeping, ap_capable;
		uint32_t interval_ms;
		uint16_t d0, d1, d2, d3, d4, d5, d6;
		uint32_t enabled;
        struct qwifi_drv_dev_data_t *dev_data = dev->data;
        struct qwifi_bss_status_t *bss_status = &dev_data->bss_status;

        if(bss_status->connected == false) {
            LOG_DBG("Not connected to an AP");
            return -ENOTCONN;
        }
		qapi_WLAN_Wnm_Fill_Status(&sleeping, &ap_capable, &interval_ms,
					  &d0, &d1, &d2, &d3, &d4, &d5, &d6,
					  &enabled);
		if (!ap_capable)
			LOG_WRN("WNM: AP did not advertise WNM-Sleep bit 17; "
				"proceeding anyway (vendor AP may support without advertising)");
		qapi_Status_t rc = qapi_WLAN_Wnm_Sleep(0, params->interval_ms);
#ifdef CONFIG_PM
		/* Allow Zephyr PM to enter S2RAM for WNM sleep (mirrors qbmps enable). */
		if (rc == QAPI_OK &&
		    pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES))
			pm_policy_state_lock_put(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES);
#endif
		return (rc == QAPI_OK) ? 0 : (rc == QAPI_WLAN_ERR_EBUSY ? -EBUSY : -EIO);
	} else {
		qapi_Status_t rc = qapi_WLAN_Wnm_Sleep(1, 0);
#ifdef CONFIG_PM
		/* Re-lock S2RAM so Zephyr PM does not re-enter suspend immediately
		 * after WNM sleep exit.  The lock is released again on the next
		 * WNM sleep enter (mirrors the put above). */
		if (rc == QAPI_OK &&
		    !pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES))
			pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES);
#endif
		return (rc == QAPI_OK) ? 0 : (rc == QAPI_WLAN_ERR_EBUSY ? -EBUSY : -EIO);
	}
}

void nt_wnm_s2ram_relock(void)
{
#ifdef CONFIG_PM
	if (!pm_policy_state_lock_is_active(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES))
		pm_policy_state_lock_get(PM_STATE_SUSPEND_TO_RAM, PM_ALL_SUBSTATES);
#endif
}

static int qwifi_drv_wnm_status(const struct device *dev,
				 struct wifi_wnm_status *status)
{
	uint16_t enter_req, enter_rsp, exit_req, exit_rsp;
	uint16_t wkup_sta, wkup_tim, wkup_idle;
	uint8_t  sleeping, ap_capable;
	uint32_t interval_ms, enabled;

	qapi_WLAN_Wnm_Fill_Status(&sleeping, &ap_capable, &interval_ms,
				   &enter_req, &enter_rsp,
				   &exit_req,  &exit_rsp,
				   &wkup_sta,  &wkup_tim, &wkup_idle,
				   &enabled);

	status->enabled           = (bool)enabled;
	status->sleeping          = sleeping;
	status->ap_capable        = ap_capable;
	status->interval_ms       = interval_ms;
	status->enter_req_sent    = enter_req;
	status->enter_rsp_rcvd    = enter_rsp;
	status->exit_req_sent     = exit_req;
	status->exit_rsp_rcvd     = exit_rsp;
	status->wakeup_sta_data   = wkup_sta;
	status->wakeup_tim        = wkup_tim;
	status->wakeup_bss_idle_timer = wkup_idle;
	return 0;
}

static int qwifi_drv_wnm_set_enable(const struct device *dev, uint32_t enable)
{
	qapi_Status_t rc = qapi_WLAN_Wnm_Set_Enable((uint8_t)enable);

	return (rc == QAPI_OK) ? 0 : (rc == QAPI_WLAN_ERR_EBUSY ? -EBUSY : -EIO);
}

static int qwifi_drv_wnm_set_bss_max_idle(const struct device *dev, uint32_t m_seconds)
{
	qapi_Status_t rc = qapi_WLAN_Wnm_Set_Bss_Max_Idle(m_seconds);

	return (rc == QAPI_OK) ? 0 : -EIO;
}

#ifdef CONFIG_WIFI_QCOM_P2P
static int qwifi_drv_p2p(const struct device *dev,
                         struct qcom_wifi_p2p_params *p)
{
    (void)dev;
    switch (p->subcmd) {
    case P2P_SUBCMD_ENABLE:
        return qcom_p2p_enable(&p->enable.cfg) ? -EIO : 0;
    case P2P_SUBCMD_DISABLE:
        return qcom_p2p_disable() ? -EIO : 0;
    case P2P_SUBCMD_APPLY_CFG:
        return qcom_p2p_apply_runtime_cfg(&p->apply_cfg.cfg);
    case P2P_SUBCMD_APPLY_DISC_INT:
        return qcom_p2p_apply_disc_int(p->apply_disc_int.min_disc_int,
                                       p->apply_disc_int.max_disc_int,
                                       p->apply_disc_int.max_disc_tu);
    case P2P_SUBCMD_FIND:
        return qcom_p2p_find_start(p->find.timeout) ? -EIO : 0;
    case P2P_SUBCMD_STOP_FIND:
        return qcom_p2p_find_stop() ? -EIO : 0;
    case P2P_SUBCMD_LISTEN:
        return qcom_p2p_listen_start(p->listen.timeout) < 0 ? -EIO : 0;
    case P2P_SUBCMD_CANCEL:
        return qcom_p2p_cancel() < 0 ? -EIO : 0;
    case P2P_SUBCMD_FLUSH:
        return qcom_p2p_flush() < 0 ? -EIO : 0;
    case P2P_SUBCMD_PEERS_DUMP:
        p->peers_dump.n = qcom_p2p_peers_dump(p->peers_dump.cb,
                                              p->peers_dump.cb_ctx);
        return p->peers_dump.n < 0 ? -EIO : 0;
    case P2P_SUBCMD_PEER_DUMP:
        return qcom_p2p_peer_dump(p->peer_dump.mac, p->peer_dump.cb,
                                  p->peer_dump.cb_ctx) < 0 ? -EIO : 0;
    case P2P_SUBCMD_CONNECT:
        return qcom_p2p_connect(p->connect.mac, p->connect.wps_method,
                                p->connect.go_intent, p->connect.persistent,
                                p->connect.auth) < 0 ? -EIO : 0;
    case P2P_SUBCMD_REJECT:
        return qcom_p2p_reject(p->reject.mac) < 0 ? -EIO : 0;
    case P2P_SUBCMD_AUTH_INVITE:
        return qcom_p2p_authorize_invite(
            p->auth_invite.clear ? NULL : p->auth_invite.mac) < 0 ? -EIO : 0;
    case P2P_SUBCMD_INVITE:
        return qcom_p2p_invite(p->invite.mac, p->invite.role, p->invite.bssid,
                               p->invite.ssid, p->invite.ssid_len,
                               p->invite.freq,
                               p->invite.persistent_group) < 0 ? -EIO : 0;
    default:
        return -EINVAL;
    }
}
#endif /* CONFIG_WIFI_QCOM_P2P */

static int qwifi_drv_dev_init(const struct device *dev)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    if (strcmp(dev->name, "qwifi_sta") == 0) {
        g_qwifi_dev_by_id[QCOM_DEV_STA_ID] = dev;
        qwifi_init();
        qapi_WLAN_Set_Callback(qwifi_drv_event_handler, (void *)dev);
#ifdef CONFIG_WIFI_QCOM_AUTO_DHCPV4
        k_work_init_delayable(&g_dhcp_start_ctx.work, dhcp_start_work_handler);
        k_work_init(&g_dhcp_stop_ctx.work, dhcp_stop_work_handler);
#endif
    }
    else if (strcmp(dev->name, "qwifi_sap") == 0) {
        g_qwifi_dev_by_id[QCOM_DEV_AP_ID] = dev;
    }
    dev_data->dev = dev;

    dev_data->e_cipher = QAPI_WLAN_CRYPT_AES_CRYPT_E;

    struct qcom_wifi_mgmt_ops qwifi_ops = {
        .set_tx_power = qwifi_drv_set_tx_power,
        .get_tx_power = qwifi_drv_get_tx_power,
        .unit_test = qwifi_drv_unit_test,
        .set_rts_cts        = qwifi_drv_set_rts_cts,
        .set_rts_rate       = qwifi_drv_set_rts_rate,
        .set_edca_param_cfg = qwifi_drv_set_edca_param_cfg,
        .set_threshold      = qwifi_drv_set_threshold,
        .set_ba_win_timing    = qwifi_drv_set_ba_win_timing,
        .set_slot_time      = qwifi_drv_set_slot_time,
        .set_phy_mode       = qwifi_drv_set_phy_mode,
        .set_aggregation    = qwifi_drv_set_aggregation,
        .set_amsdu_rx       = qwifi_drv_set_amsdu_rx,
        .set_rate           = qwifi_drv_set_rate,
        .set_sap_csa        = qwifi_drv_set_sap_csa,
        .set_sap_ecsa_enable = qwifi_drv_set_sap_ecsa_enable,

        .get_rts_cts        = qwifi_drv_get_rts_cts,
        .get_rts_rate       = qwifi_drv_get_rts_rate,
        .get_edca_param_cfg = qwifi_drv_get_edca_param_cfg,
        .get_threshold      = qwifi_drv_get_threshold,
        .get_ba_win_timing    = qwifi_drv_get_ba_win_timing,
        .get_slot_time      = qwifi_drv_get_slot_time,
        .get_phy_mode       = qwifi_drv_get_phy_mode,
        .get_power_mode     = qwifi_drv_get_power_mode,
        .get_boot_reason    = qwifi_drv_get_boot_reason,
        .get_mac_address    = qwifi_drv_get_mac_address,
        .get_concurrency_mode = qwifi_drv_get_concurrency_mode,
        .get_operation_mode = qwifi_drv_get_operation_mode,
        .get_rate           = qwifi_drv_get_rate,
        .set_bmiss_threshold      = qwifi_drv_set_bmiss_threshold,
        .get_bmiss_threshold      = qwifi_drv_get_bmiss_threshold,
        .set_op_mode = qwifi_drv_set_op_mode,
        .set_device_id = qwifi_drv_set_active_deviceid,
        .set_connect_chans = qwifi_drv_set_connect_chans,
        .get_connect_chans = qwifi_drv_get_connect_chans,
        .set_bmps_enable = qwifi_ps_drv_set_bmps_enable,
        .set_ignore_bc_mc_in_bmps = qwifi_ps_drv_ignore_bc_mc_in_bmps,
        .set_power_optimization_enable_in_bmps = qwifi_ps_drv_set_power_optimization_enable_in_bmps,
        .set_compress_qos_null_enable_in_bmps = qwifi_ps_drv_set_compress_qos_null_enable_in_bmps,
        .set_rx_filter_in_bmps = qwifi_ps_drv_set_rx_filter_in_bmps,
        .set_ba_win_size    = qwifi_drv_set_ba_win_size,
        .set_cts_to_self	= qwifi_drv_set_cts_to_self,
        .set_rsp_rate	= qwifi_drv_set_rsp_rate,
        .wnm_sleep	= qwifi_drv_wnm_sleep,
        .wnm_status	= qwifi_drv_wnm_status,
        .wnm_set_enable       = qwifi_drv_wnm_set_enable,
        .wnm_set_bss_max_idle = qwifi_drv_wnm_set_bss_max_idle,
#ifdef CONFIG_WIFI_NM_WPA_SUPPLICANT_NAN_USD
        .nan_publish        = qwifi_drv_nan_publish,
        .nan_subscribe      = qwifi_drv_nan_subscribe,
        .nan_cancel_publish = qwifi_drv_nan_cancel_publish,
        .nan_transmit       = qwifi_drv_nan_transmit,
#endif
#ifdef CONFIG_WIFI_QCOM_P2P
        .p2p                = qwifi_drv_p2p,
#endif
    };
    dev_data->qcom_wifi_cmd = qwifi_ops;

    dev_data->timeout = K_MSEC(WAIT_TIME_FOR_ALLOC_RX_BUF_MS);
    return 0;
}

/* TWT setup/teardown (2026-07-08): map Zephyr wifi_twt_params to the lib
 * WMI_TWT_SETUP_CMD / WMI_TWT_TEARDOWN_CMD and forward via qapi. lib
 * (nt_twt_setup_cmd_hdl) supports individual + unannounced only; wake_duration
 * >= 2ms, wake_interval >= wake_duration, dialog_id >= 1, twt_start_tsf = 0 =>
 * FW decides. Despite the "in ms" comment on wlan_twt_setup_cmd_t in nt_twt.h,
 * nt_twt_setup_cmd_hdl's MIN_TWT_WAKEUP_DURATION check and twt_wake_tu division
 * (nt_twt.c:770/854) confirm the field is actually raw microseconds, same unit
 * Zephyr uses — pass through unscaled (2026-07-09, confirmed via UART debug log
 * showing MIN_TWT_WAKEUP_DURATION=2000us rejecting a wrongly us->ms-scaled 65).
 * Event up-link not wired yet. */
static int qwifi_drv_set_twt(const struct device *dev, struct wifi_twt_params *params)
{
    struct qwifi_drv_dev_data_t *dev_data = dev->data;
    uint8_t deviceId = dev_data->active_device;

    if (params->operation == WIFI_TWT_SETUP) {
        WMI_TWT_SETUP_CMD cmd = {0};
        cmd.dialog_id        = params->dialog_token;
        cmd.negotiation_type = 0;                                       /* individual */
        cmd.wake_duration    = params->setup.twt_wake_interval;         /* us (SP) */
        cmd.wake_interval    = (uint32_t)params->setup.twt_interval;    /* us (SI) */
        cmd.flow_type        = 1;                                       /* unannounced */
        cmd.trigger_type     = params->setup.trigger ? 1 : 0;
        cmd.twt_start_tsf_lo = 0;
        cmd.twt_start_tsf_hi = 0;
        LOG_ERR("TWT setup dbg: wake_interval_us=%u twt_interval_us=%llu -> wake_duration=%u wake_interval=%u",
                params->setup.twt_wake_interval, params->setup.twt_interval,
                cmd.wake_duration, cmd.wake_interval);
        return qapi_WLAN_Twt_Setup(deviceId, &cmd);
    } else if (params->operation == WIFI_TWT_TEARDOWN) {
        WMI_TWT_TEARDOWN_CMD cmd = {0};
        cmd.dialog_id = params->dialog_token;
        return qapi_WLAN_Twt_Teardown(deviceId, &cmd);
    }

    return -ENOTSUP;
}

static const struct wifi_mgmt_ops qwifi_drv_mgmt = {
    .scan = qwifi_drv_scan,
    .connect = qwifi_drv_connect,
    .disconnect = qwifi_drv_disconnect,
    .iface_status = qwifi_drv_intf_status,
    .channel = qwifi_drv_channel,
    .reg_domain = qwifi_drv_reg_domain,
    .ap_enable = ap_enable,
    .ap_disable = ap_disable,
    .ap_sta_disconnect = ap_sta_disconnect,
    .ap_config_params = ap_config_params,
    .set_power_save = qwifi_power_save,
    .get_power_save_config = qwifi_get_power_save,
    .set_twt = qwifi_drv_set_twt,
#if defined(CONFIG_WIFI_QCOM_ENTERPRISE) && defined(CONFIG_WIFI_NM_WPA_SUPPLICANT_CRYPTO_ENTERPRISE)
    .enterprise_creds = supplicant_add_enterprise_creds,
#endif
#ifdef CONFIG_WIFI_QCOM_WPS
    .wps_config = qwifi_drv_wps_config,
#endif
};

static const struct net_wifi_mgmt_offload qwifi_drv_api = {
    .wifi_iface.iface_api.init = qwifi_drv_intf_init,
    .wifi_iface.send = qwifi_drv_send,
    .wifi_iface.get_config = get_config,
    .wifi_mgmt_api = &qwifi_drv_mgmt,
#if defined(CONFIG_WIFI_NM_WPA_SUPPLICANT) && defined(CONFIG_WIFI_QCOM_ENTERPRISE)
    .wifi_drv_ops = &qcom_wifi_ent_drv_ops,
#endif
};

#ifdef CONFIG_WIFI_NM
DEFINE_WIFI_NM_INSTANCE(wifi_sta, &qwifi_drv_mgmt);
#endif

NET_DEVICE_INIT_INSTANCE(qwifi_sta, "qwifi_sta", 0, qwifi_drv_dev_init, PM_DEVICE_DT_INST_GET(0), &g_wifi_dev_data, &g_wifi_dev_cfg,
                         CONFIG_WIFI_INIT_PRIORITY, &qwifi_drv_api, ETHERNET_L2, NET_L2_GET_CTX_TYPE(ETHERNET_L2),
                         NET_ETH_MTU);

static const struct wifi_mgmt_ops qwifi_ap_mgmt = {
    .ap_enable = ap_enable,
    .ap_disable = ap_disable,
    .ap_config_params = ap_config_params,
    .ap_sta_disconnect = ap_sta_disconnect,
    .iface_status = qwifi_drv_intf_status,
    .channel = qwifi_drv_channel,
    .reg_domain = qwifi_drv_reg_domain,
};

static const struct net_wifi_mgmt_offload qwifi_ap_api = {
    .wifi_iface.iface_api.init = qwifi_drv_ap_intf_init,
    .wifi_iface.send = qwifi_drv_send,
    .wifi_iface.get_config = get_config,
    .wifi_mgmt_api = &qwifi_ap_mgmt,
};

#ifdef CONFIG_WIFI_NM
DEFINE_WIFI_NM_INSTANCE(wifi_sap, &qwifi_ap_mgmt);
#endif

NET_DEVICE_INIT_INSTANCE(qwifi_uap, "qwifi_sap", 1, qwifi_drv_dev_init, NULL, &g_wifi_dev_data_sap, &g_wifi_dev_cfg_sap,
                         CONFIG_WIFI_SAP_PRIORITY, &qwifi_ap_api, ETHERNET_L2, NET_L2_GET_CTX_TYPE(ETHERNET_L2),
                         NET_ETH_MTU);
