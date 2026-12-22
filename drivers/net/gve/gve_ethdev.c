/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(C) 2022-2023 Intel Corporation
 * Copyright(C) 2023 Google LLC
 */

#include "gve_ethdev.h"
#include "base/gve_adminq.h"
#include "base/gve_register.h"
#include "base/gve_osdep.h"
#include "gve_version.h"
#include "rte_ether.h"
#include "gve_rss.h"
#include <ethdev_driver.h>
#include <rte_cycles.h>
#include <time.h>

static void gve_start_dev_status_polling(struct rte_eth_dev *dev);
static void gve_stop_dev_status_polling(struct rte_eth_dev *dev);

static void
gve_write_version(uint8_t *driver_version_register)
{
	const char *c = gve_version_string();
	while (*c) {
		writeb(*c, driver_version_register);
		c++;
	}
	writeb('\n', driver_version_register);
}

static const struct rte_memzone *
gve_alloc_using_mz(const char *name, uint32_t num_pages)
{
	const struct rte_memzone *mz;
	mz = rte_memzone_reserve_aligned(name, num_pages * PAGE_SIZE,
					 rte_socket_id(),
					 RTE_MEMZONE_IOVA_CONTIG, PAGE_SIZE);
	if (mz == NULL)
		PMD_DRV_LOG(ERR, "Failed to alloc memzone %s.", name);
	return mz;
}

static void
gve_free_rxq(struct gve_priv *priv, struct gve_rx_queue *rxq)
{
	if (gve_is_gqi(priv))
		gve_rx_queue_release_internal(rxq);
	else
		gve_rx_queue_release_internal_dqo(rxq);
}

static void
gve_free_txq(struct gve_priv *priv, struct gve_tx_queue *txq)
{
	if (gve_is_gqi(priv))
		gve_tx_queue_release_internal(txq);
	else
		gve_tx_queue_release_internal_dqo(txq);
}

void
gve_add_zombie_rx_queue(struct gve_priv *priv, struct gve_rx_queue *rxq)
{
	uint16_t queue_id;

	if (!rxq)
		return;

	queue_id = rxq->queue_id;
	if (queue_id >= priv->max_nb_rxq)
		return;

	if (priv->zombie_rx_queues[queue_id])
		gve_free_rxq(priv, priv->zombie_rx_queues[queue_id]);

	/*
	 * The reset that retired this queue dropped its page list registration.
	 * Mark it unregistered so teardown skips unregister_page_list() and
	 * frees the QPL directly.
	 */
	if (rxq->qpl != NULL)
		rxq->qpl->registered = false;

	priv->zombie_rx_queues[queue_id] = rxq;

	rxq->zombie_retire_time =
		rte_get_timer_cycles() + (rte_get_timer_hz() * ZOMBIE_QUEUE_TTL_S);
}

void
gve_add_zombie_tx_queue(struct gve_priv *priv, struct gve_tx_queue *txq)
{
	uint16_t queue_id;

	if (!txq)
		return;

	queue_id = txq->queue_id;
	if (queue_id >= priv->max_nb_txq)
		return;

	if (priv->zombie_tx_queues[queue_id])
		gve_free_txq(priv, priv->zombie_tx_queues[queue_id]);

	/*
	 * The reset that retired this queue dropped its page list registration.
	 * Mark it unregistered so teardown skips unregister_page_list() and
	 * frees the QPL directly.
	 */
	if (txq->qpl != NULL)
		txq->qpl->registered = false;

	priv->zombie_tx_queues[queue_id] = txq;

	txq->zombie_retire_time =
		rte_get_timer_cycles() + (rte_get_timer_hz() * ZOMBIE_QUEUE_TTL_S);
}

void
gve_clean_zombie_queues(struct gve_priv *priv, bool force)
{
	uint64_t now = rte_get_timer_cycles();
	struct gve_rx_queue *rxq;
	struct gve_tx_queue *txq;
	int i;

	if (!priv || !priv->zombie_rx_queues || !priv->zombie_tx_queues)
		return;

	for (i = 0; i < priv->max_nb_rxq; i++) {
		rxq = priv->zombie_rx_queues[i];
		if (rxq && (rxq->zombie_retire_time <= now || force)) {
			gve_free_rxq(priv, rxq);
			priv->zombie_rx_queues[i] = NULL;
		}
	}

	for (i = 0; i < priv->max_nb_txq; i++) {
		txq = priv->zombie_tx_queues[i];
		if (txq && (txq->zombie_retire_time <= now || force)) {
			gve_free_txq(priv, txq);
			priv->zombie_tx_queues[i] = NULL;
		}
	}
}

static int
gve_alloc_using_malloc(void **bufs, uint32_t num_entries)
{
	uint32_t i;

	for (i = 0; i < num_entries; i++) {
		bufs[i] = rte_malloc_socket(NULL, PAGE_SIZE, PAGE_SIZE, rte_socket_id());
		if (bufs[i] == NULL) {
			PMD_DRV_LOG(ERR, "Failed to malloc");
			goto free_bufs;
		}
	}
	return 0;

free_bufs:
	while (i > 0)
		rte_free(bufs[--i]);

	return -ENOMEM;
}

static struct gve_queue_page_list *
gve_alloc_queue_page_list(const char *name, uint32_t num_pages, bool is_rx)
{
	struct gve_queue_page_list *qpl;
	const struct rte_memzone *mz;
	uint32_t i;

	qpl = rte_zmalloc("qpl struct",	sizeof(struct gve_queue_page_list), 0);
	if (!qpl)
		return NULL;

	qpl->page_buses = rte_zmalloc("qpl page buses",
		num_pages * sizeof(dma_addr_t), 0);
	if (qpl->page_buses == NULL) {
		PMD_DRV_LOG(ERR, "Failed to alloc qpl page buses");
		goto free_qpl_struct;
	}

	if (is_rx) {
		/* RX QPL need not be IOVA contiguous.
		 * Allocate 4K size buffers using malloc
		 */
		qpl->qpl_bufs = rte_zmalloc("qpl bufs",
			num_pages * sizeof(void *), 0);
		if (qpl->qpl_bufs == NULL) {
			PMD_DRV_LOG(ERR, "Failed to alloc qpl bufs");
			goto free_qpl_page_buses;
		}

		if (gve_alloc_using_malloc(qpl->qpl_bufs, num_pages))
			goto free_qpl_page_bufs;

		/* Populate the IOVA addresses */
		for (i = 0; i < num_pages; i++)
			qpl->page_buses[i] =
				rte_malloc_virt2iova(qpl->qpl_bufs[i]);
	} else {
		/* TX QPL needs to be IOVA contiguous
		 * Allocate QPL using memzone
		 */
		mz = gve_alloc_using_mz(name, num_pages);
		if (!mz)
			goto free_qpl_page_buses;

		qpl->mz = mz;

		/* Populate the IOVA addresses */
		for (i = 0; i < num_pages; i++)
			qpl->page_buses[i] = mz->iova + i * PAGE_SIZE;
	}

	qpl->num_entries = num_pages;
	return qpl;

free_qpl_page_bufs:
	rte_free(qpl->qpl_bufs);
free_qpl_page_buses:
	rte_free(qpl->page_buses);
free_qpl_struct:
	rte_free(qpl);
	return NULL;
}

static void
gve_free_queue_page_list(struct gve_queue_page_list *qpl)
{
	if (qpl->mz) {
		rte_memzone_free(qpl->mz);
		qpl->mz = NULL;
	} else if (qpl->qpl_bufs) {
		uint32_t i;

		for (i = 0; i < qpl->num_entries; i++)
			rte_free(qpl->qpl_bufs[i]);
	}

	if (qpl->qpl_bufs) {
		rte_free(qpl->qpl_bufs);
		qpl->qpl_bufs = NULL;
	}

	if (qpl->page_buses) {
		rte_free(qpl->page_buses);
		qpl->page_buses = NULL;
	}
	rte_free(qpl);
}

struct gve_queue_page_list *
gve_setup_queue_page_list(struct gve_priv *priv, uint16_t queue_id, bool is_rx,
	uint32_t num_pages)
{
	const char *queue_type_string = is_rx ? "rx" : "tx";
	struct gve_process_private *process_priv;
	char qpl_name[RTE_MEMZONE_NAMESIZE];
	struct gve_queue_page_list *qpl;
	int err;

	process_priv = rte_eth_devices[priv->port_id].process_private;

	/* Allocate a new QPL. */
	snprintf(qpl_name, sizeof(qpl_name), "gve_p%u_%s_qpl%u_g%u",
		 priv->port_id, queue_type_string, queue_id,
		 priv->reset_generation & 0x1);
	qpl = gve_alloc_queue_page_list(qpl_name, num_pages, is_rx);
	if (!qpl) {
		PMD_DRV_LOG(ERR,
			    "Failed to alloc %s qpl for queue %hu.",
			    queue_type_string, queue_id);
		return NULL;
	}

	/* Assign the QPL an ID. */
	qpl->id = queue_id;
	if (is_rx)
		qpl->id += priv->max_nb_txq;

	/* Validate page registration limit and register QPLs. */
	if (priv->num_registered_pages + qpl->num_entries >
	    priv->max_registered_pages) {
		PMD_DRV_LOG(ERR, "Pages %" PRIu64 " > max registered pages %" PRIu64,
			    priv->num_registered_pages + qpl->num_entries,
			    priv->max_registered_pages);
		goto cleanup_qpl;
	}
	err = process_priv->ctrl_ops->register_page_list(priv, qpl);
	if (err) {
		PMD_DRV_LOG(ERR,
			    "Failed to register %s qpl for queue %hu.",
			    queue_type_string, queue_id);
		goto cleanup_qpl;
	}
	priv->num_registered_pages += qpl->num_entries;
	qpl->registered = true;
	return qpl;

cleanup_qpl:
	gve_free_queue_page_list(qpl);
	return NULL;
}

int
gve_teardown_queue_page_list(struct gve_priv *priv,
	struct gve_queue_page_list *qpl)
{
	struct gve_process_private *process_priv;
	int err;

	if (qpl->registered && gve_get_admin_queue_ok(priv)) {
		process_priv = rte_eth_devices[priv->port_id].process_private;
		err = process_priv->ctrl_ops->unregister_page_list(priv, qpl->id);
		if (err) {
			/* The device may still be using these pages. */
			PMD_DRV_LOG(CRIT, "Unable to unregister qpl %d!", qpl->id);
			return err;
		}
		if (priv->num_registered_pages >= qpl->num_entries)
			priv->num_registered_pages -= qpl->num_entries;
	}
	gve_free_queue_page_list(qpl);
	return 0;
}

static int
gve_rss_update_cache(struct gve_priv *priv)
{
	struct gve_process_private *process_priv;

	process_priv = rte_eth_devices[priv->port_id].process_private;

	if (priv->rss_cache_dirty) {
		int err;

		if (process_priv->ctrl_ops->query_rss == NULL) {
			PMD_DRV_LOG(ERR,
				    "No RSS query functionality present in ops table");
			return -ENOENT;
		}

		err = process_priv->ctrl_ops->query_rss(priv);
		if (err) {
			PMD_DRV_LOG(ERR, "Failed to query device for RSS info.");
			return err;
		}
	}

	return 0;
}

