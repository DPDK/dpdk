/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(C) 2022 Intel Corporation
 */

#ifndef _GVE_ETHDEV_H_
#define _GVE_ETHDEV_H_

#include <ethdev_driver.h>
#include <ethdev_pci.h>
#include <rte_ether.h>
#include <rte_pci.h>
#include <pthread.h>
#include <rte_bitmap.h>
#include <rte_memzone.h>
#include <rte_thread.h>

#include "base/gve.h"

/* TODO: this is a workaround to ensure that Tx complq is enough */
#define DQO_TX_MULTIPLIER 4

#define GVE_DEFAULT_MAX_RING_SIZE	1024
#define GVE_MAX_RING_SIZE_GQ_QPL	2048
#define GVE_DEFAULT_MIN_RX_RING_SIZE	512
#define GVE_DEFAULT_MIN_TX_RING_SIZE	256

#define GVE_DEFAULT_RX_FREE_THRESH	64
#define GVE_DEFAULT_TX_FREE_THRESH	32
#define GVE_DEFAULT_TX_RS_THRESH	32
#define GVE_TX_MAX_FREE_SZ		512

#define GVE_RX_BUF_ALIGN_DQO		128
#define GVE_RX_MIN_BUF_SIZE_DQO		1024
#define GVE_RX_MAX_BUF_SIZE_DQO		((16 * 1024) - GVE_RX_BUF_ALIGN_DQO)
#define GVE_MAX_QUEUE_SIZE_DQO		4096

#define GVE_RX_BUF_ALIGN_GQI		2048
#define GVE_RX_MIN_BUF_SIZE_GQI		2048
#define GVE_RX_MAX_BUF_SIZE_GQI		4096

#define ZOMBIE_QUEUE_TTL_S		5

#define GVE_RSS_HASH_KEY_SIZE 40
#define GVE_RSS_INDIR_SIZE 128

#define GVE_NIC_CLOCK_READ_PERIOD_MS 250
#define GVE_NIC_CLOCK_READ_MAX_FAILS 7

#define GVE_TX_CKSUM_OFFLOAD_MASK (		\
		RTE_MBUF_F_TX_L4_MASK  |	\
		RTE_MBUF_F_TX_TCP_SEG)

#define GVE_TX_CKSUM_OFFLOAD_MASK_DQO (		\
		GVE_TX_CKSUM_OFFLOAD_MASK |	\
		RTE_MBUF_F_TX_IP_CKSUM)

#define GVE_RTE_RSS_OFFLOAD_ALL (	\
	RTE_ETH_RSS_IPV4 |		\
	RTE_ETH_RSS_NONFRAG_IPV4_TCP |	\
	RTE_ETH_RSS_IPV6 |		\
	RTE_ETH_RSS_IPV6_EX |		\
	RTE_ETH_RSS_NONFRAG_IPV6_TCP |	\
	RTE_ETH_RSS_IPV6_TCP_EX |	\
	RTE_ETH_RSS_NONFRAG_IPV4_UDP |	\
	RTE_ETH_RSS_NONFRAG_IPV6_UDP |	\
	RTE_ETH_RSS_IPV6_UDP_EX)

#define GVE_DEV_POLL_INTERVAL_MS 100

/* A list of pages registered with the device during setup and used by a queue
 * as buffers
 */
struct gve_queue_page_list {
	uint32_t id; /* unique id */
	uint32_t num_entries;
	dma_addr_t *page_buses; /* the dma addrs of the pages */
	union {
		const struct rte_memzone *mz; /* memzone allocated for TX queue */
		void **qpl_bufs; /* RX qpl-buffer list allocated using malloc*/
	};
	bool registered; /* the device holds a registration for this list */
};

/* A TX desc ring entry */
union gve_tx_desc {
	struct gve_tx_pkt_desc pkt; /* first desc for a packet */
	struct gve_tx_seg_desc seg; /* subsequent descs for a packet */
};

/* Tx desc for DQO format */
union gve_tx_desc_dqo {
	struct gve_tx_pkt_desc_dqo pkt;
	struct gve_tx_tso_context_desc_dqo tso_ctx;
	struct gve_tx_general_context_desc_dqo general_ctx;
};

