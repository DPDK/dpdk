/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright 2025 Nebulamatrix Technology Co., Ltd.
 */

#include "nbl_resource.h"

struct nbl_xstats_name {
	char name[RTE_ETH_XSTATS_NAME_SIZE];
};

struct nbl_res_xstats_info {
	const struct nbl_xstats_name *table;
	u16 count;
};

static const struct nbl_xstats_name nbl_leonis_xstats[] = {
	{ .name = "eth_frames_tx" },
	{ .name = "eth_frames_tx_ok" },
	{ .name = "eth_frames_tx_badfcs" },
	{ .name = "eth_unicast_frames_tx_ok" },
	{ .name = "eth_multicast_frames_tx_ok" },
	{ .name = "eth_broadcast_frames_tx_ok" },
	{ .name = "eth_macctrl_frames_tx_ok" },
	{ .name = "eth_fragment_frames_tx" },
	{ .name = "eth_fragment_frames_tx_ok" },
	{ .name = "eth_pause_frames_tx" },
	{ .name = "eth_pause_macctrl_frames_tx" },
	{ .name = "eth_pfc_frames_tx" },
	{ .name = "eth_pfc_frames_tx_prio0" },
	{ .name = "eth_pfc_frames_tx_prio1" },
	{ .name = "eth_pfc_frames_tx_prio2" },
	{ .name = "eth_pfc_frames_tx_prio3" },
	{ .name = "eth_pfc_frames_tx_prio4" },
	{ .name = "eth_pfc_frames_tx_prio5" },
	{ .name = "eth_pfc_frames_tx_prio6" },
	{ .name = "eth_pfc_frames_tx_prio7" },
	{ .name = "eth_verify_frames_tx" },
	{ .name = "eth_respond_frames_tx" },
	{ .name = "eth_frames_tx_64B" },
	{ .name = "eth_frames_tx_65_to_127B" },
	{ .name = "eth_frames_tx_128_to_255B" },
	{ .name = "eth_frames_tx_256_to_511B" },
	{ .name = "eth_frames_tx_512_to_1023B" },
	{ .name = "eth_frames_tx_1024_to_1535B" },
	{ .name = "eth_frames_tx_1536_to_2047B" },
	{ .name = "eth_frames_tx_2048_to_MAXB" },
	{ .name = "eth_undersize_frames_tx_goodfcs" },
	{ .name = "eth_oversize_frames_tx_goodfcs" },
	{ .name = "eth_undersize_frames_tx_badfcs" },
	{ .name = "eth_oversize_frames_tx_badfcs" },
	{ .name = "eth_octets_tx" },
	{ .name = "eth_octets_tx_ok" },
	{ .name = "eth_octets_tx_badfcs" },
	{ .name = "eth_frames_rx" },
	{ .name = "eth_frames_rx_ok" },
	{ .name = "eth_frames_rx_badfcs" },
	{ .name = "eth_undersize_frames_rx_goodfcs" },
	{ .name = "eth_undersize_frames_rx_badfcs" },
	{ .name = "eth_oversize_frames_rx_goodfcs" },
	{ .name = "eth_oversize_frames_rx_badfcs" },
	{ .name = "eth_frames_rx_misc_error" },
	{ .name = "eth_frames_rx_misc_dropped" },
	{ .name = "eth_unicast_frames_rx_ok" },
	{ .name = "eth_multicast_frames_rx_ok" },
	{ .name = "eth_broadcast_frames_rx_ok" },
	{ .name = "eth_pause_frames_rx" },
	{ .name = "eth_pfc_frames_rx" },
	{ .name = "eth_pfc_frames_rx_prio0" },
	{ .name = "eth_pfc_frames_rx_prio1" },
	{ .name = "eth_pfc_frames_rx_prio2" },
	{ .name = "eth_pfc_frames_rx_prio3" },
	{ .name = "eth_pfc_frames_rx_prio4" },
	{ .name = "eth_pfc_frames_rx_prio5" },
	{ .name = "eth_pfc_frames_rx_prio6" },
	{ .name = "eth_pfc_frames_rx_prio7" },
	{ .name = "eth_macctrl_frames_rx" },
	{ .name = "eth_verify_frames_rx_ok" },
	{ .name = "eth_respond_frames_rx_ok" },
	{ .name = "eth_fragment_frames_rx_ok" },
	{ .name = "eth_fragment_rx_smdc_nocontext" },
	{ .name = "eth_fragment_rx_smds_seq_error" },
	{ .name = "eth_fragment_rx_smdc_seq_error" },
	{ .name = "eth_fragment_rx_frag_cnt_error" },
	{ .name = "eth_frames_assembled_ok" },
	{ .name = "eth_frames_assembled_error" },
	{ .name = "eth_frames_rx_64B" },
	{ .name = "eth_frames_rx_65_to_127B" },
	{ .name = "eth_frames_rx_128_to_255B" },
	{ .name = "eth_frames_rx_256_to_511B" },
	{ .name = "eth_frames_rx_512_to_1023B" },
	{ .name = "eth_frames_rx_1024_to_1535B" },
	{ .name = "eth_frames_rx_1536_to_2047B" },
	{ .name = "eth_frames_rx_2048_to_MAXB" },
	{ .name = "eth_octets_rx" },
	{ .name = "eth_octets_rx_ok" },
	{ .name = "eth_octets_rx_badfcs" },
	{ .name = "eth_octets_rx_dropped" },
};