static int
gve_dev_configure(struct rte_eth_dev *dev)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *priv = dev->data->dev_private;
	int err;

	if (dev->data->dev_conf.rxmode.mq_mode & RTE_ETH_MQ_RX_RSS_FLAG) {
		dev->data->dev_conf.rxmode.offloads |= RTE_ETH_RX_OFFLOAD_RSS_HASH;
		priv->rss_config.alg = GVE_RSS_HASH_TOEPLITZ;
	}

	dev->data->scattered_rx =
		!!(dev->data->dev_conf.rxmode.offloads & RTE_ETH_RX_OFFLOAD_SCATTER);

	if (dev->data->dev_conf.rxmode.offloads & RTE_ETH_RX_OFFLOAD_TIMESTAMP) {
		err = rte_mbuf_dyn_rx_timestamp_register(&priv->mbuf_timestamp_offset,
							 &priv->mbuf_timestamp_mask);
		if (err < 0) {
			PMD_DRV_LOG(ERR, "Failed to register dynamic timestamp field");
			return err;
		}
	}

	/* Reset RSS RETA in case number of queues changed; skip if the RSS
	 * cache cannot be refreshed from the device.
	 */
	if (priv->rss_config.indir) {
		err = gve_rss_update_cache(priv);
		if (err == 0) {
			struct gve_rss_config update_reta_config;

			err = gve_init_rss_config_from_priv(priv, &update_reta_config);
			if (err != 0)
				return err;

			gve_generate_rss_reta(dev, &update_reta_config);

			err = process_priv->ctrl_ops->configure_rss(priv, &update_reta_config);
			if (err)
				PMD_DRV_LOG(ERR,
					"Could not reconfigure RSS redirection table.");

			gve_free_rss_config(&update_reta_config);
			return err;
		}
	}

	return 0;
}

static int
gve_link_update(struct rte_eth_dev *dev, __rte_unused int wait_to_complete)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *priv = dev->data->dev_private;
	struct rte_eth_link link;
	int err;

	memset(&link, 0, sizeof(link));
	link.link_duplex = RTE_ETH_LINK_FULL_DUPLEX;
	link.link_autoneg = RTE_ETH_LINK_AUTONEG;

	if (!dev->data->dev_started) {
		link.link_status = RTE_ETH_LINK_DOWN;
		link.link_speed = RTE_ETH_SPEED_NUM_NONE;
	} else {
		link.link_status = RTE_ETH_LINK_UP;
		PMD_DRV_LOG(DEBUG, "Get link status from hw");
		err = process_priv->ctrl_ops->report_link_speed(priv);
		if (err) {
			PMD_DRV_LOG(ERR, "Failed to get link speed.");
			priv->link_speed = RTE_ETH_SPEED_NUM_UNKNOWN;
		}
		link.link_speed = priv->link_speed;
	}

	return rte_eth_linkstatus_set(dev, &link);
}

static int
gve_alloc_stats_report(struct gve_priv *priv,
		uint16_t nb_tx_queues, uint16_t nb_rx_queues)
{
	char z_name[RTE_MEMZONE_NAMESIZE];
	int tx_stats_cnt;
	int rx_stats_cnt;

	tx_stats_cnt = (GVE_TX_STATS_REPORT_NUM + NIC_TX_STATS_REPORT_NUM) *
		nb_tx_queues;
	rx_stats_cnt = (GVE_RX_STATS_REPORT_NUM + NIC_RX_STATS_REPORT_NUM) *
		nb_rx_queues;
	priv->stats_report_len = sizeof(struct gve_stats_report) +
		sizeof(struct stats) * (tx_stats_cnt + rx_stats_cnt);

	snprintf(z_name, sizeof(z_name), "gve_stats_report_%s",
			priv->pci_dev->device.name);
	priv->stats_report_mem = rte_memzone_reserve_aligned(z_name,
			priv->stats_report_len,
			rte_socket_id(),
			RTE_MEMZONE_IOVA_CONTIG, PAGE_SIZE);

	if (!priv->stats_report_mem)
		return -ENOMEM;

	memset(priv->stats_report_mem->addr, 0, priv->stats_report_mem->len);

	/* offset by skipping stats written by gve. */
	priv->stats_start_idx = (GVE_TX_STATS_REPORT_NUM * nb_tx_queues) +
		(GVE_RX_STATS_REPORT_NUM * nb_rx_queues);
	priv->stats_end_idx = priv->stats_start_idx +
		(NIC_TX_STATS_REPORT_NUM * nb_tx_queues) +
		(NIC_RX_STATS_REPORT_NUM * nb_rx_queues) - 1;

	return 0;
}

static void
gve_free_stats_report(struct rte_eth_dev *dev)
{
	struct gve_priv *priv = dev->data->dev_private;
	rte_memzone_free(priv->stats_report_mem);
	priv->stats_report_mem = NULL;
}

/* Read Rx NIC stats from shared region */
static void
gve_get_imissed_from_nic(struct rte_eth_dev *dev)
{
	struct gve_stats_report *stats_report;
	struct gve_rx_queue *rxq;
	struct gve_priv *priv;
	struct stats stat;
	int queue_id;
	int stat_id;
	int i;

	priv = dev->data->dev_private;
	if (!priv->stats_report_mem)
		return;
	stats_report = (struct gve_stats_report *)
		priv->stats_report_mem->addr;
	for (i = priv->stats_start_idx; i <= priv->stats_end_idx; i++) {
		stat = stats_report->stats[i];
		queue_id = cpu_to_be32(stat.queue_id);
		rxq = dev->data->rx_queues[queue_id];
		if (rxq == NULL)
			continue;
		stat_id = cpu_to_be32(stat.stat_name);
		/* Update imissed. */
		if (stat_id == RX_NO_BUFFERS_POSTED)
			rxq->stats.imissed = cpu_to_be64(stat.value);
	}
}

static int
gve_start_queues(struct rte_eth_dev *dev)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *priv = dev->data->dev_private;
	uint16_t num_queues;
	uint16_t i;
	int ret;

	num_queues = dev->data->nb_tx_queues;
	priv->txqs = (struct gve_tx_queue **)dev->data->tx_queues;
	ret = process_priv->ctrl_ops->create_tx_queues(priv, num_queues);
	if (ret != 0) {
		PMD_DRV_LOG(ERR, "Failed to create %u tx queues.", num_queues);
		return ret;
	}
	for (i = 0; i < num_queues; i++) {
		if (gve_is_gqi(priv))
			ret = gve_tx_queue_start(dev, i);
		else
			ret = gve_tx_queue_start_dqo(dev, i);
		if (ret != 0) {
			PMD_DRV_LOG(ERR, "Fail to start Tx queue %d", i);
			goto err_tx;
		}
	}

	num_queues = dev->data->nb_rx_queues;
	priv->rxqs = (struct gve_rx_queue **)dev->data->rx_queues;
	ret = process_priv->ctrl_ops->create_rx_queues(priv, num_queues);
	if (ret != 0) {
		PMD_DRV_LOG(ERR, "Failed to create %u rx queues.", num_queues);
		goto err_tx;
	}
	for (i = 0; i < num_queues; i++) {
		if (gve_is_gqi(priv))
			ret = gve_rx_queue_start(dev, i);
		else
			ret = gve_rx_queue_start_dqo(dev, i);
		if (ret != 0) {
			PMD_DRV_LOG(ERR, "Fail to start Rx queue %d", i);
			goto err_rx;
		}
	}

	gve_set_device_rings_ok(priv);

	return 0;

err_rx:
	if (gve_is_gqi(priv))
		gve_stop_rx_queues(dev);
	else
		gve_stop_rx_queues_dqo(dev);
err_tx:
	if (gve_is_gqi(priv))
		gve_stop_tx_queues(dev);
	else
		gve_stop_tx_queues_dqo(dev);

	gve_clear_device_rings_ok(priv);
	return ret;
}

/* A frame larger than one Rx buffer is chained into a multi-segment
 * mbuf, which requires Rx scatter to be enabled. No Rx offload is
 * per-queue here, so check the port offloads.
 */
static int
gve_rx_check_scatter(struct rte_eth_dev *dev, uint16_t mtu)
{
	struct gve_priv *priv = dev->data->dev_private;
	uint16_t i;

	if (dev->data->dev_conf.rxmode.offloads & RTE_ETH_RX_OFFLOAD_SCATTER)
		return 0;

	for (i = 0; i < dev->data->nb_rx_queues; i++) {
		struct gve_rx_queue *rxq = dev->data->rx_queues[i];
		bool needs_scatter;

		if (rxq == NULL)
			continue;

		needs_scatter = gve_is_gqi(priv) ?
			gve_rx_gqi_needs_scatter(mtu, rxq->rx_buf_len) :
			gve_rx_dqo_needs_scatter(mtu, rxq->rx_buf_len);
		if (needs_scatter) {
			PMD_DRV_LOG(ERR,
				    "MTU %u needs Rx scatter with %u byte Rx buffers",
				    mtu, rxq->rx_buf_len);
			return -EINVAL;
		}
	}

	return 0;
}

static int
gve_dev_start_locked(struct rte_eth_dev *dev)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *priv = dev->data->dev_private;
	uint16_t i;
	int ret;

	/* rte_eth_dev_configure() sets the MTU and the Rx offloads without
	 * calling mtu_set, and keeps Rx queues already set up, so check them
	 * again and give the device the MTU the check was made against.
	 */
	ret = gve_rx_check_scatter(dev, dev->data->mtu);
	if (ret != 0)
		return ret;

	ret = process_priv->ctrl_ops->set_mtu(priv, dev->data->mtu);
	if (ret != 0) {
		PMD_DRV_LOG(ERR, "Failed to set MTU %u: %d", dev->data->mtu, ret);
		return ret;
	}

	/* The device chains frames up to its own MTU, not the one it was
	 * given; the Rx path drops them unless scatter is on.
	 */
	for (i = 0; i < dev->data->nb_rx_queues; i++) {
		struct gve_rx_queue *rxq = dev->data->rx_queues[i];

		if (rxq != NULL)
			rxq->scatter = !!(dev->data->dev_conf.rxmode.offloads &
					  RTE_ETH_RX_OFFLOAD_SCATTER);
	}

	ret = gve_start_queues(dev);
	if (ret != 0) {
		PMD_DRV_LOG(ERR, "Failed to start queues");
		return ret;
	}

	dev->data->dev_started = 1;
	gve_link_update(dev, 0);

	/* No stats available yet for Dqo. */
	if (gve_is_gqi(priv)) {
		/* The region is kept across a proactive recovery. */
		if (priv->stats_report_mem == NULL) {
			ret = gve_alloc_stats_report(priv,
					dev->data->nb_tx_queues,
					dev->data->nb_rx_queues);
			if (ret != 0) {
				PMD_DRV_LOG(ERR,
					"Failed to allocate region for stats reporting.");
				return ret;
			}
		}
		ret = process_priv->ctrl_ops->setup_stats_report(priv,
				priv->stats_report_len,
				priv->stats_report_mem->iova,
				GVE_STATS_REPORT_TIMER_PERIOD);
		if (ret != 0) {
			PMD_DRV_LOG(ERR, "setup_stats_report command failed.");
			return ret;
		}
	}

	return 0;
}

static int
gve_dev_start(struct rte_eth_dev *dev)
{
	struct gve_priv *priv = dev->data->dev_private;
	int ret;

	if (rte_eal_process_type() != RTE_PROC_PRIMARY) {
		PMD_DRV_LOG(WARNING, "Cannot start device in secondary.");
		return -EPERM;
	}

	pthread_mutex_lock(&priv->reset_lock);
	ret = gve_dev_start_locked(dev);
	pthread_mutex_unlock(&priv->reset_lock);

	if (ret == 0)
		gve_start_dev_status_polling(dev);

	return ret;
}

static void
gve_read_nic_clock(void *arg)
{
	struct gve_process_private *process_priv;
	struct gve_priv *priv = arg;
	uint32_t fails;
	uint64_t ts;
	int err;

	if (!priv || !priv->nic_ts_report_mz)
		return;

	process_priv = rte_eth_devices[priv->port_id].process_private;

	pthread_mutex_lock(&priv->nic_ts_lock);
	memset(priv->nic_ts_report, 0, sizeof(struct gve_nic_ts_report));

	err = process_priv->ctrl_ops->report_nic_timestamp(priv, priv->nic_ts_report_mz->iova);
	if (err == 0) {
		ts = be64_to_cpu(priv->nic_ts_report->nic_timestamp);
		pthread_mutex_unlock(&priv->nic_ts_lock);
		rte_atomic_store_explicit(&priv->last_read_nic_timestamp, ts,
					  rte_memory_order_relaxed);
		PMD_DRV_LOG(DEBUG, "Fetched NIC Timestamp: %" PRIu64, ts);
		rte_atomic_store_explicit(&priv->nic_ts_read_fails, 0,
					  rte_memory_order_relaxed);
		rte_atomic_store_explicit(&priv->nic_ts_stale, 0,
					  rte_memory_order_release);
	} else {
		pthread_mutex_unlock(&priv->nic_ts_lock);
		PMD_DRV_LOG(ERR, "Failed to read NIC clock, AQ err: %d", err);
		fails = rte_atomic_fetch_add_explicit(&priv->nic_ts_read_fails, 1,
						      rte_memory_order_relaxed) + 1;
		if (fails >= GVE_NIC_CLOCK_READ_MAX_FAILS) {
			if (!rte_atomic_load_explicit(&priv->nic_ts_stale,
						      rte_memory_order_relaxed))
				PMD_DRV_LOG(ERR,
					"NIC timestamping marked as stale after %u consecutive failures",
					GVE_NIC_CLOCK_READ_MAX_FAILS);
			rte_atomic_store_explicit(&priv->nic_ts_stale, 1,
						  rte_memory_order_release);
		}
	}
}