/* Offload features */
union gve_tx_offload {
	uint64_t data;
	struct {
		uint64_t l2_len:7; /* L2 (MAC) Header Length. */
		uint64_t l3_len:9; /* L3 (IP) Header Length. */
		uint64_t l4_len:8; /* L4 Header Length. */
		uint64_t tso_segsz:16; /* TCP TSO segment size */
		/* uint64_t unused : 24; */
	};
};

struct gve_tx_iovec {
	uint32_t iov_base; /* offset in fifo */
	uint32_t iov_len;
};

struct gve_tx_stats {
	uint64_t packets;
	uint64_t bytes;
	uint64_t errors;
	uint64_t too_many_descs;
	uint64_t invalid_mbufs;
	uint64_t invalid_pkts;
};

struct gve_rx_stats {
	uint64_t packets;
	uint64_t bytes;
	uint64_t errors;
	uint64_t no_mbufs;
	uint64_t no_mbufs_bulk;
	uint64_t imissed;
};

struct gve_xstats_name_offset {
	char name[RTE_ETH_XSTATS_NAME_SIZE];
	unsigned int offset;
};

struct gve_tx_pkt {
	struct rte_mbuf *mbuf;
	int16_t next_avail_pkt; /* Entry in software ring for next free packet slot */
};

struct gve_tx_queue {
	volatile union gve_tx_desc *tx_desc_ring;
	const struct rte_memzone *mz;
	uint64_t tx_ring_phys_addr;
	union {
		struct rte_mbuf **sw_ring;
		struct gve_tx_pkt *pkt_ring_dqo;
	};
	volatile rte_be32_t *qtx_tail;
	volatile rte_be32_t *qtx_head;

	uint32_t tx_tail;
	uint16_t nb_tx_desc;
	uint16_t nb_complq_desc;
	uint16_t nb_free;
	uint16_t nb_used;
	uint32_t next_to_clean;
	uint16_t free_thresh;
	uint16_t rs_thresh;

	/* Only valid for DQO_QPL queue format */
	uint16_t sw_tail;
	uint16_t sw_ntc;
	uint16_t sw_nb_free;
	uint32_t fifo_size;
	uint32_t fifo_head;
	uint32_t fifo_avail;
	uint64_t fifo_base;
	struct gve_queue_page_list *qpl;
	struct gve_tx_iovec *iov_ring;

	/* stats items */
	struct gve_tx_stats stats;

	uint16_t port_id;
	uint16_t queue_id;

	uint16_t ntfy_id;
	volatile rte_be32_t *ntfy_addr;

	struct gve_priv *hw;
	const struct rte_memzone *qres_mz;
	struct gve_queue_resources *qres;

	/* newly added for DQO */
	volatile union gve_tx_desc_dqo *tx_ring;
	struct gve_tx_compl_desc *compl_ring;

	/* List of free completion tags that map into sw_ring. */
	int16_t free_compl_tags_head;
	uint16_t num_free_compl_tags;

	const struct rte_memzone *compl_ring_mz;
	uint64_t compl_ring_phys_addr;
	uint32_t complq_tail;
	uint16_t sw_size;
	uint8_t cur_gen_bit;
	uint32_t last_desc_cleaned;
	uint16_t last_re_idx;

	/* Only valid for DQO_RDA queue format */
	struct gve_tx_queue *complq;

	uint8_t is_gqi_qpl;

	/* For handling deferred freeing after device reset */
	uint64_t zombie_retire_time;
};

struct gve_rx_ctx {
	struct rte_mbuf *mbuf_head;
	struct rte_mbuf *mbuf_tail;
	uint16_t total_frags;
	bool drop_pkt;
};

static inline void
gve_rx_ctx_clear(struct gve_rx_ctx *ctx)
{
	ctx->mbuf_head = NULL;
	ctx->mbuf_tail = NULL;
	ctx->total_frags = 0;
	ctx->drop_pkt = false;
}