static const struct nbl_xstats_name nbl_draco_xstats[] = {
	{ .name = "eth_frames_tx" },
	{ .name = "eth_frames_tx_ok" },
	{ .name = "eth_unicast_frames_tx" },
	{ .name = "eth_multicast_frames_tx" },
	{ .name = "eth_multicast_frames_tx_ok" },
	{ .name = "eth_broadcast_frames_tx" },
	{ .name = "eth_broadcast_frames_tx_ok" },
	{ .name = "eth_underflow_error_frames_tx" },
	{ .name = "eth_pause_frames_tx" },
	{ .name = "eth_vlan_frames_tx" },
	{ .name = "eth_frames_tx_64B" },
	{ .name = "eth_frames_tx_65_to_127B" },
	{ .name = "eth_frames_tx_128_to_255B" },
	{ .name = "eth_frames_tx_256_to_511B" },
	{ .name = "eth_frames_tx_512_to_1023B" },
	{ .name = "eth_frames_tx_1024_to_MAXB" },
	{ .name = "eth_octets_tx" },
	{ .name = "eth_frames_rx" },
	{ .name = "eth_undersize_frames_rx_good" },
	{ .name = "eth_oversize_frames_rx_good" },
	{ .name = "eth_unicast_frames_rx_ok" },
	{ .name = "eth_multicast_frames_rx_ok" },
	{ .name = "eth_broadcast_frames_rx_ok" },
	{ .name = "eth_crc_error_frames_rx" },
	{ .name = "eth_runt_error_frames_rx" },
	{ .name = "eth_jabber_error_frames_rx" },
	{ .name = "eth_length_error_frames_rx" },
	{ .name = "eth_out_of_range_type_frames_rx" },
	{ .name = "eth_pause_frames_rx" },
	{ .name = "eth_vlan_frames_rx" },
	{ .name = "eth_watchdog_error_frames_rx" },
	{ .name = "eth_frames_rx_64B" },
	{ .name = "eth_frames_rx_65_to_127B" },
	{ .name = "eth_frames_rx_128_to_255B" },
	{ .name = "eth_frames_rx_256_to_511B" },
	{ .name = "eth_frames_rx_512_to_1023B" },
	{ .name = "eth_frames_rx_1024_to_MAXB" },
	{ .name = "eth_octets_rx" },
	{ .name = "eth_octets_rx_ok" },
};

static const struct nbl_res_xstats_info nbl_res_xstats[NBL_PRODUCT_MAX] = {
	[NBL_LEONIS_TYPE] = {
		.table = nbl_leonis_xstats,
		.count = ARRAY_SIZE(nbl_leonis_xstats),
	},
	[NBL_DRACO_TYPE] = {
		.table = nbl_draco_xstats,
		.count = ARRAY_SIZE(nbl_draco_xstats),
	},
};