static uint32_t
gve_nic_ts_thread(void *arg)
{
	struct gve_priv *priv = arg;
	unsigned int sleep_cnt;

	while (!rte_atomic_load_explicit(&priv->nic_ts_thread_should_stop,
					 rte_memory_order_relaxed)) {
		gve_read_nic_clock(priv);
		for (sleep_cnt = 0; sleep_cnt < GVE_NIC_CLOCK_READ_PERIOD_MS / 10; sleep_cnt++) {
			if (rte_atomic_load_explicit(&priv->nic_ts_thread_should_stop,
						     rte_memory_order_relaxed))
				break;
			rte_delay_us_sleep(10000);
		}
	}
	return 0;
}

static int
gve_alloc_nic_ts_report(struct gve_priv *priv)
{
	char z_name[RTE_MEMZONE_NAMESIZE];

	snprintf(z_name, sizeof(z_name), "gve_%s_nic_ts_report",
		 priv->pci_dev->device.name);
	priv->nic_ts_report_mz = rte_memzone_reserve_aligned(z_name,
			sizeof(struct gve_nic_ts_report), rte_socket_id(),
			RTE_MEMZONE_IOVA_CONTIG, PAGE_SIZE);

	if (!priv->nic_ts_report_mz) {
		PMD_DRV_LOG(ERR, "Failed to allocate memzone for NIC TS report");
		return -ENOMEM;
	}
	priv->nic_ts_report = priv->nic_ts_report_mz->addr;
	rte_atomic_store_explicit(&priv->nic_ts_read_fails, 0, rte_memory_order_relaxed);
	return 0;
}

static void
gve_free_nic_ts_report(struct gve_priv *priv)
{
	if (priv->nic_ts_report_mz) {
		rte_memzone_free(priv->nic_ts_report_mz);
		priv->nic_ts_report_mz = NULL;
		priv->nic_ts_report = NULL;
	}
}

static int
gve_dev_stop(struct rte_eth_dev *dev)
{
	struct gve_priv *priv = dev->data->dev_private;

	if (rte_eal_process_type() != RTE_PROC_PRIMARY) {
		PMD_DRV_LOG(WARNING, "Cannot stop device in secondary.");
		return -EPERM;
	}

	/*
	 * Block until the polling thread has exited before tearing down any
	 * device resources. Do so before trying to acquire the reset lock
	 * because the polling thread could be invoking a reset which will
	 * itself try to acquire the lock.
	 */
	gve_stop_dev_status_polling(dev);

	pthread_mutex_lock(&priv->reset_lock);

	/*
	 * A recovery that overlapped this stop restored the burst functions
	 * after the ethdev layer had replaced them with dummy ones.
	 */
	rte_eth_fp_ops[dev->data->port_id].rx_pkt_burst = rte_eth_pkt_burst_dummy;
	rte_eth_fp_ops[dev->data->port_id].tx_pkt_burst = rte_eth_pkt_burst_dummy;
	rte_eth_fp_ops[dev->data->port_id].tx_pkt_prepare = rte_eth_tx_pkt_prepare_dummy;

	dev->data->dev_started = 0;
	dev->data->dev_link.link_status = RTE_ETH_LINK_DOWN;

	gve_clear_device_rings_ok(priv);
	if (gve_is_gqi(priv)) {
		gve_stop_tx_queues(dev);
		gve_stop_rx_queues(dev);
	} else {
		gve_stop_tx_queues_dqo(dev);
		gve_stop_rx_queues_dqo(dev);
	}

	if (gve_is_gqi(dev->data->dev_private))
		gve_free_stats_report(dev);

	/*
	 * Nothing frees the queues retired by a recovery while the port is
	 * stopped. The datapath is quiesced by now, so free them here rather
	 * than hold on to their mbufs and memory.
	 */
	gve_clean_zombie_queues(priv, true);

	pthread_mutex_unlock(&priv->reset_lock);

	return 0;
}

static void
gve_free_queues(struct rte_eth_dev *dev)
{
	struct gve_priv *priv = dev->data->dev_private;
	uint16_t i;

	for (i = 0; i < dev->data->nb_tx_queues; i++) {
		gve_free_txq(priv, dev->data->tx_queues[i]);
		dev->data->tx_queues[i] = NULL;
	}

	for (i = 0; i < dev->data->nb_rx_queues; i++) {
		gve_free_rxq(priv, dev->data->rx_queues[i]);
		dev->data->rx_queues[i] = NULL;
	}
}

static void
gve_free_counter_array(struct gve_priv *priv)
{
	if (priv->cnt_array_mz) {
		rte_memzone_free(priv->cnt_array_mz);
		priv->cnt_array_mz = NULL;
		priv->cnt_array = NULL;
	}
}

static void
gve_free_irq_db(struct gve_priv *priv)
{
	if (priv->irq_dbs_mz) {
		rte_memzone_free(priv->irq_dbs_mz);
		priv->irq_dbs_mz = NULL;
		priv->irq_dbs = NULL;
	}
}

static void
gve_free_ptype_lut_dqo(struct gve_priv *priv)
{
	if (!gve_is_gqi(priv)) {
		rte_free(priv->ptype_lut_dqo);
		priv->ptype_lut_dqo = NULL;
	}
}

static int
gve_setup_flow_subsystem(struct gve_priv *priv)
{
	int err;

	priv->flow_rule_bmp_size =
			rte_bitmap_get_memory_footprint(priv->max_flow_rules);
	priv->avail_flow_rule_bmp_mem = rte_zmalloc("gve_flow_rule_bmp",
			priv->flow_rule_bmp_size, 0);
	if (!priv->avail_flow_rule_bmp_mem) {
		PMD_DRV_LOG(ERR, "Failed to alloc bitmap for flow rules.");
		return -ENOMEM;
	}

	err = gve_flow_init_bmp(priv);
	if (err) {
		PMD_DRV_LOG(ERR, "Failed to initialize flow rule bitmap.");
		goto free_flow_rule_bmp;
	}

	TAILQ_INIT(&priv->active_flows);
	gve_set_flow_subsystem_ok(priv);

	return 0;

free_flow_rule_bmp:
	gve_flow_free_bmp(priv);
	return err;
}

static void
gve_teardown_flow_subsystem(struct gve_priv *priv)
{
	pthread_mutex_lock(&priv->flow_rule_lock);

	gve_clear_flow_subsystem_ok(priv);
	gve_flow_free_bmp(priv);
	gve_free_flow_rules(priv);

	pthread_mutex_unlock(&priv->flow_rule_lock);
}

static void
gve_free_device_resources(struct gve_priv *priv)
{
	gve_free_nic_ts_report(priv);
	gve_free_ptype_lut_dqo(priv);
	gve_free_counter_array(priv);
	gve_free_irq_db(priv);
	gve_free_rss_config(&priv->rss_config);
}

static void
gve_deconfigure_device_resources(struct gve_priv *priv)
{
	struct gve_process_private *process_priv;
	int err;

	if (!gve_get_device_resources_ok(priv))
		return;

	if (priv->nic_ts_report_mz) {
		rte_atomic_store_explicit(&priv->nic_ts_thread_should_stop, 1,
					  rte_memory_order_relaxed);
		rte_thread_join(priv->nic_ts_thread_id, NULL);
	}

	process_priv = rte_eth_devices[priv->port_id].process_private;
	if (process_priv->ctrl_ops->free_db_resources &&
	    gve_get_admin_queue_ok(priv)) {
		err = process_priv->ctrl_ops->free_db_resources(priv);
		if (err)
			PMD_DRV_LOG(ERR,
				    "Could not deconfigure device resources: err=%d",
				    err);
	}
	gve_clear_device_resources_ok(priv);
}

static int
gve_dev_close(struct rte_eth_dev *dev)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *priv = dev->data->dev_private;
	int err = 0;

	if (rte_eal_process_type() != RTE_PROC_PRIMARY) {
		free(dev->process_private);
		dev->process_private = NULL;
		return 0;
	}

	/*
	 * Ensure the polling thread is stopped even if dev_started was cleared
	 * by a failed proactive reset recovery.
	 */
	gve_stop_dev_status_polling(dev);

	if (dev->data->dev_started) {
		err = gve_dev_stop(dev);
		if (err != 0)
			PMD_DRV_LOG(ERR, "Failed to stop dev.");
	}

	/* Left behind when a proactive recovery fails. */
	if (priv->stats_report_mem != NULL)
		gve_free_stats_report(dev);

	if (gve_get_flow_subsystem_ok(priv))
		gve_teardown_flow_subsystem(priv);

	gve_free_queues(dev);
	gve_clean_zombie_queues(priv, true);
	free(priv->zombie_rx_queues);
	free(priv->zombie_tx_queues);
	priv->zombie_rx_queues = NULL;
	priv->zombie_tx_queues = NULL;

	gve_deconfigure_device_resources(priv);
	process_priv->ctrl_ops->free_ctrl_plane(priv);
	gve_free_device_resources(priv);

	pthread_cond_destroy(&process_priv->dev_status_cond);
	pthread_mutex_destroy(&process_priv->dev_status_lock);
	pthread_mutex_destroy(&priv->flow_rule_lock);
	pthread_mutex_destroy(&priv->nic_ts_lock);
	pthread_mutex_destroy(&priv->reset_lock);
	pthread_mutex_destroy(&priv->adminq_lock);

	free(priv->rxq_configs);
	priv->rxq_configs = NULL;
	free(priv->txq_configs);
	priv->txq_configs = NULL;

	dev->data->mac_addrs = NULL;

	free(dev->process_private);
	dev->process_private = NULL;

	return err;
}

static int
gve_verify_driver_compatibility(struct gve_priv *priv)
{
	const struct rte_memzone *driver_info_mem;
	struct gve_driver_info *driver_info;
	int err;

	driver_info_mem = rte_memzone_reserve_aligned("verify_driver_compatibility",
			sizeof(struct gve_driver_info),
			rte_socket_id(),
			RTE_MEMZONE_IOVA_CONTIG, PAGE_SIZE);

	if (driver_info_mem == NULL) {
		PMD_DRV_LOG(ERR,
		    "Could not alloc memzone for driver compatibility");
		return -ENOMEM;
	}
	driver_info = (struct gve_driver_info *)driver_info_mem->addr;

	*driver_info = (struct gve_driver_info) {
		.os_type = 5, /* DPDK */
		.driver_major = GVE_VERSION_MAJOR,
		.driver_minor = GVE_VERSION_MINOR,
		.driver_sub = GVE_VERSION_SUB,
		.os_version_major = cpu_to_be32(DPDK_VERSION_MAJOR),
		.os_version_minor = cpu_to_be32(DPDK_VERSION_MINOR),
		.os_version_sub = cpu_to_be32(DPDK_VERSION_SUB),
		.driver_capability_flags = {
			cpu_to_be64(GVE_DRIVER_CAPABILITY_FLAGS1),
			cpu_to_be64(GVE_DRIVER_CAPABILITY_FLAGS2),
			cpu_to_be64(GVE_DRIVER_CAPABILITY_FLAGS3),
			cpu_to_be64(GVE_DRIVER_CAPABILITY_FLAGS4),
		},
	};

	populate_driver_version_strings((char *)driver_info->os_version_str1,
			(char *)driver_info->os_version_str2);

	err = gve_adminq_verify_driver_compatibility(priv,
		sizeof(struct gve_driver_info),
		(dma_addr_t)driver_info_mem->iova);
	/* It's ok if the device doesn't support this */
	if (err == -EOPNOTSUPP)
		err = 0;

	rte_memzone_free(driver_info_mem);
	return err;
}

