/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2022-2023 Google LLC
 * Copyright (c) 2022-2023 Intel Corporation
 */


#include "gve_ethdev.h"
#include "base/gve_adminq.h"
#include "rte_mbuf_ptype.h"
#include "rte_atomic.h"

static inline void
gve_completed_buf_list_init(struct gve_rx_queue *rxq)
{
	for (int i = 0; i < rxq->nb_rx_desc; i++)
		rxq->completed_buf_list[i] = -1;

	rxq->completed_buf_list_head = -1;
}

/* Assumes buf_id < nb_rx_desc */
static inline void
gve_completed_buf_list_push(struct gve_rx_queue *rxq, uint16_t buf_id)
{
	rxq->completed_buf_list[buf_id] = rxq->completed_buf_list_head;
	rxq->completed_buf_list_head = buf_id;
}

static inline int16_t
gve_completed_buf_list_pop(struct gve_rx_queue *rxq)
{
	int16_t head = rxq->completed_buf_list_head;
	if (head != -1)
		rxq->completed_buf_list_head = rxq->completed_buf_list[head];

	return head;
}

static inline void
gve_rx_refill_dqo(struct gve_rx_queue *rxq)
{
	volatile struct gve_rx_desc_dqo *rx_buf_desc;
	uint16_t rx_mask = rxq->nb_rx_desc - 1;
	uint16_t next_avail = rxq->bufq_tail;
	struct rte_eth_dev *dev;
	uint16_t nb_refill;
	uint64_t dma_addr;
	rte_iova_t iova;
	int16_t buf_id;
	int diag;
	int i;

	nb_refill = rxq->nb_rx_hold;
	if (nb_refill < rxq->free_thresh)
		return;

	diag = rte_pktmbuf_alloc_bulk(rxq->mpool, rxq->refill_bufs, nb_refill);
	if (unlikely(diag < 0)) {
		rxq->stats.no_mbufs_bulk++;
		rxq->stats.no_mbufs += nb_refill;
		dev = &rte_eth_devices[rxq->port_id];
		dev->data->rx_mbuf_alloc_failed += nb_refill;
		PMD_DRV_DP_LOG(DEBUG,
			       "RX mbuf alloc failed port_id=%u queue_id=%u",
			       rxq->port_id, rxq->queue_id);
		return;
	}

	/* Mbuf allocation succeeded, so refill buffers. */
	for (i = 0; i < nb_refill; i++) {
		rx_buf_desc = &rxq->rx_ring[next_avail];
		buf_id = gve_completed_buf_list_pop(rxq);

		/* Out of buffers. Free remaining mbufs and return. */
		if (unlikely(buf_id == -1)) {
			PMD_DRV_DP_LOG(ERR,
				       "No free entries in sw_ring for port %d, queue %d.",
				       rxq->port_id, rxq->queue_id);
			rte_pktmbuf_free_bulk(rxq->refill_bufs + i,
					      nb_refill - i);
			nb_refill = i;
			break;
		}
		rxq->sw_ring[buf_id] = rxq->refill_bufs[i];
		iova = rte_mbuf_data_iova_default(rxq->refill_bufs[i]);
		dma_addr = rte_cpu_to_le_64(iova);
		rx_buf_desc->buf_id = buf_id;
		rx_buf_desc->header_buf_addr = 0;
		rx_buf_desc->buf_addr = dma_addr;

		next_avail = (next_avail + 1) & rx_mask;
	}

	rxq->nb_rx_hold -= nb_refill;
	rte_write32(next_avail, rxq->qrx_tail);
	rxq->bufq_tail = next_avail;
}

