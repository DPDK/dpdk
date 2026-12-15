/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2023 Google LLC
 */

#include "gve_rss.h"

int
gve_generate_rss_reta(struct rte_eth_dev *dev, struct gve_rss_config *config)
{
	int i;
	if (!config || !config->indir)
		return -EINVAL;

	for (i = 0; i < config->indir_size; i++)
		config->indir[i] = i % dev->data->nb_rx_queues;

	return 0;
}


int
gve_init_rss_config(struct gve_rss_config *gve_rss_conf,
		uint16_t key_size, uint16_t indir_size)
{
	memset(gve_rss_conf, 0, sizeof(*gve_rss_conf));

	gve_rss_conf->key = rte_zmalloc("rss key",
		key_size * sizeof(*gve_rss_conf->key),
		RTE_CACHE_LINE_SIZE);
	if (!gve_rss_conf->key)
		return -ENOMEM;

	gve_rss_conf->indir = rte_zmalloc("rss reta",
		indir_size * sizeof(*gve_rss_conf->indir),
		RTE_CACHE_LINE_SIZE);
	if (!gve_rss_conf->indir) {
		gve_free_rss_config(gve_rss_conf);
		return -ENOMEM;
	}

	gve_rss_conf->alg = GVE_RSS_HASH_TOEPLITZ;
	gve_rss_conf->key_size = key_size;
	gve_rss_conf->indir_size = indir_size;

	return 0;
}

int
gve_init_rss_config_from_priv(struct gve_priv *priv,
	struct gve_rss_config *gve_rss_conf)
{
	int err = gve_init_rss_config(gve_rss_conf, priv->rss_config.key_size,
		priv->rss_config.indir_size);
	if (err)
		return err;

	gve_rss_conf->hash_types = priv->rss_config.hash_types;
	gve_rss_conf->alg = priv->rss_config.alg;
	memcpy(gve_rss_conf->key, priv->rss_config.key,
		gve_rss_conf->key_size * sizeof(*gve_rss_conf->key));
	memcpy(gve_rss_conf->indir, priv->rss_config.indir,
		gve_rss_conf->indir_size * sizeof(*gve_rss_conf->indir));

	return 0;
}

void
gve_free_rss_config(struct gve_rss_config *gve_rss_conf)
{
	rte_free(gve_rss_conf->indir);
	rte_free(gve_rss_conf->key);
	memset(gve_rss_conf, 0, sizeof(*gve_rss_conf));
}

void
gve_update_priv_rss_config(struct gve_priv *priv,
			   struct gve_rss_config *new_config)
{
	if (new_config == NULL || new_config == &priv->rss_config)
		return;

	gve_free_rss_config(&priv->rss_config);
	priv->rss_config = *new_config;
	memset(new_config, 0, sizeof(*new_config));
	priv->rss_cache_dirty = false;
}

int
gve_update_rss_key(struct gve_priv *priv, struct gve_rss_config *gve_rss_conf,
	struct rte_eth_rss_conf *rss_conf)
{
	if (rss_conf->rss_key_len && rss_conf->rss_key) {
		gve_rss_conf->key_size = rss_conf->rss_key_len;
		memcpy(gve_rss_conf->key, rss_conf->rss_key,
			gve_rss_conf->key_size * sizeof(*gve_rss_conf->key));
	} else if (priv->rss_config.key_size && priv->rss_config.key) {
		gve_rss_conf->key_size = priv->rss_config.key_size;
		memcpy(gve_rss_conf->key, priv->rss_config.key,
			gve_rss_conf->key_size * sizeof(*gve_rss_conf->key));
	} else {
		PMD_DRV_LOG(ERR, "RSS key must be set as part of initial RSS "
			"configuration.");
		return -EINVAL;
	}
	return 0;
}