static int
gve_dev_info_get(struct rte_eth_dev *dev, struct rte_eth_dev_info *dev_info)
{
	struct gve_priv *priv = dev->data->dev_private;

	dev_info->device = dev->device;
	dev_info->max_mac_addrs = 1;
	dev_info->max_rx_queues = priv->max_nb_rxq;
	dev_info->max_tx_queues = priv->max_nb_txq;
	if (gve_is_gqi(priv)) {
		dev_info->min_rx_bufsize = GVE_RX_MIN_BUF_SIZE_GQI;
		dev_info->max_rx_bufsize = GVE_RX_MAX_BUF_SIZE_GQI;
	} else {
		dev_info->min_rx_bufsize = GVE_RX_MIN_BUF_SIZE_DQO;
		dev_info->max_rx_bufsize = GVE_RX_MAX_BUF_SIZE_DQO;
	}

	dev_info->max_rx_pktlen = priv->max_mtu + RTE_ETHER_HDR_LEN;
	dev_info->max_mtu = priv->max_mtu;
	dev_info->min_mtu = RTE_ETHER_MIN_MTU;

	dev_info->rx_offload_capa =
		RTE_ETH_RX_OFFLOAD_RSS_HASH |
		RTE_ETH_RX_OFFLOAD_SCATTER;
	if (priv->clk_read_type != GVE_DEV_CLK_UNSUPPORTED &&
	    priv->nic_ts_report_mz != NULL)
		dev_info->rx_offload_capa |= RTE_ETH_RX_OFFLOAD_TIMESTAMP;
	dev_info->tx_offload_capa =
		RTE_ETH_TX_OFFLOAD_MULTI_SEGS	|
		RTE_ETH_TX_OFFLOAD_UDP_CKSUM	|
		RTE_ETH_TX_OFFLOAD_TCP_CKSUM	|
		RTE_ETH_TX_OFFLOAD_SCTP_CKSUM	|
		RTE_ETH_TX_OFFLOAD_TCP_TSO;

	if (!gve_is_gqi(priv)) {
		dev_info->tx_offload_capa |= RTE_ETH_TX_OFFLOAD_IPV4_CKSUM;
		dev_info->rx_offload_capa |=
				RTE_ETH_RX_OFFLOAD_IPV4_CKSUM   |
				RTE_ETH_RX_OFFLOAD_UDP_CKSUM	|
				RTE_ETH_RX_OFFLOAD_TCP_CKSUM;
	}

	dev_info->default_rxconf = (struct rte_eth_rxconf) {
		.rx_free_thresh = GVE_DEFAULT_RX_FREE_THRESH,
		.rx_drop_en = 0,
		.offloads = 0,
	};

	dev_info->default_txconf = (struct rte_eth_txconf) {
		.tx_free_thresh = GVE_DEFAULT_TX_FREE_THRESH,
		.tx_rs_thresh = GVE_DEFAULT_TX_RS_THRESH,
		.offloads = 0,
	};

	dev_info->default_rxportconf.ring_size = priv->default_rx_desc_cnt;
	dev_info->rx_desc_lim = (struct rte_eth_desc_lim) {
		.nb_max = priv->max_rx_desc_cnt,
		.nb_min = priv->min_rx_desc_cnt,
		.nb_align = 1,
	};

	dev_info->default_txportconf.ring_size = priv->default_tx_desc_cnt;
	dev_info->tx_desc_lim = (struct rte_eth_desc_lim) {
		.nb_max = priv->max_tx_desc_cnt,
		.nb_min = priv->min_tx_desc_cnt,
		.nb_align = 1,
		.nb_mtu_seg_max = GVE_TX_MAX_DATA_DESCS - 1,
	};

	dev_info->flow_type_rss_offloads = GVE_RTE_RSS_OFFLOAD_ALL;
	dev_info->hash_key_size = GVE_RSS_HASH_KEY_SIZE;
	dev_info->reta_size = GVE_RSS_INDIR_SIZE;
	dev_info->err_handle_mode = RTE_ETH_ERROR_HANDLE_MODE_PROACTIVE;

	return 0;
}

static int
gve_dev_stats_get(struct rte_eth_dev *dev, struct rte_eth_stats *stats,
		  struct eth_queue_stats *qstats __rte_unused)
{
	uint16_t i;
	if (gve_is_gqi(dev->data->dev_private))
		gve_get_imissed_from_nic(dev);

	for (i = 0; i < dev->data->nb_tx_queues; i++) {
		struct gve_tx_queue *txq = dev->data->tx_queues[i];
		if (txq == NULL)
			continue;

		stats->opackets += txq->stats.packets;
		stats->obytes += txq->stats.bytes;
		stats->oerrors += txq->stats.errors;
	}

	for (i = 0; i < dev->data->nb_rx_queues; i++) {
		struct gve_rx_queue *rxq = dev->data->rx_queues[i];
		if (rxq == NULL)
			continue;

		stats->ipackets += rxq->stats.packets;
		stats->ibytes += rxq->stats.bytes;
		stats->ierrors += rxq->stats.errors;
		stats->rx_nombuf += rxq->stats.no_mbufs;
		stats->imissed += rxq->stats.imissed;
	}

	return 0;
}

static int
gve_dev_stats_reset(struct rte_eth_dev *dev)
{
	uint16_t i;

	for (i = 0; i < dev->data->nb_tx_queues; i++) {
		struct gve_tx_queue *txq = dev->data->tx_queues[i];
		if (txq == NULL)
			continue;

		memset(&txq->stats, 0, sizeof(txq->stats));
	}

	for (i = 0; i < dev->data->nb_rx_queues; i++) {
		struct gve_rx_queue *rxq = dev->data->rx_queues[i];
		if (rxq == NULL)
			continue;

		memset(&rxq->stats, 0, sizeof(rxq->stats));
	}

	return 0;
}

static int
gve_dev_mtu_set(struct rte_eth_dev *dev, uint16_t mtu)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *priv = dev->data->dev_private;
	int err;

	if (mtu < RTE_ETHER_MIN_MTU || mtu > priv->max_mtu) {
		PMD_DRV_LOG(ERR, "MIN MTU is %u, MAX MTU is %u",
			    RTE_ETHER_MIN_MTU, priv->max_mtu);
		return -EINVAL;
	}

	/* mtu setting is forbidden if port is start */
	if (dev->data->dev_started) {
		PMD_DRV_LOG(ERR, "Port must be stopped before configuration");
		return -EBUSY;
	}

	err = gve_rx_check_scatter(dev, mtu);
	if (err != 0)
		return err;

	err = process_priv->ctrl_ops->set_mtu(priv, mtu);
	if (err) {
		PMD_DRV_LOG(ERR, "Failed to set mtu as %u err = %d", mtu, err);
		return err;
	}

	return 0;
}

#define TX_QUEUE_STATS_OFFSET(x) offsetof(struct gve_tx_stats, x)
#define RX_QUEUE_STATS_OFFSET(x) offsetof(struct gve_rx_stats, x)

static const struct gve_xstats_name_offset tx_xstats_name_offset[] = {
	{ "packets", TX_QUEUE_STATS_OFFSET(packets) },
	{ "bytes",   TX_QUEUE_STATS_OFFSET(bytes) },
	{ "errors",  TX_QUEUE_STATS_OFFSET(errors) },
	{ "too_many_descs", TX_QUEUE_STATS_OFFSET(too_many_descs) },
	{ "invalid_mbufs", TX_QUEUE_STATS_OFFSET(invalid_mbufs) },
	{ "invalid_pkts", TX_QUEUE_STATS_OFFSET(invalid_pkts) },
};

static const struct gve_xstats_name_offset rx_xstats_name_offset[] = {
	{ "packets",                RX_QUEUE_STATS_OFFSET(packets) },
	{ "bytes",                  RX_QUEUE_STATS_OFFSET(bytes) },
	{ "errors",                 RX_QUEUE_STATS_OFFSET(errors) },
	{ "mbuf_alloc_errors",      RX_QUEUE_STATS_OFFSET(no_mbufs) },
	{ "mbuf_alloc_errors_bulk", RX_QUEUE_STATS_OFFSET(no_mbufs_bulk) },
	{ "imissed",                RX_QUEUE_STATS_OFFSET(imissed) },
};

static int
gve_xstats_count(struct rte_eth_dev *dev)
{
	uint16_t i, count = 0;

	for (i = 0; i < dev->data->nb_tx_queues; i++) {
		if (dev->data->tx_queues[i])
			count += RTE_DIM(tx_xstats_name_offset);
	}

	for (i = 0; i < dev->data->nb_rx_queues; i++) {
		if (dev->data->rx_queues[i])
			count += RTE_DIM(rx_xstats_name_offset);
	}

	return count;
}

static int
gve_xstats_get(struct rte_eth_dev *dev,
			struct rte_eth_xstat *xstats,
			unsigned int size)
{
	uint16_t i, j, count = gve_xstats_count(dev);
	const char *stats;

	if (gve_is_gqi(dev->data->dev_private))
		gve_get_imissed_from_nic(dev);

	if (xstats == NULL || size < count)
		return count;

	count = 0;

	for (i = 0; i < dev->data->nb_tx_queues; i++) {
		const struct gve_tx_queue *txq = dev->data->tx_queues[i];
		if (txq == NULL)
			continue;

		stats = (const char *)&txq->stats;
		for (j = 0; j < RTE_DIM(tx_xstats_name_offset); j++, count++) {
			xstats[count].id = count;
			xstats[count].value = *(const uint64_t *)
				(stats + tx_xstats_name_offset[j].offset);
		}
	}

	for (i = 0; i < dev->data->nb_rx_queues; i++) {
		const struct gve_rx_queue *rxq = dev->data->rx_queues[i];
		if (rxq == NULL)
			continue;

		stats = (const char *)&rxq->stats;
		for (j = 0; j < RTE_DIM(rx_xstats_name_offset); j++, count++) {
			xstats[count].id = count;
			xstats[count].value = *(const uint64_t *)
				(stats + rx_xstats_name_offset[j].offset);
		}
	}

	return count;
}

static int
gve_xstats_get_names(struct rte_eth_dev *dev,
			struct rte_eth_xstat_name *xstats_names,
			unsigned int size)
{
	uint16_t i, j, count = gve_xstats_count(dev);

	if (xstats_names == NULL || size < count)
		return count;

	count = 0;

	for (i = 0; i < dev->data->nb_tx_queues; i++) {
		if (dev->data->tx_queues[i] == NULL)
			continue;

		for (j = 0; j < RTE_DIM(tx_xstats_name_offset); j++)
			snprintf(xstats_names[count++].name,
				 RTE_ETH_XSTATS_NAME_SIZE,
				 "tx_q%u_%s", i, tx_xstats_name_offset[j].name);
	}

	for (i = 0; i < dev->data->nb_rx_queues; i++) {
		if (dev->data->rx_queues[i] == NULL)
			continue;

		for (j = 0; j < RTE_DIM(rx_xstats_name_offset); j++)
			snprintf(xstats_names[count++].name,
				 RTE_ETH_XSTATS_NAME_SIZE,
				 "rx_q%u_%s", i, rx_xstats_name_offset[j].name);
	}

	return count;
}