static inline void
gve_parse_csum_ol_flags(struct rte_mbuf *rx_mbuf,
	volatile struct gve_rx_compl_desc_dqo *rx_desc)
{
	if (!rx_desc->l3_l4_processed)
		return;

	if (rx_mbuf->packet_type & RTE_PTYPE_L3_IPV4) {
		if (rx_desc->csum_ip_err)
			rx_mbuf->ol_flags |= RTE_MBUF_F_RX_IP_CKSUM_BAD;
		else
			rx_mbuf->ol_flags |= RTE_MBUF_F_RX_IP_CKSUM_GOOD;
	}

	if (rx_desc->csum_l4_err) {
		rx_mbuf->ol_flags |= RTE_MBUF_F_RX_L4_CKSUM_BAD;
		return;
	}
	if (rx_mbuf->packet_type & RTE_PTYPE_L4_MASK)
		rx_mbuf->ol_flags |= RTE_MBUF_F_RX_L4_CKSUM_GOOD;
}

static inline void
gve_rx_set_mbuf_ptype(struct gve_priv *priv, struct rte_mbuf *rx_mbuf,
		      volatile struct gve_rx_compl_desc_dqo *rx_desc)
{
	struct gve_ptype ptype =
		priv->ptype_lut_dqo->ptypes[rx_desc->packet_type];
	rx_mbuf->packet_type = 0;

	switch (ptype.l3_type) {
	case GVE_L3_TYPE_IPV4:
		rx_mbuf->packet_type |= RTE_PTYPE_L3_IPV4;
		break;
	case GVE_L3_TYPE_IPV6:
		rx_mbuf->packet_type |= RTE_PTYPE_L3_IPV6;
		break;
	default:
		break;
	}

	switch (ptype.l4_type) {
	case GVE_L4_TYPE_TCP:
		rx_mbuf->packet_type |= RTE_PTYPE_L4_TCP;
		break;
	case GVE_L4_TYPE_UDP:
		rx_mbuf->packet_type |= RTE_PTYPE_L4_UDP;
		break;
	case GVE_L4_TYPE_ICMP:
		rx_mbuf->packet_type |= RTE_PTYPE_L4_ICMP;
		break;
	case GVE_L4_TYPE_SCTP:
		rx_mbuf->packet_type |= RTE_PTYPE_L4_SCTP;
		break;
	default:
		break;
	}
}

static inline bool
gve_rx_seg_invalid_dqo(volatile struct gve_rx_compl_desc_dqo *rx_desc,
		       struct gve_rx_queue *rxq, bool is_eop,
		       uint16_t frag_len)
{
	bool is_first_seg = (rxq->ctx.mbuf_head == NULL);
	bool unexpected_multiseg = is_first_seg && !is_eop && !rxq->scatter;
	bool max_segs_exceeded = rxq->ctx.mbuf_head != NULL &&
				 rxq->ctx.mbuf_head->nb_segs >= RTE_MBUF_MAX_NB_SEGS;
	bool len_exceeded = frag_len > rxq->rx_buf_len;

	return rx_desc->rx_error != 0 || unexpected_multiseg ||
	       max_segs_exceeded || len_exceeded;
}