static int nbl_get_xstats_cnt(void *priv, u16 *xstats_cnt)
{
	const struct nbl_resource_mgt *res_mgt = priv;

	*xstats_cnt = res_mgt->xstats->count;
	return 0;
}

static int nbl_get_xstats_names(void *priv, struct rte_eth_xstat_name *xstats_names,
			       u16 need_xstats_cnt, u16 *xstats_cnt)
{
	const struct nbl_resource_mgt *res_mgt = priv;
	u16 count = *xstats_cnt;
	u16 i;

	if (need_xstats_cnt > res_mgt->xstats->count)
		return -EINVAL;

	for (i = 0; i < need_xstats_cnt; i++, count++)
		strlcpy(xstats_names[count].name, res_mgt->xstats->table[i].name,
			sizeof(xstats_names[count].name));
	*xstats_cnt = count;
	return 0;
}

static struct nbl_resource_ops nbl_res_ops = {
	.get_hw_xstats_cnt = nbl_get_xstats_cnt,
	.get_hw_xstats_names = nbl_get_xstats_names,
};

static int nbl_res_start(struct nbl_resource_mgt *res_mgt)
{
	const struct nbl_hw_ops *hw_ops = NBL_RES_MGT_TO_HW_OPS(res_mgt);
	struct nbl_common_info *common = NBL_RES_MGT_TO_COMMON(res_mgt);
	u16 mgt_pf;
	int ret;

	if (hw_ops->capture_bdf) {
		ret = hw_ops->capture_bdf(NBL_RES_MGT_TO_HW_PRIV(res_mgt), &mgt_pf);
		if (ret)
			return ret;
		common->mgt_pf = mgt_pf;
	}

	return nbl_txrx_mgt_start(res_mgt);
}

int nbl_res_init(void *p, struct rte_eth_dev *eth_dev)
{
	struct nbl_adapter *adapter = p;
	struct nbl_resource_mgt *res_mgt;
	struct nbl_resource_ops_tbl *res_ops_tbl;
	struct nbl_resource_ops *res_ops;
	int ret;

	res_mgt = rte_zmalloc("nbl_res_mgt", sizeof(*res_mgt), 0);
	if (!res_mgt)
		return -ENOMEM;

	res_mgt->eth_dev = eth_dev;
	res_mgt->common = NBL_ADAPTER_TO_COMMON(adapter);
	res_mgt->chan_ops_tbl = NBL_ADAPTER_TO_CHAN_OPS_TBL(adapter);
	res_mgt->hw_ops_tbl = NBL_ADAPTER_TO_HW_OPS_TBL(adapter);
	res_mgt->xstats = &nbl_res_xstats[adapter->caps.product_type];

	ret = nbl_res_start(res_mgt);
	if (ret)
		goto free_res_mgt;

	res_ops_tbl = calloc(1, sizeof(*res_ops_tbl));
	if (!res_ops_tbl) {
		ret = -ENOMEM;
		goto stop_txrx;
	}

	res_ops = NBL_RES_OPS_TBL_TO_OPS(res_ops_tbl);
	*res_ops = nbl_res_ops;
	ret = nbl_txrx_setup_ops(res_ops);
	if (ret)
		goto free_res_ops_tbl;

	NBL_RES_OPS_TBL_TO_PRIV(res_ops_tbl) = res_mgt;
	NBL_ADAPTER_TO_RES_MGT(adapter) = res_mgt;
	NBL_ADAPTER_TO_RES_OPS_TBL(adapter) = res_ops_tbl;
	return 0;

free_res_ops_tbl:
	free(res_ops_tbl);
stop_txrx:
	nbl_txrx_mgt_stop(res_mgt);
free_res_mgt:
	rte_free(res_mgt);
	return ret;
}

void nbl_res_remove(void *p)
{
	struct nbl_adapter *adapter = p;
	struct nbl_resource_mgt *res_mgt = NBL_ADAPTER_TO_RES_MGT(adapter);

	free(NBL_ADAPTER_TO_RES_OPS_TBL(adapter));
	NBL_ADAPTER_TO_RES_OPS_TBL(adapter) = NULL;
	nbl_txrx_mgt_stop(res_mgt);
	rte_free(res_mgt);
	NBL_ADAPTER_TO_RES_MGT(adapter) = NULL;
}