static int
gve_rss_hash_update_locked(struct rte_eth_dev *dev,
			struct rte_eth_rss_conf *rss_conf)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *priv = dev->data->dev_private;
	struct gve_rss_config gve_rss_conf;
	int rss_reta_size;
	int err;

	if (gve_validate_rss_hf(rss_conf->rss_hf)) {
		PMD_DRV_LOG(ERR, "Unsupported hash function.");
		return -EINVAL;
	}

	if (rss_conf->algorithm != RTE_ETH_HASH_FUNCTION_TOEPLITZ &&
		rss_conf->algorithm != RTE_ETH_HASH_FUNCTION_DEFAULT) {
		PMD_DRV_LOG(ERR, "Device only supports Toeplitz algorithm.");
		return -EINVAL;
	}

	if (rss_conf->rss_key_len) {
		if (rss_conf->rss_key_len != GVE_RSS_HASH_KEY_SIZE) {
			PMD_DRV_LOG(ERR,
				"Invalid hash key size. Only RSS hash key size "
				"of %u supported", GVE_RSS_HASH_KEY_SIZE);
			return -EINVAL;
		}

		if (!rss_conf->rss_key) {
			PMD_DRV_LOG(ERR, "RSS key must be non-null.");
			return -EINVAL;
		}
	} else {
		if (!priv->rss_config.key_size) {
			PMD_DRV_LOG(ERR, "RSS key must be initialized before "
				"any other configuration.");
			return -EINVAL;
		}
		rss_conf->rss_key_len = priv->rss_config.key_size;
	}

	rss_reta_size = priv->rss_config.indir ?
			priv->rss_config.indir_size :
			GVE_RSS_INDIR_SIZE;
	err = gve_init_rss_config(&gve_rss_conf, rss_conf->rss_key_len,
		rss_reta_size);
	if (err)
		return err;

	err = gve_rss_update_cache(priv);
	if (err)
		goto err;

	gve_rss_conf.alg = GVE_RSS_HASH_TOEPLITZ;
	err = gve_update_rss_hash_types(priv, &gve_rss_conf, rss_conf);
	if (err)
		goto err;
	err = gve_update_rss_key(priv, &gve_rss_conf, rss_conf);
	if (err)
		goto err;

	/* Set redirection table to default or preexisting. */
	if (!priv->rss_config.indir)
		gve_generate_rss_reta(dev, &gve_rss_conf);
	else
		memcpy(gve_rss_conf.indir, priv->rss_config.indir,
			gve_rss_conf.indir_size * sizeof(*priv->rss_config.indir));

	err = process_priv->ctrl_ops->configure_rss(priv, &gve_rss_conf);

err:
	gve_free_rss_config(&gve_rss_conf);
	return err;
}

static int
gve_rss_hash_update(struct rte_eth_dev *dev, struct rte_eth_rss_conf *rss_conf)
{
	struct gve_priv *priv = dev->data->dev_private;
	int err;

	err = pthread_mutex_trylock(&priv->reset_lock);
	if (err != 0)
		return -err;

	err = gve_rss_hash_update_locked(dev, rss_conf);
	pthread_mutex_unlock(&priv->reset_lock);

	return err;
}

static int
gve_rss_hash_conf_get_locked(struct rte_eth_dev *dev,
			struct rte_eth_rss_conf *rss_conf)
{
	struct gve_priv *priv = dev->data->dev_private;
	int err;

	if (!(dev->data->dev_conf.rxmode.offloads &
			RTE_ETH_RX_OFFLOAD_RSS_HASH)) {
		PMD_DRV_LOG(ERR, "RSS not configured.");
		return -ENOTSUP;
	}

	err = gve_rss_update_cache(priv);
	if (err)
		return err;

	gve_to_rte_rss_hf(priv->rss_config.hash_types, rss_conf);
	rss_conf->rss_key_len = priv->rss_config.key_size;
	if (rss_conf->rss_key) {
		if (!priv->rss_config.key) {
			PMD_DRV_LOG(ERR, "Unable to retrieve default RSS hash key.");
			return -ENOTSUP;
		}
		memcpy(rss_conf->rss_key, priv->rss_config.key,
			rss_conf->rss_key_len * sizeof(*rss_conf->rss_key));
	}

	return 0;
}

static int
gve_rss_hash_conf_get(struct rte_eth_dev *dev, struct rte_eth_rss_conf *rss_conf)
{
	struct gve_priv *priv = dev->data->dev_private;
	int err;

	err = pthread_mutex_trylock(&priv->reset_lock);
	if (err != 0)
		return -err;

	err = gve_rss_hash_conf_get_locked(dev, rss_conf);
	pthread_mutex_unlock(&priv->reset_lock);

	return err;
}

static int
gve_rss_reta_update_locked(struct rte_eth_dev *dev,
	struct rte_eth_rss_reta_entry64 *reta_conf, uint16_t reta_size)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *priv = dev->data->dev_private;
	struct gve_rss_config gve_rss_conf;
	int table_id;
	int err;
	int i;

	err = gve_rss_update_cache(priv);
	if (err)
		return err;

	/* RSS key must be set before the redirection table can be set. */
	if (!priv->rss_config.key || priv->rss_config.key_size == 0) {
		PMD_DRV_LOG(ERR, "RSS hash key msut be set before the "
			"redirection table can be updated.");
		return -ENOTSUP;
	}

	if (reta_size != GVE_RSS_INDIR_SIZE) {
		PMD_DRV_LOG(ERR, "Redirection table must have %hu elements",
			(uint16_t)GVE_RSS_INDIR_SIZE);
		return -EINVAL;
	}

	err = gve_init_rss_config_from_priv(priv, &gve_rss_conf);
	if (err) {
		PMD_DRV_LOG(ERR, "Error allocating new RSS config.");
		return err;
	}

	table_id = 0;
	for (i = 0; i < priv->rss_config.indir_size; i++) {
		int table_entry = i % RTE_ETH_RETA_GROUP_SIZE;
		if (reta_conf[table_id].mask & (1ULL << table_entry))
			gve_rss_conf.indir[i] =
				reta_conf[table_id].reta[table_entry];

		if (table_entry == RTE_ETH_RETA_GROUP_SIZE - 1)
			table_id++;
	}

	err = process_priv->ctrl_ops->configure_rss(priv, &gve_rss_conf);
	if (err)
		PMD_DRV_LOG(ERR, "Problem configuring RSS with device.");

	gve_free_rss_config(&gve_rss_conf);
	return err;
}

static int
gve_rss_reta_update(struct rte_eth_dev *dev,
		    struct rte_eth_rss_reta_entry64 *reta_conf, uint16_t reta_size)
{
	struct gve_priv *priv = dev->data->dev_private;
	int err;

	err = pthread_mutex_trylock(&priv->reset_lock);
	if (err != 0)
		return -err;

	err = gve_rss_reta_update_locked(dev, reta_conf, reta_size);
	pthread_mutex_unlock(&priv->reset_lock);

	return err;
}

static int
gve_rss_reta_query_locked(struct rte_eth_dev *dev,
	struct rte_eth_rss_reta_entry64 *reta_conf, uint16_t reta_size)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *priv = dev->data->dev_private;
	int table_id;
	int err;
	int i;

	if (!(dev->data->dev_conf.rxmode.offloads &
		RTE_ETH_RX_OFFLOAD_RSS_HASH)) {
		PMD_DRV_LOG(ERR, "RSS not configured.");
		return -ENOTSUP;
	}

	err = gve_rss_update_cache(priv);
	if (err != 0)
		return err;

	if (process_priv->ctrl_ops->query_rss == NULL &&
	    priv->rss_config.key == NULL) {
		/* RSS key must be set before the redirection table can be queried. */
		PMD_DRV_LOG(ERR, "RSS hash key must be set before the redirection table can be initialized.");
		return -ENOTSUP;
	}

	if (reta_size != priv->rss_config.indir_size) {
		PMD_DRV_LOG(ERR, "RSS redirection table must have %d entries.",
			priv->rss_config.indir_size);
		return -EINVAL;
	}

	table_id = 0;
	for (i = 0; i < priv->rss_config.indir_size; i++) {
		int table_entry = i % RTE_ETH_RETA_GROUP_SIZE;
		if (reta_conf[table_id].mask & (1ULL << table_entry))
			reta_conf[table_id].reta[table_entry] =
				priv->rss_config.indir[i];

		if (table_entry == RTE_ETH_RETA_GROUP_SIZE - 1)
			table_id++;
	}

	return 0;
}

static int
gve_rss_reta_query(struct rte_eth_dev *dev,
		   struct rte_eth_rss_reta_entry64 *reta_conf, uint16_t reta_size)
{
	struct gve_priv *priv = dev->data->dev_private;
	int err;

	err = pthread_mutex_trylock(&priv->reset_lock);
	if (err != 0)
		return -err;

	err = gve_rss_reta_query_locked(dev, reta_conf, reta_size);
	pthread_mutex_unlock(&priv->reset_lock);

	return err;
}

static int
gve_flow_ops_get(struct rte_eth_dev *dev, const struct rte_flow_ops **ops)
{
	struct gve_priv *priv = dev->data->dev_private;

	if (priv->max_flow_rules == 0)
		return -ENOTSUP;

	*ops = &gve_flow_ops;
	return 0;
}

static int
gve_read_clock(struct rte_eth_dev *dev, uint64_t *clock)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *priv = dev->data->dev_private;
	uint64_t ts;
	int err;

	if (priv->clk_read_type == GVE_DEV_CLK_UNSUPPORTED)
		return -EOPNOTSUPP;

	if (!priv->nic_ts_report_mz)
		return -EIO;

	pthread_mutex_lock(&priv->nic_ts_lock);
	err = process_priv->ctrl_ops->report_nic_timestamp(priv, priv->nic_ts_report_mz->iova);
	if (err != 0) {
		pthread_mutex_unlock(&priv->nic_ts_lock);
		return err;
	}

	ts = be64_to_cpu(priv->nic_ts_report->nic_timestamp);
	pthread_mutex_unlock(&priv->nic_ts_lock);
	*clock = ts;

	/* Update the cached value */
	rte_atomic_store_explicit(&priv->last_read_nic_timestamp, ts, rte_memory_order_relaxed);
	rte_atomic_store_explicit(&priv->nic_ts_read_fails, 0, rte_memory_order_relaxed);
	rte_atomic_store_explicit(&priv->nic_ts_stale, 0, rte_memory_order_release);

	return 0;
}

static int
pci_dev_msix_vec_count(struct rte_pci_device *pdev)
{
	off_t msix_pos = rte_pci_find_capability(pdev, RTE_PCI_CAP_ID_MSIX);
	uint16_t control;

	if (msix_pos > 0 && rte_pci_read_config(pdev, &control, sizeof(control),
			msix_pos + RTE_PCI_MSIX_FLAGS) == sizeof(control))
		return (control & RTE_PCI_MSIX_FLAGS_QSIZE) + 1;

	return 0;
}

static void
gve_setup_nic_timestamp(struct gve_priv *priv)
{
	int err;

	if (!priv->nic_ts_report_mz)
		return;

	rte_atomic_store_explicit(&priv->nic_ts_read_fails, 0, rte_memory_order_relaxed);
	rte_atomic_store_explicit(&priv->nic_ts_stale, 1, rte_memory_order_relaxed);
	gve_read_nic_clock(priv);
	rte_atomic_store_explicit(&priv->nic_ts_thread_should_stop, 0,
				  rte_memory_order_relaxed);
	err = rte_thread_create_internal_control(&priv->nic_ts_thread_id, "gve-ts",
						 gve_nic_ts_thread, priv);
	if (err != 0) {
		PMD_DRV_LOG(ERR, "Failed to create NIC clock sync thread, err=%d", err);
		gve_free_nic_ts_report(priv);
	}
}