uint16_t
gve_rx_burst_dqo(void *rx_queue, struct rte_mbuf **rx_pkts, uint16_t nb_pkts)
{
	volatile struct gve_rx_compl_desc_dqo *rx_desc;
	struct gve_rx_queue *rxq;
	uint64_t last_sync = 0;
	struct gve_priv *priv;
	struct rte_mbuf *pkt;
	struct rte_mbuf *rxm;
	uint16_t rx_buf_id;
	uint16_t frag_len;
	uint16_t rx_id;
	uint16_t nb_rx;
	uint64_t bytes;
	bool is_eop;

	bytes = 0;
	nb_rx = 0;
	rxq = rx_queue;
	rx_id = rxq->rx_tail;
	priv = rxq->hw;

	if (rxq->timestamp_enabled &&
	    !rte_atomic_load_explicit(&priv->nic_ts_stale,
				      rte_memory_order_acquire)) {
		last_sync =
			rte_atomic_load_explicit(&priv->last_read_nic_timestamp,
						 rte_memory_order_relaxed);
	}

	while (nb_rx < nb_pkts) {
		rx_desc = &rxq->compl_ring[rx_id];

		/* check status */
		if (rx_desc->generation != rxq->cur_gen_bit)
			break;

		rte_io_rmb();

		rx_id++;
		if (rx_id == rxq->nb_rx_desc) {
			rx_id = 0;
			rxq->cur_gen_bit ^= 1;
		}

		rx_buf_id = rte_le_to_cpu_16(rx_desc->buf_id);
		is_eop = rx_desc->end_of_packet != 0;
		frag_len = rte_le_to_cpu_16(rx_desc->packet_len);
		rxm = NULL;

		if (unlikely(rx_buf_id >= rxq->nb_rx_desc)) {
			PMD_DRV_DP_LOG(ERR, "Invalid rx_buf_id %u on queue %u",
				       rx_buf_id, rxq->queue_id);
			if (!rxq->ctx.drop_pkt) {
				rxq->stats.errors++;
				rxq->ctx.drop_pkt = true;
			}
		} else {
			rxm = rxq->sw_ring[rx_buf_id];
			if (unlikely(rxm == NULL)) {
				PMD_DRV_DP_LOG(ERR,
					       "Duplicate rx_buf_id %u on queue %u",
					       rx_buf_id, rxq->queue_id);
				if (!rxq->ctx.drop_pkt) {
					rxq->stats.errors++;
					rxq->ctx.drop_pkt = true;
				}
			} else {
				rxq->sw_ring[rx_buf_id] = NULL;
				gve_completed_buf_list_push(rxq, rx_buf_id);
				rxq->nb_rx_hold++;
			}
		}

		if (!rxq->ctx.drop_pkt &&
		    unlikely(gve_rx_seg_invalid_dqo(rx_desc, rxq, is_eop,
						    frag_len))) {
			rxq->stats.errors++;
			rxq->ctx.drop_pkt = true;
		}

		if (unlikely(rxq->ctx.drop_pkt)) {
			if (rxm != NULL)
				rte_pktmbuf_free(rxm);
			if (rxq->ctx.mbuf_head != NULL) {
				rte_pktmbuf_free(rxq->ctx.mbuf_head);
				rxq->ctx.mbuf_head = NULL;
				rxq->ctx.mbuf_tail = NULL;
			}
			if (is_eop)
				gve_rx_ctx_clear(&rxq->ctx);
			continue;
		}

		rxm->data_len = frag_len;
		if (rxq->ctx.mbuf_head == NULL) {
			rxq->ctx.mbuf_head = rxm;
			rxq->ctx.mbuf_tail = rxm;
			rxm->nb_segs = 1;
			rxm->pkt_len = frag_len;
			rxm->port = rxq->port_id;
		} else {
			rxq->ctx.mbuf_head->nb_segs++;
			rxq->ctx.mbuf_head->pkt_len += frag_len;
			rxq->ctx.mbuf_tail->next = rxm;
			rxq->ctx.mbuf_tail = rxm;
		}

		if (!is_eop)
			continue;

		pkt = rxq->ctx.mbuf_head;
		gve_rx_set_mbuf_ptype(priv, pkt, rx_desc);
		pkt->ol_flags = RTE_MBUF_F_RX_RSS_HASH;
		gve_parse_csum_ol_flags(pkt, rx_desc);
		pkt->hash.rss = rte_le_to_cpu_32(rx_desc->hash);

		if (last_sync != 0 &&
		    (rx_desc->ts_sub_nsecs_low & GVE_DQO_RX_HWTSTAMP_VALID) &&
		    priv->mbuf_timestamp_offset >= 0) {
			uint32_t ts = rte_le_to_cpu_32(rx_desc->ts);
			uint64_t full_ts = gve_reconstruct_ts(last_sync, ts);

			*RTE_MBUF_DYNFIELD(pkt, priv->mbuf_timestamp_offset,
					   uint64_t *) = full_ts;
			pkt->ol_flags |= priv->mbuf_timestamp_mask;
		}

		rx_pkts[nb_rx++] = pkt;
		bytes += pkt->pkt_len;
		gve_rx_ctx_clear(&rxq->ctx);
	}

	rxq->rx_tail = rx_id;
	if (nb_rx > 0) {
		rxq->stats.packets += nb_rx;
		rxq->stats.bytes += bytes;
	}
	gve_rx_refill_dqo(rxq);

	return nb_rx;
}