int
gve_update_rss_hash_types(struct gve_priv *priv,
	struct gve_rss_config *gve_rss_conf, struct rte_eth_rss_conf *rss_conf)
{
	/* Initialize to 0 before modifying. */
	gve_rss_conf->hash_types = 0;
	if (rss_conf->rss_hf)
		rte_to_gve_rss_hf(rss_conf->rss_hf, gve_rss_conf);
	else if (priv->rss_config.key_size && priv->rss_config.key)
		gve_rss_conf->hash_types = priv->rss_config.hash_types;
	else
		gve_rss_conf->hash_types = GVE_RSS_OFFLOAD_DEFAULT;
	return 0;
}

void
rte_to_gve_rss_hf(uint64_t rte_rss_hf, struct gve_rss_config *gve_rss_conf)
{
	if (rte_rss_hf & RTE_ETH_RSS_IPV4)
		gve_rss_conf->hash_types |= GVE_RSS_HASH_IPV4;
	if (rte_rss_hf & RTE_ETH_RSS_NONFRAG_IPV4_TCP)
		gve_rss_conf->hash_types |= GVE_RSS_HASH_TCPV4;
	if (rte_rss_hf & RTE_ETH_RSS_IPV6)
		gve_rss_conf->hash_types |= GVE_RSS_HASH_IPV6;
	if (rte_rss_hf & RTE_ETH_RSS_IPV6_EX)
		gve_rss_conf->hash_types |= GVE_RSS_HASH_IPV6_EX;
	if (rte_rss_hf & RTE_ETH_RSS_NONFRAG_IPV6_TCP)
		gve_rss_conf->hash_types |= GVE_RSS_HASH_TCPV6;
	if (rte_rss_hf & RTE_ETH_RSS_IPV6_TCP_EX)
		gve_rss_conf->hash_types |= GVE_RSS_HASH_TCPV6_EX;
	if (rte_rss_hf & RTE_ETH_RSS_NONFRAG_IPV4_UDP)
		gve_rss_conf->hash_types |= GVE_RSS_HASH_UDPV4;
	if (rte_rss_hf & RTE_ETH_RSS_NONFRAG_IPV6_UDP)
		gve_rss_conf->hash_types |= GVE_RSS_HASH_UDPV6;
	if (rte_rss_hf & RTE_ETH_RSS_IPV6_UDP_EX)
		gve_rss_conf->hash_types |= GVE_RSS_HASH_UDPV6_EX;
}

void
gve_to_rte_rss_hf(uint16_t gve_rss_types, struct rte_eth_rss_conf *rss_conf)
{
	if (gve_rss_types & GVE_RSS_HASH_IPV4)
		rss_conf->rss_hf |= RTE_ETH_RSS_IPV4;
	if (gve_rss_types & GVE_RSS_HASH_TCPV4)
		rss_conf->rss_hf |= RTE_ETH_RSS_NONFRAG_IPV4_TCP;
	if (gve_rss_types & GVE_RSS_HASH_IPV6)
		rss_conf->rss_hf |= RTE_ETH_RSS_IPV6;
	if (gve_rss_types & GVE_RSS_HASH_IPV6_EX)
		rss_conf->rss_hf |= RTE_ETH_RSS_IPV6_EX;
	if (gve_rss_types & GVE_RSS_HASH_TCPV6)
		rss_conf->rss_hf |= RTE_ETH_RSS_NONFRAG_IPV6_TCP;
	if (gve_rss_types & GVE_RSS_HASH_TCPV6_EX)
		rss_conf->rss_hf |= RTE_ETH_RSS_IPV6_TCP_EX;
	if (gve_rss_types & GVE_RSS_HASH_UDPV4)
		rss_conf->rss_hf |= RTE_ETH_RSS_NONFRAG_IPV4_UDP;
	if (gve_rss_types & GVE_RSS_HASH_UDPV6)
		rss_conf->rss_hf |= RTE_ETH_RSS_NONFRAG_IPV6_UDP;
	if (gve_rss_types & GVE_RSS_HASH_UDPV6_EX)
		rss_conf->rss_hf |= RTE_ETH_RSS_IPV6_UDP_EX;
}