struct gve_rx_queue {
	volatile struct gve_rx_desc *rx_desc_ring;
	volatile union gve_rx_data_slot *rx_data_ring;
	const struct rte_memzone *mz;
	const struct rte_memzone *data_mz;
	uint64_t rx_ring_phys_addr;
	struct rte_mbuf **sw_ring;
	struct rte_mempool *mpool;
	struct gve_rx_ctx ctx;

	uint16_t rx_tail;
	uint16_t nb_rx_desc;
	uint16_t expected_seqno; /* the next expected seqno */
	uint16_t free_thresh;
	uint16_t nb_rx_hold;
	uint32_t next_avail;
	uint32_t nb_avail;

	volatile rte_be32_t *qrx_tail;
	volatile rte_be32_t *ntfy_addr;

	/* only valid for GQI_QPL queue format */
	struct gve_queue_page_list *qpl;

	/* stats items */
	struct gve_rx_stats stats;

	struct gve_priv *hw;
	const struct rte_memzone *qres_mz;
	struct gve_queue_resources *qres;

	uint16_t port_id;
	uint16_t queue_id;
	uint16_t ntfy_id;
	uint16_t rx_buf_len;

	/* newly added for DQO */
	volatile struct gve_rx_desc_dqo *rx_ring;
	struct gve_rx_compl_desc_dqo *compl_ring;
	const struct rte_memzone *compl_ring_mz;
	uint64_t compl_ring_phys_addr;
	uint8_t cur_gen_bit;
	uint16_t bufq_tail;

	/* List of buffers which are known to be completed by the hardware. */
	int16_t *completed_buf_list;
	int16_t completed_buf_list_head;

	/* Only valid for DQO_RDA queue format */
	struct gve_rx_queue *bufq;
	struct rte_mbuf **refill_bufs;

	uint8_t is_gqi_qpl;
	/* the port enabled RTE_ETH_RX_OFFLOAD_SCATTER */
	bool scatter;
	bool timestamp_enabled;

	/* For handling deferred freeing after device reset */
	uint64_t zombie_retire_time;
};

struct gve_flow {
	uint32_t rule_id;
	TAILQ_ENTRY(gve_flow) list_handle;
};

extern const struct rte_flow_ops gve_flow_ops;

struct gve_priv;
struct gve_flow_rule_params;

enum gve_dev_clk_type {
	GVE_DEV_CLK_UNSUPPORTED = 0,
	GVE_DEV_CLK_CMD,
};

struct gve_rxq_config {
	uint16_t nb_descriptors;
	unsigned int socket_id;
	struct rte_eth_rxconf conf;
	struct rte_mempool *mb_pool;
	bool allocated;
};

struct gve_txq_config {
	uint16_t nb_descriptors;
	unsigned int socket_id;
	struct rte_eth_txconf conf;
	bool allocated;
};

struct gve_ctrl_ops {
	int (*init_ctrl_plane)(struct gve_priv *priv);
	void (*free_ctrl_plane)(struct gve_priv *priv);
	bool (*check_device_needs_reset)(struct gve_priv *priv);
	int (*get_device_properties)(struct gve_priv *priv);
	int (*get_ptype_map)(struct gve_priv *priv);
	int (*get_interrupt_dbs)(struct gve_priv *priv);
	int (*create_tx_queues)(struct gve_priv *priv, uint32_t num_queues);
	int (*destroy_tx_queues)(struct gve_priv *priv, uint32_t num_queues);
	int (*create_rx_queues)(struct gve_priv *priv, uint32_t num_queues);
	int (*destroy_rx_queues)(struct gve_priv *priv, uint32_t num_queues);
	int (*report_link_speed)(struct gve_priv *priv);
	int (*configure_rss)(struct gve_priv *priv,
			     struct gve_rss_config *rss_conf);
	int (*add_flow_rule)(struct gve_priv *priv,
			     struct gve_flow_rule_params *rule, uint32_t loc);
	int (*del_flow_rule)(struct gve_priv *priv, uint32_t loc);
	int (*reset_flow_rules)(struct gve_priv *priv);
	int (*free_db_resources)(struct gve_priv *priv);
	int (*setup_stats_report)(struct gve_priv *priv,
				 uint64_t stats_report_len,
				 dma_addr_t stats_report_addr,
				 uint64_t interval_ms);
	int (*report_nic_timestamp)(struct gve_priv *priv, dma_addr_t dma_addr);
	int (*set_mtu)(struct gve_priv *priv, uint64_t mtu);
	int (*register_page_list)(struct gve_priv *priv,
				  struct gve_queue_page_list *qpl);
	int (*unregister_page_list)(struct gve_priv *priv,
				    uint32_t page_list_id);