static inline void
gve_release_rxq_mbufs_dqo(struct gve_rx_queue *rxq)
{
	uint16_t i;

	for (i = 0; i < rxq->nb_rx_desc; i++) {
		if (rxq->sw_ring[i]) {
			rte_pktmbuf_free_seg(rxq->sw_ring[i]);
			rxq->sw_ring[i] = NULL;
		}
	}

	if (rxq->ctx.mbuf_head != NULL)
		rte_pktmbuf_free(rxq->ctx.mbuf_head);
	gve_rx_ctx_clear(&rxq->ctx);

	rxq->nb_avail = rxq->nb_rx_desc;
}

void
gve_rx_queue_release_internal_dqo(struct gve_rx_queue *q)
{
	if (q == NULL)
		return;

	gve_release_rxq_mbufs_dqo(q);
	rte_free(q->sw_ring);
	rte_free(q->completed_buf_list);
	rte_free(q->refill_bufs);
	rte_memzone_free(q->compl_ring_mz);
	rte_memzone_free(q->mz);
	rte_memzone_free(q->qres_mz);
	q->qres = NULL;
	rte_free(q);
}

void
gve_rx_queue_release_dqo(struct rte_eth_dev *dev, uint16_t qid)
{
	struct gve_rx_queue *q = dev->data->rx_queues[qid];
	struct gve_priv *priv = dev->data->dev_private;

	if (q == NULL)
		return;

	if (priv->rxq_configs)
		priv->rxq_configs[qid].allocated = false;

	gve_rx_queue_release_internal_dqo(q);
	dev->data->rx_queues[qid] = NULL;
}

static void
gve_reset_rx_ring_state_dqo(struct gve_rx_queue *rxq)
{
	struct rte_mbuf **sw_ring;
	uint32_t size, i;

	if (rxq == NULL) {
		PMD_DRV_LOG(ERR, "pointer to rxq is NULL");
		return;
	}

	size = rxq->nb_rx_desc * sizeof(struct gve_rx_desc_dqo);
	for (i = 0; i < size; i++)
		((volatile char *)rxq->rx_ring)[i] = 0;

	size = rxq->nb_rx_desc * sizeof(struct gve_rx_compl_desc_dqo);
	for (i = 0; i < size; i++)
		((volatile char *)rxq->compl_ring)[i] = 0;

	sw_ring = rxq->sw_ring;
	for (i = 0; i < rxq->nb_rx_desc; i++)
		sw_ring[i] = NULL;

	gve_completed_buf_list_init(rxq);

	rxq->bufq_tail = 0;
	rxq->nb_rx_hold = rxq->nb_rx_desc - 1;

	rxq->rx_tail = 0;
	rxq->cur_gen_bit = 1;
	gve_rx_ctx_clear(&rxq->ctx);
}

static uint16_t
gve_rx_buf_len_dqo(struct rte_mempool *pool)
{
	uint32_t mbuf_len =
		rte_pktmbuf_data_room_size(pool) - RTE_PKTMBUF_HEADROOM;

	return RTE_MIN((uint16_t)GVE_RX_MAX_BUF_SIZE_DQO,
		       RTE_ALIGN_FLOOR(mbuf_len, GVE_RX_BUF_ALIGN_DQO));
}

int
gve_rx_queue_setup_internal_dqo(struct rte_eth_dev *dev, uint16_t queue_id,
				uint16_t nb_desc, unsigned int socket_id,
				const struct rte_eth_rxconf *conf,
				struct rte_mempool *pool,
				struct gve_rx_queue **rxq_out)
{
	struct gve_priv *hw = dev->data->dev_private;
	uint32_t gen = hw->reset_generation & 0x1;
	char ring_name[RTE_MEMZONE_NAMESIZE];
	const struct rte_memzone *mz;
	struct gve_rx_queue *rxq;
	uint16_t free_thresh;
	uint16_t rx_buf_len;
	uint64_t offloads;
	int err = 0;