static int
gve_alloc_device_resources(struct gve_priv *priv)
{
	char z_name[RTE_MEMZONE_NAMESIZE];
	const struct rte_memzone *mz;

	snprintf(z_name, sizeof(z_name), "gve_%s_cnt_arr", priv->pci_dev->device.name);
	mz = rte_memzone_reserve_aligned(z_name,
					 priv->num_event_counters * sizeof(*priv->cnt_array),
					 rte_socket_id(), RTE_MEMZONE_IOVA_CONTIG,
					 PAGE_SIZE);
	if (mz == NULL) {
		PMD_DRV_LOG(ERR, "Could not alloc memzone for count array");
		return -ENOMEM;
	}
	priv->cnt_array = (rte_be32_t *)mz->addr;
	priv->cnt_array_mz = mz;

	snprintf(z_name, sizeof(z_name), "gve_%s_irqmz", priv->pci_dev->device.name);
	mz = rte_memzone_reserve_aligned(z_name,
					 sizeof(*priv->irq_dbs) * priv->num_ntfy_blks,
					 rte_socket_id(), RTE_MEMZONE_IOVA_CONTIG,
					 PAGE_SIZE);
	if (mz == NULL) {
		PMD_DRV_LOG(ERR, "Could not alloc memzone for irq_dbs");
		goto err_free;
	}
	priv->irq_dbs = (struct gve_irq_db *)mz->addr;
	priv->irq_dbs_mz = mz;

	if (!gve_is_gqi(priv)) {
		priv->ptype_lut_dqo = rte_zmalloc("gve_ptype_lut_dqo",
			sizeof(struct gve_ptype_lut), 0);
		if (priv->ptype_lut_dqo == NULL) {
			PMD_DRV_LOG(ERR, "Failed to alloc ptype lut.");
			goto err_free;
		}
	}

	if (priv->clk_read_type != GVE_DEV_CLK_UNSUPPORTED) {
		if (gve_alloc_nic_ts_report(priv) != 0)
			PMD_DRV_LOG(ERR,
				    "Failed to allocate memory for NIC timestamping subsystem.");
	}

	return 0;

err_free:
	gve_free_device_resources(priv);
	return -ENOMEM;
}

static int
gve_configure_device_resources(struct gve_priv *priv)
{
	struct gve_process_private *process_priv;
	int err;

	process_priv = rte_eth_devices[priv->port_id].process_private;

	err = process_priv->ctrl_ops->get_interrupt_dbs(priv);
	if (unlikely(err)) {
		PMD_DRV_LOG(ERR, "Could not config device resources: err=%d", err);
		return err;
	}

	if (!gve_is_gqi(priv)) {
		err = process_priv->ctrl_ops->get_ptype_map(priv);
		if (unlikely(err)) {
			PMD_DRV_LOG(ERR, "Failed to get ptype map: err=%d", err);
			return err;
		}
	}
	gve_setup_nic_timestamp(priv);

	gve_set_device_resources_ok(priv);

	return 0;
}

static void
gve_set_default_ring_size_bounds(struct gve_priv *priv)
{
	priv->max_tx_desc_cnt = GVE_DEFAULT_MAX_RING_SIZE;
	priv->max_rx_desc_cnt = GVE_DEFAULT_MAX_RING_SIZE;
	priv->min_tx_desc_cnt = GVE_DEFAULT_MIN_TX_RING_SIZE;
	priv->min_rx_desc_cnt = GVE_DEFAULT_MIN_RX_RING_SIZE;
}

static int
gve_recreate_queues(struct rte_eth_dev *dev)
{
	struct gve_priv *priv = dev->data->dev_private;
	uint16_t port_id = dev->data->port_id;
	uint16_t i;
	int ret;

	if (priv->rxq_configs == NULL || priv->txq_configs == NULL) {
		PMD_DRV_LOG(ERR, "Port %u: Queue configurations not allocated",
			    port_id);
		return -EINVAL;
	}

	for (i = 0; i < dev->data->nb_rx_queues; i++) {
		struct gve_rxq_config *rx_cfg = &priv->rxq_configs[i];
		struct gve_rx_queue *new_rxq = NULL;
		struct gve_rx_queue *old_rxq;

		if (!rx_cfg->allocated)
			continue;

		if (gve_is_gqi(priv))
			ret = gve_rx_queue_setup_internal(dev, i,
							  rx_cfg->nb_descriptors,
							  rx_cfg->socket_id,
							  &rx_cfg->conf,
							  rx_cfg->mb_pool,
							  &new_rxq);
		else
			ret = gve_rx_queue_setup_internal_dqo(dev, i,
							      rx_cfg->nb_descriptors,
							      rx_cfg->socket_id,
							      &rx_cfg->conf,
							      rx_cfg->mb_pool,
							      &new_rxq);
		if (ret != 0) {
			PMD_DRV_LOG(ERR,
				    "Port %u: Failed to re-create RX queue %u",
				    port_id, i);
			return ret;
		}

		old_rxq = dev->data->rx_queues[i];
		/* Counters carry on from where the old queue left off. */
		if (old_rxq != NULL)
			new_rxq->stats = old_rxq->stats;
		rte_atomic_thread_fence(rte_memory_order_release);
		dev->data->rx_queues[i] = new_rxq;
		if (old_rxq != NULL)
			gve_add_zombie_rx_queue(priv, old_rxq);
	}

	for (i = 0; i < dev->data->nb_tx_queues; i++) {
		struct gve_txq_config *tx_cfg = &priv->txq_configs[i];
		struct gve_tx_queue *new_txq = NULL;
		struct gve_tx_queue *old_txq;

		if (!tx_cfg->allocated)
			continue;

		if (gve_is_gqi(priv))
			ret = gve_tx_queue_setup_internal(dev, i,
							  tx_cfg->nb_descriptors,
							  tx_cfg->socket_id,
							  &tx_cfg->conf,
							  &new_txq);
		else
			ret = gve_tx_queue_setup_internal_dqo(dev, i,
							      tx_cfg->nb_descriptors,
							      tx_cfg->socket_id,
							      &tx_cfg->conf,
							      &new_txq);
		if (ret != 0) {
			PMD_DRV_LOG(ERR,
				    "Port %u: Failed to re-create TX queue %u",
				    port_id, i);
			return ret;
		}

		old_txq = dev->data->tx_queues[i];
		if (old_txq != NULL)
			new_txq->stats = old_txq->stats;
		rte_atomic_thread_fence(rte_memory_order_release);
		dev->data->tx_queues[i] = new_txq;
		if (old_txq != NULL)
			gve_add_zombie_tx_queue(priv, old_txq);
	}

	return 0;
}

static void
gve_set_link_down(struct rte_eth_dev *dev)
{
	struct rte_eth_link link = {
		.link_status = RTE_ETH_LINK_DOWN,
		.link_speed = RTE_ETH_SPEED_NUM_NONE,
		.link_duplex = RTE_ETH_LINK_FULL_DUPLEX,
		.link_autoneg = RTE_ETH_LINK_AUTONEG,
	};

	rte_eth_linkstatus_set(dev, &link);
}

/*
 * Proactive recovery for device-initiated resets on a started port.
 * Caller must hold priv->reset_lock and have checked that the port is
 * started. Leaves dev_started == 1 on success, or transitions to
 * dev_started == 0 with dummy burst handlers on failure. The caller reports
 * the result to the application once it has released the lock.
 */
static int
gve_internal_recover_device(struct rte_eth_dev *dev)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *priv = dev->data->dev_private;
	uint16_t port_id = dev->data->port_id;
	int ret;

	rte_eth_dev_callback_process(dev, RTE_ETH_EVENT_ERR_RECOVERING, NULL);

	gve_set_link_down(dev);

	rte_eth_fp_ops[port_id].rx_pkt_burst = rte_eth_pkt_burst_dummy;
	rte_eth_fp_ops[port_id].tx_pkt_burst = rte_eth_pkt_burst_dummy;
	rte_eth_fp_ops[port_id].tx_pkt_prepare = rte_eth_tx_pkt_prepare_dummy;

	rte_atomic_thread_fence(rte_memory_order_release);

	/*
	 * Release the control plane first so subsequent teardown does not
	 * send AdminQ commands to a device that requested a reset.
	 */
	process_priv->ctrl_ops->free_ctrl_plane(priv);

	if (gve_get_flow_subsystem_ok(priv))
		gve_teardown_flow_subsystem(priv);

	gve_deconfigure_device_resources(priv);

	priv->reset_generation++;
	priv->num_registered_pages = 0;
	ret = process_priv->ctrl_ops->init_ctrl_plane(priv);
	if (ret != 0) {
		PMD_DRV_LOG(ERR,
			    "Port %u: Failed to re-init control plane after reset",
			    port_id);
		goto recover_fail;
	}

	if (priv->max_flow_rules) {
		ret = gve_setup_flow_subsystem(priv);
		if (ret != 0) {
			PMD_DRV_LOG(ERR,
				    "Port %u: Failed to re-init flow subsystem after reset",
				    port_id);
			goto recover_fail;
		}
	}

	ret = gve_configure_device_resources(priv);
	if (ret != 0)
		goto recover_fail;

	if (priv->rss_config.key != NULL && priv->rss_config.indir != NULL &&
	    priv->rss_config.key_size > 0 && priv->rss_config.indir_size > 0) {
		struct gve_rss_config rss_conf;

		/* A copy, because configure_rss updates priv->rss_config from it. */
		ret = gve_init_rss_config_from_priv(priv, &rss_conf);
		if (ret == 0) {
			ret = process_priv->ctrl_ops->configure_rss(priv, &rss_conf);
			gve_free_rss_config(&rss_conf);
		}
		if (ret != 0) {
			PMD_DRV_LOG(ERR,
				    "Port %u: Failed to restore RSS configuration: %d",
				    port_id, ret);
			goto recover_fail;
		}
	} else if (process_priv->ctrl_ops->query_rss != NULL) {
		priv->rss_cache_dirty = true;
	}

	/*
	 * Memzone names only distinguish two queue generations. Free any queue
	 * retired by an earlier reset before allocating a third generation.
	 */
	gve_clean_zombie_queues(priv, true);

	ret = gve_recreate_queues(dev);
	if (ret != 0)
		goto recover_fail;

	/* Restores MTU, creates/starts HW queues, and updates link status. */
	ret = gve_dev_start_locked(dev);
	if (ret != 0) {
		PMD_DRV_LOG(ERR,
			    "Port %u: Failed to restart device after reset",
			    port_id);
		goto recover_fail;
	}

	rte_eth_fp_ops[port_id].rxq.data = dev->data->rx_queues;
	rte_eth_fp_ops[port_id].txq.data = dev->data->tx_queues;

	/* Ensure queue data pointers are visible before restoring burst fns. */
	rte_atomic_thread_fence(rte_memory_order_release);

	rte_eth_fp_ops[port_id].rx_pkt_burst = dev->rx_pkt_burst;
	rte_eth_fp_ops[port_id].tx_pkt_burst = dev->tx_pkt_burst;
	rte_eth_fp_ops[port_id].tx_pkt_prepare = dev->tx_pkt_prepare;

	PMD_DRV_LOG(INFO, "Port %u: Proactive reset recovery successful",
		    port_id);

	return 0;

recover_fail:
	/*
	 * Leave existing queue structures mapped behind rte_eth_pkt_burst_dummy
	 * while worker lcores may still be polling; they will be freed when the
	 * application calls rte_eth_dev_reset() or rte_eth_dev_close().
	 */
	dev->data->dev_started = 0;
	gve_set_link_down(dev);
	gve_clear_device_rings_ok(priv);
	process_priv->ctrl_ops->free_ctrl_plane(priv);

	if (gve_get_flow_subsystem_ok(priv))
		gve_teardown_flow_subsystem(priv);
	gve_deconfigure_device_resources(priv);

	rte_eth_fp_ops[port_id].rx_pkt_burst = rte_eth_pkt_burst_dummy;
	rte_eth_fp_ops[port_id].tx_pkt_burst = rte_eth_pkt_burst_dummy;
	rte_eth_fp_ops[port_id].tx_pkt_prepare = rte_eth_tx_pkt_prepare_dummy;
	PMD_DRV_LOG(ERR, "Port %u: Proactive reset recovery failed", port_id);

	return ret;
}

/*
 * rte_eth_dev_start() installs the fast-path burst functions and queue data
 * pointers via eth_dev_fp_ops_setup() only after gve_dev_start() returns (and
 * after link_update(), which may block on AdminQ). Defer proactive recovery
 * until eth_dev_fp_ops_setup() has published them so ethdev cannot overwrite
 * the dummy burst handlers while recovery is in progress.
 */