	/* Optional, may be NULL. Callers must check before use. */
	int (*query_rss)(struct gve_priv *priv);
};

struct gve_process_private {
	const struct gve_ctrl_ops *ctrl_ops;

	/* Primary-process device status polling thread */
	rte_thread_t dev_status_thread;
	pthread_mutex_t dev_status_lock;
	pthread_cond_t dev_status_cond;
	bool dev_status_thread_started;
	bool dev_status_poller_run;
};

struct gve_priv {
	struct gve_irq_db *irq_dbs; /* array of num_ntfy_blks */
	const struct rte_memzone *irq_dbs_mz;
	uint32_t mgmt_msix_idx;
	rte_be32_t *cnt_array; /* array of num_event_counters */
	const struct rte_memzone *cnt_array_mz;

	uint16_t num_event_counters;

	/* TX ring size default and limits. */
	uint16_t default_tx_desc_cnt;
	uint16_t max_tx_desc_cnt;
	uint16_t min_tx_desc_cnt;

	/* RX ring size default and limits. */
	uint16_t default_rx_desc_cnt;
	uint16_t max_rx_desc_cnt;
	uint16_t min_rx_desc_cnt;

	uint16_t tx_pages_per_qpl;

	/* Only valid for DQO_RDA queue format */
	uint16_t tx_compq_size; /* tx completion queue size */
	uint16_t rx_bufq_size; /* rx buff queue size */

	uint64_t max_registered_pages;
	uint64_t num_registered_pages; /* num pages registered with NIC */
	uint16_t default_tx_num_queues; /* default num tx queues to set up */
	uint16_t default_rx_num_queues; /* default num rx queues to set up */
	enum gve_queue_format queue_format; /* see enum gve_queue_format */

	uint16_t max_nb_txq;
	uint16_t max_nb_rxq;
	uint32_t num_ntfy_blks; /* spilt between TX and RX so must be even */

	struct gve_rxq_config *rxq_configs;
	struct gve_txq_config *txq_configs;
	uint32_t reset_generation;

	struct gve_rx_queue **zombie_rx_queues;
	struct gve_tx_queue **zombie_tx_queues;

	pthread_mutex_t reset_lock;

	struct gve_registers __iomem *reg_bar0; /* see gve_register.h */
	rte_be32_t __iomem *db_bar; /* "array" of doorbells */
	struct rte_pci_device *pci_dev;
	uint16_t port_id;

	/* Admin queue - see gve_adminq.h*/
	union gve_adminq_command *adminq;
	struct gve_dma_mem adminq_dma_mem;
	uint32_t adminq_mask; /* masks prod_cnt to adminq size */
	uint32_t adminq_prod_cnt; /* free-running count of AQ cmds executed */
	uint32_t adminq_cmd_fail; /* free-running count of AQ cmds failed */
	uint32_t adminq_timeouts; /* free-running count of AQ cmds timeouts */
	/* free-running count of per AQ cmd executed */
	uint32_t adminq_describe_device_cnt;
	uint32_t adminq_cfg_device_resources_cnt;
	uint32_t adminq_register_page_list_cnt;
	uint32_t adminq_unregister_page_list_cnt;
	uint32_t adminq_create_tx_queue_cnt;
	uint32_t adminq_create_rx_queue_cnt;
	uint32_t adminq_destroy_tx_queue_cnt;
	uint32_t adminq_destroy_rx_queue_cnt;
	uint32_t adminq_dcfg_device_resources_cnt;
	uint32_t adminq_cfg_rss_cnt;
	uint32_t adminq_set_driver_parameter_cnt;
	uint32_t adminq_report_stats_cnt;
	uint32_t adminq_report_link_speed_cnt;
	uint32_t adminq_get_ptype_map_cnt;
	uint32_t adminq_verify_driver_compatibility_cnt;
	uint32_t adminq_cfg_flow_rule_cnt;
	uint32_t adminq_report_nic_timestamp_cnt;
	volatile uint32_t state_flags;

