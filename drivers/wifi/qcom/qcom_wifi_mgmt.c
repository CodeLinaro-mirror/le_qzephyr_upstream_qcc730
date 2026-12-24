/**
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/shell/shell.h>
#include "inc/qcom_wifi_mgmt.h"

const struct qcom_wifi_mgmt_ops *const get_qcom_wifi_api(struct net_if *iface);

static int wifi_set_tx_power(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *qcom_wifi_mgmt_api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_tx_power_params *txpower = data;

	if (qcom_wifi_mgmt_api == NULL || qcom_wifi_mgmt_api->set_tx_power == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*txpower)) {
		return -EINVAL;
	}

	return qcom_wifi_mgmt_api->set_tx_power(dev, txpower);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_TX_POWER, wifi_set_tx_power);

static int wifi_get_tx_power(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *qcom_wifi_mgmt_api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_tx_power_params *txpower = data;

	if (qcom_wifi_mgmt_api == NULL || qcom_wifi_mgmt_api->get_tx_power == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*txpower)) {
		return -EINVAL;
	}

	return qcom_wifi_mgmt_api->get_tx_power(dev, txpower);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_TX_POWER, wifi_get_tx_power);

static int wifi_unit_test(uint64_t mgmt_request, struct net_if *iface,
			  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *qcom_wifi_mgmt_api = get_qcom_wifi_api(iface);
	struct qcom_wifi_unit_test_params *params = data;

	if (qcom_wifi_mgmt_api == NULL || qcom_wifi_mgmt_api->unit_test == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return qcom_wifi_mgmt_api->unit_test(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_UNIT_TEST, wifi_unit_test);

static int wifi_set_rts_cts(uint64_t mgmt_request, struct net_if *iface,
			    void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_rts_cts_params *params = data;

	if (api == NULL || api->set_rts_cts == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_rts_cts(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_RTS_CTS, wifi_set_rts_cts);

static int wifi_set_rts_rate(uint64_t mgmt_request, struct net_if *iface,
			     void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_rts_rate_params *params = data;

	if (api == NULL || api->set_rts_rate == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_rts_rate(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_RTS_RATE, wifi_set_rts_rate);

static int wifi_set_edca_param_cfg(uint64_t mgmt_request, struct net_if *iface,
				   void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_edca_param_cfg_params *params = data;

	if (api == NULL || api->set_edca_param_cfg == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_edca_param_cfg(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_EDCA_PARAM_CFG, wifi_set_edca_param_cfg);

static int wifi_set_threshold(uint64_t mgmt_request, struct net_if *iface,
			      void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_threshold_params *params = data;

	if (api == NULL || api->set_threshold == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_threshold(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_THRESHOLD, wifi_set_threshold);

static int wifi_set_ba_win_timing(uint64_t mgmt_request, struct net_if *iface,
				void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_ba_win_timing_params *params = data;

	if (api == NULL || api->set_ba_win_timing == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_ba_win_timing(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_BA_WIN_TIMING, wifi_set_ba_win_timing);

static int wifi_set_slot_time(uint64_t mgmt_request, struct net_if *iface,
			      void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_slot_time_params *params = data;

	if (api == NULL || api->set_slot_time == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_slot_time(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_SLOT_TIME, wifi_set_slot_time);

static int wifi_set_aggregation(uint64_t mgmt_request, struct net_if *iface,
				void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_aggregation_params *params = data;

	if (api == NULL || api->set_aggregation == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_aggregation(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_AGGREGATION, wifi_set_aggregation);

static int wifi_set_amsdu_rx(uint64_t mgmt_request, struct net_if *iface,
			     void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_amsdu_rx_params *params = data;

	if (api == NULL || api->set_amsdu_rx == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_amsdu_rx(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_AMSDU_RX, wifi_set_amsdu_rx);

static int wifi_get_rts_cts(uint64_t mgmt_request, struct net_if *iface,
			    void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_rts_cts_params *params = data;

	if (api == NULL || api->get_rts_cts == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_rts_cts(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_RTS_CTS, wifi_get_rts_cts);

static int wifi_get_rts_rate(uint64_t mgmt_request, struct net_if *iface,
			     void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_rts_rate_params *params = data;

	if (api == NULL || api->get_rts_rate == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_rts_rate(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_RTS_RATE, wifi_get_rts_rate);

static int wifi_get_edca_param_cfg(uint64_t mgmt_request, struct net_if *iface,
				   void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_edca_param_cfg_params *params = data;

	if (api == NULL || api->get_edca_param_cfg == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_edca_param_cfg(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_EDCA_PARAM_CFG, wifi_get_edca_param_cfg);

static int wifi_get_threshold(uint64_t mgmt_request, struct net_if *iface,
			      void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_threshold_params *params = data;

	if (api == NULL || api->get_threshold == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_threshold(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_THRESHOLD, wifi_get_threshold);

static int wifi_get_ba_win_timing(uint64_t mgmt_request, struct net_if *iface,
				void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_ba_win_timing_params *params = data;

	if (api == NULL || api->get_ba_win_timing == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_ba_win_timing(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_BA_WIN_TIMING, wifi_get_ba_win_timing);

static int wifi_get_slot_time(uint64_t mgmt_request, struct net_if *iface,
			      void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_slot_time_params *params = data;

	if (api == NULL || api->get_slot_time == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_slot_time(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_SLOT_TIME, wifi_get_slot_time);

static int wifi_set_bmiss_threshold(uint64_t mgmt_request, struct net_if *iface,
				    void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_bmiss_threshold_params *params = data;

	if (api == NULL || api->set_bmiss_threshold == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_bmiss_threshold(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_BMISS_THRESHOLD, wifi_set_bmiss_threshold);

static int wifi_get_bmiss_threshold(uint64_t mgmt_request, struct net_if *iface,
				    void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_bmiss_threshold_params *params = data;

	if (api == NULL || api->get_bmiss_threshold == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_bmiss_threshold(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_BMISS_THRESHOLD, wifi_get_bmiss_threshold);

static int wifi_set_phy_mode(uint64_t mgmt_request, struct net_if *iface,
			     void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_phy_mode_params *params = data;

	if (api == NULL || api->set_phy_mode == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_phy_mode(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_PHY_MODE, wifi_set_phy_mode);

static int wifi_set_connect_chans(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_connect_chans_params *params = data;

	if (api == NULL || api->set_connect_chans == NULL) {
		return -ENOTSUP;
	}
	if (!data || len != sizeof(*params) || params->num_chans > QCOM_WIFI_CONNECT_CHANS_MAX) {
		return -EINVAL;
	}

	return api->set_connect_chans(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_CONNECT_CHANS, wifi_set_connect_chans);

static int wifi_get_connect_chans(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_connect_chans_params *params = data;

	if (api == NULL || api->get_connect_chans == NULL) {
		return -ENOTSUP;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_connect_chans(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_CONNECT_CHANS, wifi_get_connect_chans);

static int wifi_get_phy_mode(uint64_t mgmt_request, struct net_if *iface,
			     void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_phy_mode_params *params = data;

	if (api == NULL || api->get_phy_mode == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_phy_mode(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_PHY_MODE, wifi_get_phy_mode);

static int wifi_get_boot_reason(uint64_t mgmt_request, struct net_if *iface,
			       void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_boot_reason_params *params = data;

	if (api == NULL || api->get_boot_reason == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_boot_reason(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_BOOT_REASON, wifi_get_boot_reason);

static int wifi_get_power_mode(uint64_t mgmt_request, struct net_if *iface,
			       void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_power_mode_params *params = data;

	if (api == NULL || api->get_power_mode == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_power_mode(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_POWER_MODE, wifi_get_power_mode);

static int wifi_get_mac_address(uint64_t mgmt_request, struct net_if *iface,
				void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_mac_address_params *params = data;

	if (api == NULL || api->get_mac_address == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_mac_address(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_MAC_ADDRESS, wifi_get_mac_address);

static int wifi_get_concurrency_mode(uint64_t mgmt_request, struct net_if *iface,
				     void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_concurrency_mode_params *params = data;

	if (api == NULL || api->get_concurrency_mode == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_concurrency_mode(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_CONCURRENCY_MODE, wifi_get_concurrency_mode);

static int wifi_get_operation_mode(uint64_t mgmt_request, struct net_if *iface,
				   void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_get_operation_mode_params *params = data;

	if (api == NULL || api->get_operation_mode == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_operation_mode(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_OPERATION_MODE, wifi_get_operation_mode);

static int wifi_set_rate(uint64_t mgmt_request, struct net_if *iface,
			 void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_rate_params *params = data;

	if (api == NULL || api->set_rate == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_rate(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_RATE, wifi_set_rate);

static int wifi_get_rate(uint64_t mgmt_request, struct net_if *iface,
			 void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_rate_params *params = data;

	if (api == NULL || api->get_rate == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->get_rate(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_GET_RATE, wifi_get_rate);

static int wifi_set_sap_csa(uint64_t mgmt_request, struct net_if *iface,
			 void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_csa_params *params = data;

	if (api == NULL || api->set_sap_csa == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_sap_csa(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_SAP_CSA, wifi_set_sap_csa);

static int wifi_set_sap_ecsa_enable(uint64_t mgmt_request, struct net_if *iface,
				    void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_sap_ecsa_enable_params *params = data;

	if (api == NULL || api->set_sap_ecsa_enable == NULL) {
		return -ENOTSUP;
	}
	/* No admin-up check: the setting is only accepted while SAP is not started */
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_sap_ecsa_enable(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_SAP_ECSA_ENABLE, wifi_set_sap_ecsa_enable);
static int wifi_set_operation_mode(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *qcom_wifi_mgmt_api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_op_mode_params *op_params = data;

	if (qcom_wifi_mgmt_api == NULL || qcom_wifi_mgmt_api->set_op_mode == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*op_params)) {
		return -EINVAL;
	}

	return qcom_wifi_mgmt_api->set_op_mode(dev, op_params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_OPERATION_MODE, wifi_set_operation_mode);