static bool
gve_dev_fp_ops_ready(const struct rte_eth_dev *dev)
{
	uint16_t port_id = dev->data->port_id;

	return rte_eth_fp_ops[port_id].rx_pkt_burst == dev->rx_pkt_burst &&
	       rte_eth_fp_ops[port_id].tx_pkt_burst == dev->tx_pkt_burst &&
	       rte_eth_fp_ops[port_id].tx_pkt_prepare == dev->tx_pkt_prepare &&
	       rte_eth_fp_ops[port_id].rxq.data == dev->data->rx_queues &&
	       rte_eth_fp_ops[port_id].txq.data == dev->data->tx_queues;
}

/*
 * Sleep for one polling interval, or return false immediately if the poller
 * has been asked to stop.
 */
static bool
gve_dev_status_sleep(struct gve_process_private *process_priv)
{
	struct timespec deadline;
	bool keep_running;

	clock_gettime(CLOCK_MONOTONIC, &deadline);
	deadline.tv_nsec += (long)GVE_DEV_POLL_INTERVAL_MS *
		(NS_PER_S / MS_PER_S);
	if (deadline.tv_nsec >= NS_PER_S) {
		deadline.tv_sec++;
		deadline.tv_nsec -= NS_PER_S;
	}

	pthread_mutex_lock(&process_priv->dev_status_lock);
	while (process_priv->dev_status_poller_run) {
		if (pthread_cond_timedwait(&process_priv->dev_status_cond,
					   &process_priv->dev_status_lock,
					   &deadline) != 0)
			break;
	}
	keep_running = process_priv->dev_status_poller_run;
	pthread_mutex_unlock(&process_priv->dev_status_lock);

	return keep_running;
}

static uint32_t
gve_check_device_status(void *arg)
{
	struct gve_process_private *process_priv;
	struct rte_eth_dev *dev = arg;
	struct gve_priv *priv;
	int ret;

	process_priv = dev->process_private;
	priv = dev->data->dev_private;

	/*
	 * Sleep before checking, not after, to match the prior alarm cadence;
	 * gve_dev_fp_ops_ready() below ensures recovery waits until
	 * rte_eth_dev_start() has installed the fast-path ops.
	 */
	while (gve_dev_status_sleep(process_priv)) {
		gve_clean_zombie_queues(priv, false);

		if (!dev->data->dev_started ||
		    !gve_dev_fp_ops_ready(dev) ||
		    !process_priv->ctrl_ops->check_device_needs_reset(priv))
			continue;

		pthread_mutex_lock(&priv->reset_lock);

		/*
		 * Defend against TOCTOU by checking if the port is still
		 * started and a reset is still needed after acquiring the lock.
		 */
		if (!dev->data->dev_started ||
		    !gve_dev_fp_ops_ready(dev) ||
		    !process_priv->ctrl_ops->check_device_needs_reset(priv)) {
			pthread_mutex_unlock(&priv->reset_lock);
			continue;
		}

		PMD_DRV_LOG(NOTICE,
			    "Port %u: Device requested reset; starting recovery.",
			    dev->data->port_id);

		ret = gve_internal_recover_device(dev);
		pthread_mutex_unlock(&priv->reset_lock);

		/*
		 * Report the result with the reset lock released: the
		 * application may use the control path again from here.
		 */
		rte_eth_dev_callback_process(dev, ret == 0 ?
				RTE_ETH_EVENT_RECOVERY_SUCCESS :
				RTE_ETH_EVENT_RECOVERY_FAILED, NULL);

		if (ret != 0)
			break;
	}

	return 0;
}

static void
gve_start_dev_status_polling(struct rte_eth_dev *dev)
{
	struct gve_process_private *process_priv = dev->process_private;
	int ret;

	if (rte_eal_process_type() != RTE_PROC_PRIMARY)
		return;

	pthread_mutex_lock(&process_priv->dev_status_lock);
	if (process_priv->dev_status_thread_started) {
		pthread_mutex_unlock(&process_priv->dev_status_lock);
		return;
	}

	process_priv->dev_status_poller_run = true;
	ret = rte_thread_create_internal_control(&process_priv->dev_status_thread,
						 "gve-status",
						 gve_check_device_status, dev);
	if (ret != 0) {
		process_priv->dev_status_poller_run = false;
		pthread_mutex_unlock(&process_priv->dev_status_lock);
		PMD_DRV_LOG(ERR,
			"Port %u: Failed to create device status thread! Err=%d",
			dev->data->port_id, ret);
	} else {
		process_priv->dev_status_thread_started = true;
		pthread_mutex_unlock(&process_priv->dev_status_lock);
		PMD_DRV_LOG(INFO,
			"Port %u: Started device status thread.",
			dev->data->port_id);
	}
}

static void
gve_stop_dev_status_polling(struct rte_eth_dev *dev)
{
	struct gve_process_private *process_priv = dev->process_private;
	bool join = false;

	pthread_mutex_lock(&process_priv->dev_status_lock);
	if (process_priv->dev_status_thread_started) {
		process_priv->dev_status_poller_run = false;
		pthread_cond_signal(&process_priv->dev_status_cond);
		join = true;
	}
	pthread_mutex_unlock(&process_priv->dev_status_lock);

	if (join) {
		rte_thread_join(process_priv->dev_status_thread, NULL);
		pthread_mutex_lock(&process_priv->dev_status_lock);
		process_priv->dev_status_thread_started = false;
		pthread_mutex_unlock(&process_priv->dev_status_lock);
	}
}

/*
 * Application-initiated reset via rte_eth_dev_reset() on a stopped port.
 * Leaves dev_started == 0 so the application can reconfigure and restart.
 */
static int
gve_dev_reset(struct rte_eth_dev *dev)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *priv = dev->data->dev_private;
	uint16_t port_id = dev->data->port_id;
	int err;

	if (rte_eal_process_type() != RTE_PROC_PRIMARY) {
		PMD_DRV_LOG(ERR,
			    "Device reset on port %u not supported in secondary processes.",
			    port_id);
		return -EPERM;
	}

	gve_stop_dev_status_polling(dev);

	pthread_mutex_lock(&priv->reset_lock);
	if (dev->data->dev_started) {
		PMD_DRV_LOG(ERR, "Port %u must be stopped before reset",
			    port_id);
		err = -EBUSY;
		goto out_unlock;
	}

	/*
	 * Free the control plane first, which resets the device before
	 * tearing down flows, device resources, and queues. That avoids
	 * sending AdminQ commands (such as flow reset, resource deconfigure,
	 * or queue page list unregister) to a device that may have requested
	 * this reset.
	 */
	process_priv->ctrl_ops->free_ctrl_plane(priv);

	/*
	 * Note that gve_teardown_flow_subsystem does not destroy the
	 * flow_rule_lock. The lock is preserved across device resets and only
	 * destroyed on dev_close.
	 */
	if (gve_get_flow_subsystem_ok(priv))
		gve_teardown_flow_subsystem(priv);

	/* Left behind when a proactive recovery fails. */
	if (priv->stats_report_mem != NULL)
		gve_free_stats_report(dev);

	gve_deconfigure_device_resources(priv);

	gve_free_queues(dev);
	gve_clean_zombie_queues(priv, true);
	if (priv->rxq_configs != NULL)
		memset(priv->rxq_configs, 0,
		       priv->max_nb_rxq * sizeof(*priv->rxq_configs));
	if (priv->txq_configs != NULL)
		memset(priv->txq_configs, 0,
		       priv->max_nb_txq * sizeof(*priv->txq_configs));

	gve_free_rss_config(&priv->rss_config);

	priv->num_registered_pages = 0;
	err = process_priv->ctrl_ops->init_ctrl_plane(priv);
	if (err != 0) {
		PMD_DRV_LOG(ERR,
			    "Port %u: Failed to re-init control plane during reset: %d",
			    port_id, err);
		goto out_unlock;
	}

	if (process_priv->ctrl_ops->query_rss != NULL)
		priv->rss_cache_dirty = true;

	if (priv->max_flow_rules) {
		err = gve_setup_flow_subsystem(priv);
		if (err != 0) {
			PMD_DRV_LOG(ERR,
				    "Port %u: Failed to re-init flow subsystem during reset: %d",
				    port_id, err);
			goto err_ctrl_plane;
		}
	}

	err = gve_configure_device_resources(priv);
	if (err != 0) {
		PMD_DRV_LOG(ERR,
			    "Port %u: Failed to configure device resources during reset: %d",
			    port_id, err);
		goto err_flow;
	}

	pthread_mutex_unlock(&priv->reset_lock);

	return 0;

err_flow:
	if (gve_get_flow_subsystem_ok(priv))
		gve_teardown_flow_subsystem(priv);
err_ctrl_plane:
	process_priv->ctrl_ops->free_ctrl_plane(priv);
out_unlock:
	pthread_mutex_unlock(&priv->reset_lock);

	return err;
}

static const struct eth_dev_ops gve_eth_dev_ops = {
	.dev_configure        = gve_dev_configure,
	.dev_start            = gve_dev_start,
	.dev_stop             = gve_dev_stop,
	.dev_close            = gve_dev_close,
	.dev_reset            = gve_dev_reset,
	.dev_infos_get        = gve_dev_info_get,
	.rx_queue_setup       = gve_rx_queue_setup,
	.tx_queue_setup       = gve_tx_queue_setup,
	.rx_queue_release     = gve_rx_queue_release,
	.tx_queue_release     = gve_tx_queue_release,
	.flow_ops_get         = gve_flow_ops_get,
	.link_update          = gve_link_update,
	.stats_get            = gve_dev_stats_get,
	.stats_reset          = gve_dev_stats_reset,
	.mtu_set              = gve_dev_mtu_set,
	.xstats_get           = gve_xstats_get,
	.xstats_get_names     = gve_xstats_get_names,
	.rss_hash_update      = gve_rss_hash_update,
	.rss_hash_conf_get    = gve_rss_hash_conf_get,
	.reta_update          = gve_rss_reta_update,
	.reta_query           = gve_rss_reta_query,
};

static const struct eth_dev_ops gve_eth_dev_ops_dqo = {
	.dev_configure        = gve_dev_configure,
	.dev_start            = gve_dev_start,
	.dev_stop             = gve_dev_stop,
	.dev_close            = gve_dev_close,
	.dev_reset            = gve_dev_reset,
	.dev_infos_get        = gve_dev_info_get,
	.rx_queue_setup       = gve_rx_queue_setup_dqo,
	.tx_queue_setup       = gve_tx_queue_setup_dqo,
	.rx_queue_release     = gve_rx_queue_release_dqo,
	.tx_queue_release     = gve_tx_queue_release_dqo,
	.flow_ops_get         = gve_flow_ops_get,
	.link_update          = gve_link_update,
	.stats_get            = gve_dev_stats_get,
	.stats_reset          = gve_dev_stats_reset,
	.mtu_set              = gve_dev_mtu_set,
	.xstats_get           = gve_xstats_get,
	.xstats_get_names     = gve_xstats_get_names,
	.rss_hash_update      = gve_rss_hash_update,
	.rss_hash_conf_get    = gve_rss_hash_conf_get,
	.reta_update          = gve_rss_reta_update,
	.reta_query           = gve_rss_reta_query,
	.read_clock           = gve_read_clock,
};

static int
gve_adminq_get_device_properties(struct gve_priv *priv)
{
	int err;

	err = gve_verify_driver_compatibility(priv);
	if (err) {
		PMD_DRV_LOG(ERR, "Could not verify driver compatibility: err=%d", err);
		return err;
	}

	/* Get max queues to alloc etherdev */
	priv->max_nb_txq = ioread32be(&priv->reg_bar0->max_tx_queues);
	priv->max_nb_rxq = ioread32be(&priv->reg_bar0->max_rx_queues);

	return gve_adminq_describe_device(priv);
}

static int
gve_configure_rss_adminq(struct gve_priv *priv,
			 struct gve_rss_config *rss_config)
{
	struct gve_rss_config new_cache = {0};
	int err;