	/* Gvnic device link speed from hypervisor. */
	uint64_t link_speed;

	uint16_t max_mtu;
	struct rte_ether_addr dev_addr; /* mac address */

	struct gve_tx_queue **txqs;
	struct gve_rx_queue **rxqs;

	pthread_mutex_t adminq_lock; /* Protects AdminQ commands, setup and teardown */
	uint32_t stats_report_len;
	const struct rte_memzone *stats_report_mem;
	uint16_t stats_start_idx; /* start index of array of stats written by NIC */
	uint16_t stats_end_idx; /* end index of array of stats written by NIC */

	struct gve_rss_config rss_config;
	bool rss_cache_dirty;
	struct gve_ptype_lut *ptype_lut_dqo;

	/* Flow rule management */
	uint32_t max_flow_rules;
	uint32_t flow_rule_bmp_size;
	struct rte_bitmap *avail_flow_rule_bmp; /* Tracks available rule IDs (1 = available) */
	void *avail_flow_rule_bmp_mem; /* Backing memory for the bitmap */
	pthread_mutex_t flow_rule_lock; /* Lock for bitmap and tailq access */
	TAILQ_HEAD(, gve_flow) active_flows;

	/* HW Timestamping Fields */
	enum gve_dev_clk_type clk_read_type;
	const struct rte_memzone *nic_ts_report_mz;
	struct gve_nic_ts_report *nic_ts_report;
	pthread_mutex_t nic_ts_lock;
	RTE_ATOMIC(uint64_t) last_read_nic_timestamp;
	RTE_ATOMIC(uint32_t) nic_ts_read_fails;
	RTE_ATOMIC(uint8_t) nic_ts_stale;
	rte_thread_t nic_ts_thread_id;
	RTE_ATOMIC(uint8_t) nic_ts_thread_should_stop;

	int mbuf_timestamp_offset;
	uint64_t mbuf_timestamp_mask;
};

/* Expand the hardware timestamp to the full 64 bits of width.
 *
 * This algorithm works by using the passed hardware timestamp to generate a
 * diff relative to the last read of the nic clock. This diff can be positive or
 * negative, as it is possible that we have read the clock more recently than
 * the hardware has received this packet. To detect this, we use the high bit of
 * the diff, and assume that the read is more recent if the high bit is set. In
 * this case we invert the process.
 *
 * Note that this means if the time delta between packet reception and the last
 * clock read is greater than ~2 seconds, this will provide invalid results.
 */
static inline uint64_t
gve_reconstruct_ts(uint64_t last_sync, uint32_t ts)
{
	uint32_t low = (uint32_t)last_sync;
	int32_t diff = (int32_t)(ts - low);

	return last_sync + diff;
}

static inline bool
gve_is_gqi(struct gve_priv *priv)
{
	return priv->queue_format == GVE_GQI_RDA_FORMAT ||
		priv->queue_format == GVE_GQI_QPL_FORMAT;
}

/* GQI places GVE_RX_PAD bytes ahead of the frame in its first Rx buffer
 * and chains the rest of a larger frame into further buffers.
 */
static inline bool
gve_rx_gqi_needs_scatter(uint16_t mtu, uint16_t rx_buf_len)
{
	return (uint32_t)mtu + RTE_ETHER_HDR_LEN + GVE_RX_PAD > rx_buf_len;
}

static inline bool
gve_rx_dqo_needs_scatter(uint16_t mtu, uint16_t rx_buf_len)
{
	return (uint32_t)mtu + RTE_ETHER_HDR_LEN > rx_buf_len;
}

static inline bool
gve_get_admin_queue_ok(struct gve_priv *priv)
{
	return !!rte_bit_relaxed_get32(GVE_PRIV_FLAGS_ADMIN_QUEUE_OK,
				       &priv->state_flags);
}

static inline void
gve_set_admin_queue_ok(struct gve_priv *priv)
{
	rte_bit_relaxed_set32(GVE_PRIV_FLAGS_ADMIN_QUEUE_OK,
			      &priv->state_flags);
}