	/* Ring size is required to be a power of two. */
	if (!rte_is_power_of_2(nb_desc)) {
		PMD_DRV_LOG(ERR, "Invalid ring size %u. GVE ring size must be a power of 2.",
			    nb_desc);
		return -EINVAL;
	}

	/* Without Rx scatter enabled, each DQO Rx buffer must fit the
	 * configured port MTU. Larger frames delivered by the device are
	 * dropped in the Rx datapath.
	 */
	offloads = dev->data->dev_conf.rxmode.offloads | conf->offloads;
	rx_buf_len = gve_rx_buf_len_dqo(pool);
	if (!(offloads & RTE_ETH_RX_OFFLOAD_SCATTER) &&
	    gve_rx_dqo_needs_scatter(dev->data->mtu, rx_buf_len)) {
		PMD_DRV_LOG(ERR,
			    "MTU %u needs Rx scatter with %u byte Rx buffers",
			    dev->data->mtu, rx_buf_len);
		return -EINVAL;
	}

	/* Allocate the RX queue data structure. */
	rxq = rte_zmalloc_socket("gve rxq",
				 sizeof(struct gve_rx_queue),
				 RTE_CACHE_LINE_SIZE,
				 socket_id);
	if (rxq == NULL) {
		PMD_DRV_LOG(ERR, "Failed to allocate memory for rx queue structure");
		return -ENOMEM;
	}

	/* Setup hardware timestamping if enabled */
	if (offloads & RTE_ETH_RX_OFFLOAD_TIMESTAMP)
		rxq->timestamp_enabled = true;

	/* check free_thresh here */
	free_thresh = conf->rx_free_thresh ?
			conf->rx_free_thresh : GVE_DEFAULT_RX_FREE_THRESH;
	if (free_thresh >= nb_desc) {
		PMD_DRV_LOG(ERR, "rx_free_thresh (%u) must be less than nb_desc (%u).",
			    free_thresh, nb_desc);
		err = -EINVAL;
		goto free_rxq;
	}

	rxq->nb_rx_desc = nb_desc;
	rxq->free_thresh = free_thresh;
	rxq->queue_id = queue_id;
	rxq->port_id = dev->data->port_id;
	rxq->ntfy_id = hw->num_ntfy_blks / 2 + queue_id;
	rxq->scatter = !!(offloads & RTE_ETH_RX_OFFLOAD_SCATTER);
	if (rxq->scatter)
		dev->data->scattered_rx = 1;

	rxq->mpool = pool;
	rxq->hw = hw;
	rxq->ntfy_addr = &hw->db_bar[rte_be_to_cpu_32(hw->irq_dbs[rxq->ntfy_id].id)];
	rxq->rx_buf_len = rx_buf_len;

	/* Allocate software ring */
	rxq->sw_ring = rte_zmalloc_socket("gve rx sw ring",
					  nb_desc * sizeof(struct rte_mbuf *),
					  RTE_CACHE_LINE_SIZE, socket_id);
	if (rxq->sw_ring == NULL) {
		PMD_DRV_LOG(ERR, "Failed to allocate memory for SW RX ring");
		err = -ENOMEM;
		goto free_rxq;
	}

	/* Allocate completed bufs list */
	rxq->completed_buf_list = rte_zmalloc_socket("gve completed buf list",
		nb_desc * sizeof(*rxq->completed_buf_list), RTE_CACHE_LINE_SIZE,
		socket_id);
	if (rxq->completed_buf_list == NULL) {
		PMD_DRV_LOG(ERR, "Failed to allocate completed buffer list.");
		err = -ENOMEM;
		goto free_rxq_sw_ring;
	}

	/* Allocate buffer for reallocating mbufs */
	rxq->refill_bufs = rte_zmalloc_socket("gve rx refill bufs",
		nb_desc * sizeof(*rxq->refill_bufs), RTE_CACHE_LINE_SIZE,
		socket_id);
	if (rxq->refill_bufs == NULL) {
		PMD_DRV_LOG(ERR, "Failed to allocate rx refill bufs.");
		err = -ENOMEM;
		goto free_rxq_completed_buf_list;
	}