	if (rss_config == NULL ||
	    rss_config->key_size == 0 || rss_config->key == NULL ||
	    rss_config->indir_size == 0 || rss_config->indir == NULL)
		return -EINVAL;

	err = gve_init_rss_config(&new_cache, rss_config->key_size,
				  rss_config->indir_size);
	if (err != 0)
		return err;

	err = gve_adminq_configure_rss(priv, rss_config);
	if (err != 0) {
		gve_free_rss_config(&new_cache);
		return err;
	}

	new_cache.hash_types = rss_config->hash_types;
	new_cache.alg = rss_config->alg;
	memcpy(new_cache.key, rss_config->key,
	       (size_t)rss_config->key_size * sizeof(*new_cache.key));
	memcpy(new_cache.indir, rss_config->indir,
	       (size_t)rss_config->indir_size * sizeof(*new_cache.indir));

	gve_update_priv_rss_config(priv, &new_cache);
	return 0;
}

static bool
gve_adminq_check_device_needs_reset(struct gve_priv *priv)
{
	uint32_t dev_status = ioread32be(&priv->reg_bar0->device_status);
	return (dev_status & GVE_DEVICE_STATUS_RESET_MASK) != 0;
}

static const struct gve_ctrl_ops gve_adminq_ops = {
	.init_ctrl_plane = gve_adminq_alloc,
	.free_ctrl_plane = gve_adminq_free,
	.check_device_needs_reset = gve_adminq_check_device_needs_reset,
	.get_device_properties = gve_adminq_get_device_properties,
	.get_ptype_map = gve_adminq_get_ptype_map_dqo,
	.get_interrupt_dbs = gve_adminq_configure_device_resources,
	.create_tx_queues = gve_adminq_create_tx_queues,
	.destroy_tx_queues = gve_adminq_destroy_tx_queues,
	.create_rx_queues = gve_adminq_create_rx_queues,
	.destroy_rx_queues = gve_adminq_destroy_rx_queues,
	.report_link_speed = gve_adminq_report_link_speed,
	.configure_rss = gve_configure_rss_adminq,
	.add_flow_rule = gve_adminq_add_flow_rule,
	.del_flow_rule = gve_adminq_del_flow_rule,
	.reset_flow_rules = gve_adminq_reset_flow_rules,
	.free_db_resources = gve_adminq_deconfigure_device_resources,
	.setup_stats_report = gve_adminq_report_stats,
	.report_nic_timestamp = gve_adminq_report_nic_timestamp,
	.set_mtu = gve_adminq_set_mtu,
	.register_page_list = gve_adminq_register_page_list,
	.unregister_page_list = gve_adminq_unregister_page_list,
};

static int
gve_init_priv(struct gve_priv *priv)
{
	struct gve_process_private *process_priv;
	int num_ntfy;
	int err;

	process_priv = rte_eth_devices[priv->port_id].process_private;

	err = process_priv->ctrl_ops->init_ctrl_plane(priv);
	if (err) {
		PMD_DRV_LOG(ERR, "Failed to alloc control plane: err=%d", err);
		return err;
	}

	/* Set default descriptor counts */
	gve_set_default_ring_size_bounds(priv);

	/* Get the initial information we need from the device */
	err = process_priv->ctrl_ops->get_device_properties(priv);
	if (err) {
		PMD_DRV_LOG(ERR, "Could not get device information: err=%d", err);
		goto free_ctrl_plane;
	}

	num_ntfy = pci_dev_msix_vec_count(priv->pci_dev);
	if (num_ntfy <= 0) {
		PMD_DRV_LOG(ERR, "Could not count MSI-x vectors");
		err = -EIO;
		goto free_ctrl_plane;
	} else if (num_ntfy < GVE_MIN_MSIX) {
		PMD_DRV_LOG(ERR, "GVE needs at least %d MSI-x vectors, but only has %d",
			    GVE_MIN_MSIX, num_ntfy);
		err = -EINVAL;
		goto free_ctrl_plane;
	}

	priv->num_registered_pages = 0;

	/* gvnic has one Notification Block per MSI-x vector, except for the
	 * management vector
	 */
	priv->num_ntfy_blks = (num_ntfy - 1) & ~0x1;
	priv->mgmt_msix_idx = priv->num_ntfy_blks;

	priv->max_nb_txq = RTE_MIN(priv->max_nb_txq, priv->num_ntfy_blks / 2);
	priv->max_nb_rxq = RTE_MIN(priv->max_nb_rxq, priv->num_ntfy_blks / 2);

	if (priv->default_tx_num_queues > 0)
		priv->max_nb_txq = RTE_MIN(priv->default_tx_num_queues, priv->max_nb_txq);
	if (priv->default_rx_num_queues > 0)
		priv->max_nb_rxq = RTE_MIN(priv->default_rx_num_queues, priv->max_nb_rxq);

	PMD_DRV_LOG(INFO, "Max TX queues %d, Max RX queues %d",
		    priv->max_nb_txq, priv->max_nb_rxq);

	priv->rxq_configs = calloc(priv->max_nb_rxq,
				   sizeof(struct gve_rxq_config));
	priv->txq_configs = calloc(priv->max_nb_txq,
				   sizeof(struct gve_txq_config));
	priv->zombie_rx_queues = calloc(priv->max_nb_rxq,
					sizeof(struct gve_rx_queue *));
	priv->zombie_tx_queues = calloc(priv->max_nb_txq,
					sizeof(struct gve_tx_queue *));
	if (!priv->rxq_configs || !priv->txq_configs ||
	    !priv->zombie_rx_queues || !priv->zombie_tx_queues) {
		err = -ENOMEM;
		goto free_queue_configs;
	}

	if (process_priv->ctrl_ops->query_rss != NULL)
		priv->rss_cache_dirty = true;
	if (priv->max_flow_rules) {
		err = gve_setup_flow_subsystem(priv);
		if (err)
			PMD_DRV_LOG(WARNING,
				    "Failed to set up flow subsystem: err=%d, flow steering will be disabled.",
				    err);
	}
	err = gve_alloc_device_resources(priv);
	if (err)
		goto free_flow_subsystem;

	err = gve_configure_device_resources(priv);
	if (err)
		goto free_flow_subsystem;

	return 0;
free_flow_subsystem:
	if (gve_get_flow_subsystem_ok(priv))
		gve_teardown_flow_subsystem(priv);
free_queue_configs:
	free(priv->zombie_tx_queues);
	priv->zombie_tx_queues = NULL;
	free(priv->zombie_rx_queues);
	priv->zombie_rx_queues = NULL;
	free(priv->txq_configs);
	priv->txq_configs = NULL;
	free(priv->rxq_configs);
	priv->rxq_configs = NULL;
free_ctrl_plane:
	process_priv->ctrl_ops->free_ctrl_plane(priv);
	gve_free_device_resources(priv);
	return err;
}

static int
gve_dev_init(struct rte_eth_dev *eth_dev)
{
	struct gve_priv *priv = eth_dev->data->dev_private;
	struct gve_process_private *process_priv;
	struct rte_pci_device *pci_dev;
	struct gve_registers *reg_bar;
	pthread_mutexattr_t mutexattr;
	pthread_condattr_t condattr;
	rte_be32_t *db_bar;
	int err;

	process_priv = calloc(1, sizeof(struct gve_process_private));
	if (!process_priv) {
		PMD_DRV_LOG(ERR, "Failed to alloc process_private");
		return -ENOMEM;
	}
	process_priv->ctrl_ops = &gve_adminq_ops;
	eth_dev->process_private = process_priv;

	if (rte_eal_process_type() != RTE_PROC_PRIMARY) {
		if (gve_is_gqi(priv)) {
			gve_set_rx_function(eth_dev);
			gve_set_tx_function(eth_dev);
			eth_dev->dev_ops = &gve_eth_dev_ops;
		} else {
			gve_set_rx_function_dqo(eth_dev);
			gve_set_tx_function_dqo(eth_dev);
			eth_dev->dev_ops = &gve_eth_dev_ops_dqo;
		}
		return 0;
	}

	pci_dev = RTE_CLASS_TO_BUS_DEVICE(eth_dev, *pci_dev);

	reg_bar = pci_dev->mem_resource[GVE_REG_BAR].addr;
	if (!reg_bar) {
		PMD_DRV_LOG(ERR, "Failed to map pci bar!");
		err = -ENOMEM;
		goto free_process_priv;
	}

	db_bar = pci_dev->mem_resource[GVE_DB_BAR].addr;
	if (!db_bar) {
		PMD_DRV_LOG(ERR, "Failed to map doorbell bar!");
		err = -ENOMEM;
		goto free_process_priv;
	}

	gve_write_version(&reg_bar->driver_version);

	priv->reg_bar0 = reg_bar;
	priv->db_bar = db_bar;
	priv->pci_dev = pci_dev;
	priv->port_id = eth_dev->data->port_id;
	priv->state_flags = 0x0;
	priv->reset_generation = 0;

	pthread_mutexattr_init(&mutexattr);
	pthread_mutexattr_setpshared(&mutexattr, PTHREAD_PROCESS_SHARED);

	pthread_mutex_init(&priv->flow_rule_lock, &mutexattr);
	pthread_mutex_init(&priv->nic_ts_lock, &mutexattr);
	pthread_mutex_init(&priv->reset_lock, &mutexattr);
	pthread_mutex_init(&priv->adminq_lock, &mutexattr);

	pthread_mutexattr_destroy(&mutexattr);

	pthread_mutex_init(&process_priv->dev_status_lock, NULL);
	pthread_condattr_init(&condattr);
	pthread_condattr_setclock(&condattr, CLOCK_MONOTONIC);
	pthread_cond_init(&process_priv->dev_status_cond, &condattr);
	pthread_condattr_destroy(&condattr);

	priv->mbuf_timestamp_offset = -1;
	err = gve_init_priv(priv);
	if (err) {
		pthread_cond_destroy(&process_priv->dev_status_cond);
		pthread_mutex_destroy(&process_priv->dev_status_lock);
		pthread_mutex_destroy(&priv->flow_rule_lock);
		pthread_mutex_destroy(&priv->nic_ts_lock);
		pthread_mutex_destroy(&priv->reset_lock);
		pthread_mutex_destroy(&priv->adminq_lock);
		goto free_process_priv;
	}

	if (gve_is_gqi(priv)) {
		eth_dev->dev_ops = &gve_eth_dev_ops;
		gve_set_rx_function(eth_dev);
		gve_set_tx_function(eth_dev);
	} else {
		eth_dev->dev_ops = &gve_eth_dev_ops_dqo;
		gve_set_rx_function_dqo(eth_dev);
		gve_set_tx_function_dqo(eth_dev);
	}

	eth_dev->data->mac_addrs = &priv->dev_addr;

	return 0;

free_process_priv:
	free(eth_dev->process_private);
	eth_dev->process_private = NULL;
	return err;
}

static int
gve_pci_probe(__rte_unused struct rte_pci_driver *pci_drv,
	      struct rte_pci_device *pci_dev)
{
	return rte_eth_dev_pci_generic_probe(pci_dev, sizeof(struct gve_priv), gve_dev_init);
}

static int
gve_pci_remove(struct rte_pci_device *pci_dev)
{
	return rte_eth_dev_pci_generic_remove(pci_dev, gve_dev_close);
}

static const struct rte_pci_id pci_id_gve_map[] = {
	{ RTE_PCI_DEVICE(GOOGLE_VENDOR_ID, GVE_DEV_ID) },
	{ .device_id = 0 },
};

static struct rte_pci_driver rte_gve_pmd = {
	.id_table = pci_id_gve_map,
	.drv_flags = RTE_PCI_DRV_NEED_MAPPING,
	.probe = gve_pci_probe,
	.remove = gve_pci_remove,
};

RTE_PMD_REGISTER_PCI(net_gve, rte_gve_pmd);
RTE_PMD_REGISTER_PCI_TABLE(net_gve, pci_id_gve_map);
RTE_PMD_REGISTER_KMOD_DEP(net_gve, "* igb_uio | vfio-pci | nic_uio");
RTE_LOG_REGISTER_SUFFIX(gve_logtype_driver, driver, NOTICE);