static inline void
gve_clear_admin_queue_ok(struct gve_priv *priv)
{
	rte_bit_relaxed_clear32(GVE_PRIV_FLAGS_ADMIN_QUEUE_OK,
				&priv->state_flags);
}

static inline bool
gve_get_device_resources_ok(struct gve_priv *priv)
{
	return !!rte_bit_relaxed_get32(GVE_PRIV_FLAGS_DEVICE_RESOURCES_OK,
				       &priv->state_flags);
}

static inline void
gve_set_device_resources_ok(struct gve_priv *priv)
{
	rte_bit_relaxed_set32(GVE_PRIV_FLAGS_DEVICE_RESOURCES_OK,
			      &priv->state_flags);
}

static inline void
gve_clear_device_resources_ok(struct gve_priv *priv)
{
	rte_bit_relaxed_clear32(GVE_PRIV_FLAGS_DEVICE_RESOURCES_OK,
				&priv->state_flags);
}

static inline bool
gve_get_device_rings_ok(struct gve_priv *priv)
{
	return !!rte_bit_relaxed_get32(GVE_PRIV_FLAGS_DEVICE_RINGS_OK,
				       &priv->state_flags);
}

static inline void
gve_set_device_rings_ok(struct gve_priv *priv)
{
	rte_bit_relaxed_set32(GVE_PRIV_FLAGS_DEVICE_RINGS_OK,
			      &priv->state_flags);
}

static inline void
gve_clear_device_rings_ok(struct gve_priv *priv)
{
	rte_bit_relaxed_clear32(GVE_PRIV_FLAGS_DEVICE_RINGS_OK,
				&priv->state_flags);
}

static inline bool
gve_get_flow_subsystem_ok(struct gve_priv *priv)
{
	bool ret;

	ret = !!rte_bit_relaxed_get32(GVE_PRIV_FLAGS_FLOW_SUBSYSTEM_OK,
				      &priv->state_flags);
	rte_atomic_thread_fence(rte_memory_order_acquire);

	return ret;
}

static inline void
gve_set_flow_subsystem_ok(struct gve_priv *priv)
{
	rte_atomic_thread_fence(rte_memory_order_release);
	rte_bit_relaxed_set32(GVE_PRIV_FLAGS_FLOW_SUBSYSTEM_OK,
			      &priv->state_flags);
}

static inline void
gve_clear_flow_subsystem_ok(struct gve_priv *priv)
{
	rte_atomic_thread_fence(rte_memory_order_release);
	rte_bit_relaxed_clear32(GVE_PRIV_FLAGS_FLOW_SUBSYSTEM_OK,
				&priv->state_flags);
}

int
gve_rx_queue_setup(struct rte_eth_dev *dev, uint16_t queue_id, uint16_t nb_desc,
		   unsigned int socket_id, const struct rte_eth_rxconf *conf,
		   struct rte_mempool *pool);
int
gve_tx_queue_setup(struct rte_eth_dev *dev, uint16_t queue_id, uint16_t nb_desc,
		   unsigned int socket_id, const struct rte_eth_txconf *conf);

void
gve_tx_queue_release(struct rte_eth_dev *dev, uint16_t qid);

void
gve_rx_queue_release(struct rte_eth_dev *dev, uint16_t qid);

int
gve_tx_queue_start(struct rte_eth_dev *dev, uint16_t tx_queue_id);

int
gve_rx_queue_start(struct rte_eth_dev *dev, uint16_t rx_queue_id);

int
gve_tx_queue_stop(struct rte_eth_dev *dev, uint16_t tx_queue_id);

int
gve_rx_queue_stop(struct rte_eth_dev *dev, uint16_t rx_queue_id);

void
gve_stop_tx_queues(struct rte_eth_dev *dev);

void
gve_stop_rx_queues(struct rte_eth_dev *dev);

uint16_t
gve_rx_burst(void *rxq, struct rte_mbuf **rx_pkts, uint16_t nb_pkts);

uint16_t
gve_tx_burst(void *txq, struct rte_mbuf **tx_pkts, uint16_t nb_pkts);