	/* Allocate RX buffer queue */
	snprintf(ring_name, sizeof(ring_name), "rx_ring_g%u", gen);
	mz = rte_eth_dma_zone_reserve(dev, ring_name, queue_id,
				      nb_desc * sizeof(struct gve_rx_desc_dqo),
				      PAGE_SIZE, socket_id);
	if (mz == NULL) {
		PMD_DRV_LOG(ERR, "Failed to reserve DMA memory for RX buffer queue");
		err = -ENOMEM;
		goto free_rxq_refill_bufs;
	}
	rxq->rx_ring = (struct gve_rx_desc_dqo *)mz->addr;
	rxq->rx_ring_phys_addr = mz->iova;
	rxq->mz = mz;

	/* Allocate RX completion queue */
	snprintf(ring_name, sizeof(ring_name), "rxc_g%u", gen);
	mz = rte_eth_dma_zone_reserve(dev, ring_name, queue_id,
				      nb_desc * sizeof(struct gve_rx_compl_desc_dqo),
				      PAGE_SIZE, socket_id);
	if (mz == NULL) {
		PMD_DRV_LOG(ERR, "Failed to reserve DMA memory for RX completion queue");
		err = -ENOMEM;
		goto free_rxq_mz;
	}
	/* Zero all the descriptors in the ring */
	memset(mz->addr, 0, nb_desc * sizeof(struct gve_rx_compl_desc_dqo));
	rxq->compl_ring = (struct gve_rx_compl_desc_dqo *)mz->addr;
	rxq->compl_ring_phys_addr = mz->iova;
	rxq->compl_ring_mz = mz;

	snprintf(ring_name, sizeof(ring_name), "rxq_res_g%u", gen);
	mz = rte_eth_dma_zone_reserve(dev, ring_name, queue_id,
				      sizeof(struct gve_queue_resources),
				      PAGE_SIZE, socket_id);
	if (mz == NULL) {
		PMD_DRV_LOG(ERR, "Failed to reserve DMA memory for RX resource");
		err = -ENOMEM;
		goto free_rxq_cq_mz;
	}
	rxq->qres = (struct gve_queue_resources *)mz->addr;
	rxq->qres_mz = mz;

	gve_reset_rx_ring_state_dqo(rxq);

	*rxq_out = rxq;
	return 0;

free_rxq_cq_mz:
	rte_memzone_free(rxq->compl_ring_mz);
free_rxq_mz:
	rte_memzone_free(rxq->mz);
free_rxq_refill_bufs:
	rte_free(rxq->refill_bufs);
free_rxq_completed_buf_list:
	rte_free(rxq->completed_buf_list);
free_rxq_sw_ring:
	rte_free(rxq->sw_ring);
free_rxq:
	rte_free(rxq);
	return err;
}

int
gve_rx_queue_setup_dqo(struct rte_eth_dev *dev, uint16_t queue_id,
		       uint16_t nb_desc, unsigned int socket_id,
		       const struct rte_eth_rxconf *conf,
		       struct rte_mempool *pool)
{
	struct gve_priv *hw = dev->data->dev_private;
	struct gve_rx_queue *rxq;
	int err;

	/* Free memory if needed */
	if (dev->data->rx_queues[queue_id]) {
		gve_rx_queue_release_dqo(dev, queue_id);
		dev->data->rx_queues[queue_id] = NULL;
	}

	err = gve_rx_queue_setup_internal_dqo(dev, queue_id, nb_desc, socket_id,
					      conf, pool, &rxq);
	if (err != 0)
		return err;

	if (hw->rxq_configs) {
		hw->rxq_configs[queue_id].nb_descriptors = nb_desc;
		hw->rxq_configs[queue_id].socket_id = socket_id;
		hw->rxq_configs[queue_id].conf = *conf;
		hw->rxq_configs[queue_id].mb_pool = pool;
		hw->rxq_configs[queue_id].allocated = true;
	}

	dev->data->rx_queues[queue_id] = rxq;

	return 0;
}