static int wifi_set_device_id(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *qcom_wifi_mgmt_api = get_qcom_wifi_api(iface);
	uint16_t *device_id = data;

	if (qcom_wifi_mgmt_api == NULL || qcom_wifi_mgmt_api->set_device_id == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*device_id)) {
		return -EINVAL;
	}

	return qcom_wifi_mgmt_api->set_device_id(dev, device_id);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_DEVICE_ID, wifi_set_device_id);

static int wifi_pm_bmps_enable(uint64_t mgmt_request, struct net_if *iface,
				 void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *qcom_wifi_mgmt_api = get_qcom_wifi_api(iface);
	struct qcom_wifi_pm_bmps_params *params = data;

	if (qcom_wifi_mgmt_api == NULL || qcom_wifi_mgmt_api->set_bmps_enable == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return qcom_wifi_mgmt_api->set_bmps_enable(dev, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_PM_QCOM_SET_BMPS_ENABLE, wifi_pm_bmps_enable);

static int wifi_pm_ignore_bc_mc_in_bmps(uint64_t mgmt_request, struct net_if *iface,
				 void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *qcom_wifi_mgmt_api = get_qcom_wifi_api(iface);
	struct qcom_wifi_pm_ignore_bc_mc_params *params = data;

	if (qcom_wifi_mgmt_api == NULL || qcom_wifi_mgmt_api->set_ignore_bc_mc_in_bmps == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return qcom_wifi_mgmt_api->set_ignore_bc_mc_in_bmps(dev, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_PM_QCOM_IGNORE_BC_MC_IN_BMPS, wifi_pm_ignore_bc_mc_in_bmps);

static int wifi_pm_set_power_optimization_enable_in_bmps(uint64_t mgmt_request, struct net_if *iface,
				 void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *qcom_wifi_mgmt_api = get_qcom_wifi_api(iface);
	struct qcom_wifi_pm_power_optimization_params *params = data;

	if (qcom_wifi_mgmt_api == NULL || qcom_wifi_mgmt_api->set_power_optimization_enable_in_bmps == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return qcom_wifi_mgmt_api->set_power_optimization_enable_in_bmps(dev, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_PM_QCOM_SET_POWER_OPTIMIZATION_ENABLE_IN_BMPS, wifi_pm_set_power_optimization_enable_in_bmps);

static int wifi_pm_set_compress_qos_null_enable_in_bmps(uint64_t mgmt_request, struct net_if *iface,
				 void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *qcom_wifi_mgmt_api = get_qcom_wifi_api(iface);
	struct qcom_wifi_pm_compress_qos_null_params *params = data;

	if (qcom_wifi_mgmt_api == NULL || qcom_wifi_mgmt_api->set_compress_qos_null_enable_in_bmps == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return qcom_wifi_mgmt_api->set_compress_qos_null_enable_in_bmps(dev, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_PM_QCOM_SET_COMPRESS_QOS_NULL_ENABLE_IN_BMPS, wifi_pm_set_compress_qos_null_enable_in_bmps);

static int wifi_pm_set_rx_filter_in_bmps(uint64_t mgmt_request, struct net_if *iface,
				 void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *qcom_wifi_mgmt_api = get_qcom_wifi_api(iface);
	struct qcom_wifi_pm_rx_filter_params *params = data;

	if (qcom_wifi_mgmt_api == NULL || qcom_wifi_mgmt_api->set_rx_filter_in_bmps == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return qcom_wifi_mgmt_api->set_rx_filter_in_bmps(dev, params);
}

NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_PM_QCOM_SET_RX_FILTER_IN_BMPS, wifi_pm_set_rx_filter_in_bmps);

static int wifi_set_ba_win_size(uint64_t mgmt_request, struct net_if *iface,
				  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *qcom_wifi_mgmt_api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_ba_win_size_params *ba_win_size = data;

	if (qcom_wifi_mgmt_api == NULL || qcom_wifi_mgmt_api->set_ba_win_size == NULL) {
		return -ENOTSUP;
	}

	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}

	if (!data || len != sizeof(*ba_win_size)) {
		return -EINVAL;
	}

	return qcom_wifi_mgmt_api->set_ba_win_size(dev, ba_win_size);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_BA_WIN_SIZE, wifi_set_ba_win_size);

static int wifi_set_cts_to_self(uint64_t mgmt_request, struct net_if *iface,
			    void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_cts_to_self_params *params = data;

	if (api == NULL || api->set_cts_to_self == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_cts_to_self(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_CTS_TO_SELF, wifi_set_cts_to_self);

static int wifi_set_rsp_rate(uint64_t mgmt_request, struct net_if *iface,
			    void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_set_rsp_rate_params *params = data;

	if (api == NULL || api->set_rsp_rate == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->set_rsp_rate(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_SET_RSP_RATE, wifi_set_rsp_rate);

static int wifi_wnm_sleep(uint64_t mgmt_request, struct net_if *iface,
			  void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct wifi_wnm_sleep_params *params = data;

	if (api == NULL || api->wnm_sleep == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->wnm_sleep(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_WNM_SLEEP, wifi_wnm_sleep);

static int wifi_wnm_status(uint64_t mgmt_request, struct net_if *iface,
			   void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct wifi_wnm_status *status = data;

	if (api == NULL || api->wnm_status == NULL) {
		return -ENOTSUP;
	}
	if (!data || len != sizeof(*status)) {
		return -EINVAL;
	}

	return api->wnm_status(dev, status);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_WNM_STATUS, wifi_wnm_status);

static int wifi_wnm_set_enable(uint64_t mgmt_request, struct net_if *iface,
			       void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);

	if (api == NULL || api->wnm_set_enable == NULL) {
		return -ENOTSUP;
	}
	if (!data || len != sizeof(uint32_t)) {
		return -EINVAL;
	}
	return api->wnm_set_enable(dev, *(uint32_t *)data);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_WNM_SET_ENABLE, wifi_wnm_set_enable);

static int wifi_wnm_set_bss_max_idle(uint64_t mgmt_request, struct net_if *iface,
				     void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);

	if (api == NULL || api->wnm_set_bss_max_idle == NULL) {
		return -ENOTSUP;
	}
	if (!data || len != sizeof(uint32_t)) {
		return -EINVAL;
	}
	return api->wnm_set_bss_max_idle(dev, *(uint32_t *)data);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_WNM_SET_BSS_MAX_IDLE, wifi_wnm_set_bss_max_idle);

#ifdef CONFIG_WIFI_QCOM_P2P
static int wifi_p2p(uint64_t mgmt_request, struct net_if *iface,
		    void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);

	if (api == NULL || api->p2p == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(struct qcom_wifi_p2p_params)) {
		return -EINVAL;
	}
	return api->p2p(dev, data);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_P2P, wifi_p2p);
#endif /* CONFIG_WIFI_QCOM_P2P */

/* -- NAN USD management handlers -------------------------------------------- */

static int wifi_nan_publish(uint64_t mgmt_request, struct net_if *iface,
			    void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_nan_publish_params *params = data;

	if (api == NULL || api->nan_publish == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->nan_publish(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_NAN_PUBLISH, wifi_nan_publish);

static int wifi_nan_subscribe(uint64_t mgmt_request, struct net_if *iface,
			      void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_nan_subscribe_params *params = data;

	if (api == NULL || api->nan_subscribe == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->nan_subscribe(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_NAN_SUBSCRIBE, wifi_nan_subscribe);

static int wifi_nan_cancel_publish(uint64_t mgmt_request, struct net_if *iface,
				   void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_nan_cancel_publish_params *params = data;

	if (api == NULL || api->nan_cancel_publish == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->nan_cancel_publish(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_NAN_CANCEL_PUBLISH, wifi_nan_cancel_publish);

static int wifi_nan_transmit(uint64_t mgmt_request, struct net_if *iface,
			     void *data, size_t len)
{
	const struct device *dev = net_if_get_device(iface);
	const struct qcom_wifi_mgmt_ops *api = get_qcom_wifi_api(iface);
	struct qcom_wifi_nan_transmit_params *params = data;

	if (api == NULL || api->nan_transmit == NULL) {
		return -ENOTSUP;
	}
	if (!net_if_is_admin_up(iface)) {
		return -ENETDOWN;
	}
	if (!data || len != sizeof(*params)) {
		return -EINVAL;
	}

	return api->nan_transmit(dev, params);
}
NET_MGMT_REGISTER_REQUEST_HANDLER(NET_REQUEST_WIFI_QCOM_NAN_TRANSMIT, wifi_nan_transmit);