void
gve_set_rx_function(struct rte_eth_dev *dev);

void
gve_set_tx_function(struct rte_eth_dev *dev);

struct gve_queue_page_list *
gve_setup_queue_page_list(struct gve_priv *priv, uint16_t queue_id, bool is_rx,
	uint32_t num_pages);
int
gve_teardown_queue_page_list(struct gve_priv *priv,
	struct gve_queue_page_list *qpl);

/* Below functions are used for DQO */

int
gve_rx_queue_setup_dqo(struct rte_eth_dev *dev, uint16_t queue_id,
		       uint16_t nb_desc, unsigned int socket_id,
		       const struct rte_eth_rxconf *conf,
		       struct rte_mempool *pool);
int
gve_tx_queue_setup_dqo(struct rte_eth_dev *dev, uint16_t queue_id,
		       uint16_t nb_desc, unsigned int socket_id,
		       const struct rte_eth_txconf *conf);

void
gve_tx_queue_release_dqo(struct rte_eth_dev *dev, uint16_t qid);

void
gve_rx_queue_release_dqo(struct rte_eth_dev *dev, uint16_t qid);

void
gve_rx_queue_release_internal(struct gve_rx_queue *rxq);

void
gve_rx_queue_release_internal_dqo(struct gve_rx_queue *rxq);

void
gve_tx_queue_release_internal(struct gve_tx_queue *txq);

void
gve_tx_queue_release_internal_dqo(struct gve_tx_queue *txq);

void
gve_add_zombie_rx_queue(struct gve_priv *priv, struct gve_rx_queue *rxq);

void
gve_add_zombie_tx_queue(struct gve_priv *priv, struct gve_tx_queue *txq);

void
gve_clean_zombie_queues(struct gve_priv *priv, bool force);

int
gve_rx_queue_setup_internal(struct rte_eth_dev *dev, uint16_t queue_id,
			    uint16_t nb_desc, unsigned int socket_id,
			    const struct rte_eth_rxconf *conf,
			    struct rte_mempool *pool,
			    struct gve_rx_queue **rxq_out);

int
gve_rx_queue_setup_internal_dqo(struct rte_eth_dev *dev, uint16_t queue_id,
				uint16_t nb_desc, unsigned int socket_id,
				const struct rte_eth_rxconf *conf,
				struct rte_mempool *pool,
				struct gve_rx_queue **rxq_out);

int
gve_tx_queue_setup_internal(struct rte_eth_dev *dev, uint16_t queue_id,
			    uint16_t nb_desc, unsigned int socket_id,
			    const struct rte_eth_txconf *conf,
			    struct gve_tx_queue **txq_out);

int
gve_tx_queue_setup_internal_dqo(struct rte_eth_dev *dev, uint16_t queue_id,
				uint16_t nb_desc, unsigned int socket_id,
				const struct rte_eth_txconf *conf,
				struct gve_tx_queue **txq_out);

int
gve_rx_queue_start_dqo(struct rte_eth_dev *dev, uint16_t rx_queue_id);

int
gve_tx_queue_start_dqo(struct rte_eth_dev *dev, uint16_t tx_queue_id);

int
gve_rx_queue_stop_dqo(struct rte_eth_dev *dev, uint16_t rx_queue_id);

int
gve_tx_queue_stop_dqo(struct rte_eth_dev *dev, uint16_t tx_queue_id);

void
gve_stop_tx_queues_dqo(struct rte_eth_dev *dev);

void
gve_stop_rx_queues_dqo(struct rte_eth_dev *dev);

uint16_t
gve_rx_burst_dqo(void *rxq, struct rte_mbuf **rx_pkts, uint16_t nb_pkts);

uint16_t
gve_tx_burst_dqo(void *txq, struct rte_mbuf **tx_pkts, uint16_t nb_pkts);

uint16_t
gve_tx_pkt_prepare_dqo(void *txq, struct rte_mbuf **tx_pkts, uint16_t nb_pkts);

void
gve_set_rx_function_dqo(struct rte_eth_dev *dev);

void
gve_set_tx_function_dqo(struct rte_eth_dev *dev);

#endif /* _GVE_ETHDEV_H_ */