static int
gve_rxq_mbufs_alloc_dqo(struct gve_rx_queue *rxq)
{
	struct rte_mbuf *nmb;
	uint16_t rx_mask;
	uint16_t i;
	int diag;

	rx_mask = rxq->nb_rx_desc - 1;
	diag = rte_pktmbuf_alloc_bulk(rxq->mpool, &rxq->sw_ring[0],
				      rx_mask);
	if (diag < 0) {
		rxq->stats.no_mbufs_bulk++;
		for (i = 0; i < rx_mask; i++) {
			nmb = rte_pktmbuf_alloc(rxq->mpool);
			if (!nmb) {
				rxq->stats.no_mbufs++;
				gve_release_rxq_mbufs_dqo(rxq);
				return -ENOMEM;
			}
			rxq->sw_ring[i] = nmb;
		}
	}

	for (i = 0; i < rx_mask; i++) {
		nmb = rxq->sw_ring[i];
		rxq->rx_ring[i].buf_addr = rte_cpu_to_le_64(rte_mbuf_data_iova_default(nmb));
		rxq->rx_ring[i].buf_id = rte_cpu_to_le_16(i);
	}
	rxq->rx_ring[rx_mask].buf_id = rte_cpu_to_le_16(rx_mask);

	rxq->nb_rx_hold = 0;
	rxq->bufq_tail = rx_mask;

	rte_write32(rxq->bufq_tail, rxq->qrx_tail);

	return 0;
}

int
gve_rx_queue_start_dqo(struct rte_eth_dev *dev, uint16_t rx_queue_id)
{
	struct gve_priv *hw = dev->data->dev_private;
	struct gve_rx_queue *rxq;
	int ret;

	if (rx_queue_id >= dev->data->nb_rx_queues)
		return -EINVAL;

	rxq = dev->data->rx_queues[rx_queue_id];

	rxq->qrx_tail = &hw->db_bar[rte_be_to_cpu_32(rxq->qres->db_index)];

	rte_write32(rte_cpu_to_le_32(GVE_NO_INT_MODE_DQO |
				     GVE_ITR_NO_UPDATE_DQO),
		    rxq->ntfy_addr);

	ret = gve_rxq_mbufs_alloc_dqo(rxq);
	if (ret != 0) {
		PMD_DRV_LOG(ERR, "Failed to alloc Rx queue mbuf");
		return ret;
	}

	dev->data->rx_queue_state[rx_queue_id] = RTE_ETH_QUEUE_STATE_STARTED;

	return 0;
}

int
gve_rx_queue_stop_dqo(struct rte_eth_dev *dev, uint16_t rx_queue_id)
{
	struct gve_rx_queue *rxq;

	if (rx_queue_id >= dev->data->nb_rx_queues)
		return -EINVAL;

	rxq = dev->data->rx_queues[rx_queue_id];
	if (rxq == NULL)
		return 0;

	gve_release_rxq_mbufs_dqo(rxq);
	gve_reset_rx_ring_state_dqo(rxq);

	dev->data->rx_queue_state[rx_queue_id] = RTE_ETH_QUEUE_STATE_STOPPED;

	return 0;
}

void
gve_stop_rx_queues_dqo(struct rte_eth_dev *dev)
{
	struct gve_process_private *process_priv = dev->process_private;
	struct gve_priv *hw = dev->data->dev_private;
	uint16_t i;
	int err;

	if (gve_get_admin_queue_ok(hw)) {
		err = process_priv->ctrl_ops->destroy_rx_queues(hw,
								dev->data->nb_rx_queues);
		if (err != 0)
			PMD_DRV_LOG(WARNING, "failed to destroy rxqs");
	}

	for (i = 0; i < dev->data->nb_rx_queues; i++)
		if (gve_rx_queue_stop_dqo(dev, i) != 0)
			PMD_DRV_LOG(WARNING, "Fail to stop Rx queue %d", i);
}

void
gve_set_rx_function_dqo(struct rte_eth_dev *dev)
{
	dev->rx_pkt_burst = gve_rx_burst_dqo;
}
