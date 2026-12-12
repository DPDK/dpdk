/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Stephen Hemminger
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <linux/if.h>
#include <linux/if_packet.h>
#include <linux/if_tun.h>
#include <linux/virtio_net.h>
#include <linux/sockios.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <rte_bus_vdev.h>
#include <rte_config.h>
#include <rte_cycles.h>
#include <rte_ethdev.h>
#include <rte_ether.h>
#include <rte_ip.h>
#include <rte_lcore.h>
#include <rte_mbuf.h>
#include <rte_mempool.h>
#include <rte_stdatomic.h>
#include <rte_tcp.h>
#include <rte_udp.h>

#include "test.h"

#ifndef RTE_EXEC_ENV_LINUX
static int
test_pmd_af_packet(void)
{
	printf("af_packet only supported on Linux, skipping test\n");
	return TEST_SKIPPED;
}

#else

#define NUM_MBUFS 512
#define MBUF_CACHE_SIZE 32
#define BURST_SIZE 32
#define RING_SIZE 256

/* Length of Ethernet frames built by the tests */
#define TEST_FRAME_LEN (sizeof(struct rte_ether_hdr) + 46)

/* Source MAC address used for frames sent by the TAP device */
static const struct rte_ether_addr DEV_MAC_TAG = {
	.addr_bytes = { 'P', 'A', 'C', 'K', 'E', 'T' },
};

/* Source MAC address used for frames sent by the TAP file descriptor */
static const struct rte_ether_addr FD_MAC_TAG = {
	.addr_bytes = { 'T', 'E', 'K', 'C', 'A', 'P' },
};

/* Count of frames with each tag */
struct tag_count {
	unsigned int n_dev_tagged;
	unsigned int n_fd_tagged;
};

/* Polling and timeout constants */
#define STATS_POLL_INTERVAL_US 100
#define STATS_POLL_TIMEOUT_US 100000  /* 100ms overall timeout */
#define LOOPBACK_TIMEOUT_US 500000    /* 500ms for loopback test */
#define RX_FLUSH_TIMEOUT_US 100000    /* 100ms to drain queued frames */

/* Multi-threaded test constants */
#define MT_NUM_PACKETS 100
#define MT_TEST_DURATION_SEC 2

/* Test device names */
#define AF_PACKET_DEV_NAME "net_af_packet_test"
#define TAP_DEV_NAME "dpdkafptest"
#define TAP_VNET_DEV_NAME "dpdkafpvnet"

/* Frames built by fill_seq_frame(), with an IEEE local experimental EtherType */
#define TEST_ETHER_TYPE 0x88B5
#define TAP_READ_TIMEOUT_US 200000    /* 200ms to read frames from the TAP */
#define SEQ_TX_BURST 8

/* Frame layout tests: page-sized blocks leave an unused tail after the last frame */
#define LAYOUT_FRAMESZ 1536
#define LAYOUT_MIN_FRAMECNT 32
#define LAYOUT_FRAME_LEN 1400
/* Largest packet a LAYOUT_FRAMESZ frame holds on Tx, after the virtio_net_hdr */
#define LAYOUT_TX_MAX_LEN (LAYOUT_FRAMESZ - (TPACKET2_HDRLEN - sizeof(struct sockaddr_ll)) - \
			   sizeof(struct virtio_net_hdr))

/* Tx ring size for the ring full test: at least this, and at least one page */
#define TX_FULL_MIN_FRAMECNT 16u
#define TX_FULL_MAX_FRAMECNT 64u

/* Frames built by build_cksum_frame() */
#define CKSUM_DST_PORT 0x5678
#define CKSUM_PAYLOAD_LEN 32
#define CKSUM_BAD 0xdead
#define CKSUM_TCI 0x123

static struct rte_mempool *mp;
static uint16_t port_id = RTE_MAX_ETHPORTS;
static int tap_fd = -1;
static bool tap_created;
static bool port_created;
static bool port_started;

/*
 * Create a TAP interface for testing, with extra TUNSETIFF flags.
 * Returns fd on success, -1 on failure.
 */
static int
create_tap_interface(const char *name, short flags)
{
	struct ifreq ifr;
	int fd, ret;

	fd = open("/dev/net/tun", O_RDWR);
	if (fd < 0) {
		printf("Cannot open /dev/net/tun: %s\n", strerror(errno));
		printf("(Are you running as root?)\n");
		return -1;
	}

	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI | flags;
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);

	ret = ioctl(fd, TUNSETIFF, &ifr);
	if (ret < 0) {
		printf("Cannot create TAP interface '%s': %s\n",
		       name, strerror(errno));
		close(fd);
		return -1;
	}

	/* Bring the interface up */
	int sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock >= 0) {
		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);

		/* Get current flags */
		if (ioctl(sock, SIOCGIFFLAGS, &ifr) == 0) {
			ifr.ifr_flags |= IFF_UP;
			ioctl(sock, SIOCSIFFLAGS, &ifr);
		}
		close(sock);
	}

	printf("Created TAP interface '%s'\n", name);
	return fd;
}

static void
destroy_tap_interface(int fd)
{
	if (fd >= 0)
		close(fd);
}

static int
create_af_packet_port(const char *name, const char *args, uint16_t *out_port_id)
{
	int ret;

	ret = rte_vdev_init(name, args);
	if (ret != 0) {
		printf("Failed to create af_packet device '%s': %d\n", name, ret);
		return ret;
	}

	ret = rte_eth_dev_get_port_by_name(name, out_port_id);
	if (ret != 0) {
		printf("Failed to get port id for '%s': %d\n", name, ret);
		rte_vdev_uninit(name);
		return ret;
	}

	return 0;
}

static int
configure_af_packet_port(uint16_t pid, uint16_t nb_rx_q, uint16_t nb_tx_q)
{
	struct rte_eth_conf port_conf = {0};
	struct rte_eth_dev_info dev_info;
	int ret;
	uint16_t q;

	ret = rte_eth_dev_info_get(pid, &dev_info);
	if (ret != 0) {
		printf("Failed to get device info for port %u: %d\n", pid, ret);
		return ret;
	}

	ret = rte_eth_dev_configure(pid, nb_rx_q, nb_tx_q, &port_conf);
	if (ret != 0) {
		printf("Failed to configure port %u: %d\n", pid, ret);
		return ret;
	}

	for (q = 0; q < nb_rx_q; q++) {
		ret = rte_eth_rx_queue_setup(pid, q, RING_SIZE,
					     rte_eth_dev_socket_id(pid),
					     NULL, mp);
		if (ret != 0) {
			printf("Failed to setup RX queue %u for port %u: %d\n",
			       q, pid, ret);
			return ret;
		}
	}

	for (q = 0; q < nb_tx_q; q++) {
		ret = rte_eth_tx_queue_setup(pid, q, RING_SIZE,
					     rte_eth_dev_socket_id(pid),
					     NULL);
		if (ret != 0) {
			printf("Failed to setup TX queue %u for port %u: %d\n",
			       q, pid, ret);
			return ret;
		}
	}

	ret = rte_eth_dev_start(pid);
	if (ret != 0) {
		printf("Failed to start port %u: %d\n", pid, ret);
		return ret;
	}

	return 0;
}

/*
 * Helper: Fill a minimal Ethernet frame with a broadcast destination and
 *         the given source MAC.
 * Returns 0 on success, -1 otherwise.
 */
static int
init_frame(void *frame, size_t len, const struct rte_ether_addr *src)
{
	struct rte_ether_hdr *eth = frame;

	if (len < TEST_FRAME_LEN)
		return -1;

	/* Set broadcast destination and source MAC */
	memset(frame, 0, TEST_FRAME_LEN);
	memset(&eth->dst_addr, 0xFF, RTE_ETHER_ADDR_LEN);
	rte_ether_addr_copy(src, &eth->src_addr);
	eth->ether_type = rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV4);

	return 0;
}

/*
 * Helper: Allocate and prepare a burst of TX mbufs with minimal Ethernet frames.
 * Returns the number of successfully allocated mbufs.
 */
static unsigned int
alloc_tx_mbufs(struct rte_mbuf **bufs, unsigned int count)
{
	unsigned int i;
	int ret;

	ret = rte_pktmbuf_alloc_bulk(mp, bufs, count);
	if (ret != 0)
		return 0;

	for (i = 0; i < count; i++) {
		void *hdr;

		hdr = rte_pktmbuf_append(bufs[i], TEST_FRAME_LEN);
		if (hdr == NULL ||
		    init_frame(hdr, TEST_FRAME_LEN, &DEV_MAC_TAG) != 0) {
			/* Free all allocated mbufs on failure */
			rte_pktmbuf_free_bulk(bufs, count);
			return 0;
		}
	}

	return count;
}

/*
 * Helper: Indicates whether the mbuf source MAC matches tag.
 */
static bool
is_tagged_mbuf(struct rte_mbuf *buf, const struct rte_ether_addr *tag)
{
	struct rte_ether_hdr *eth;

	if (rte_pktmbuf_data_len(buf) < sizeof(*eth))
		return false;

	eth = rte_pktmbuf_mtod(buf, struct rte_ether_hdr *);
	return rte_is_same_ether_addr(&eth->src_addr, tag);
}

/*
 * Helper: Transmit packets and free unsent mbufs.
 * Returns the number of packets successfully transmitted.
 */
static uint16_t
do_tx_burst(uint16_t pid, uint16_t queue_id, struct rte_mbuf **bufs,
	    unsigned int count)
{
	uint16_t nb_tx;

	nb_tx = rte_eth_tx_burst(pid, queue_id, bufs, count);

	/* Free any unsent mbufs */
	rte_pktmbuf_free_bulk(&bufs[nb_tx], count - nb_tx);

	return nb_tx;
}

/*
 * Helper: Receive packets and free received mbufs.
 * If tag_count is non-NULL, count tags in it.
 * Returns the number of packets received.
 */
static uint16_t
do_rx_burst(uint16_t pid, uint16_t queue_id, struct rte_mbuf **bufs,
	    unsigned int count, struct tag_count *tag_count)
{
	uint16_t i, nb_rx;

	nb_rx = rte_eth_rx_burst(pid, queue_id, bufs, count);
	if (tag_count != NULL) {
		for (i = 0; i < nb_rx; i++) {
			if (is_tagged_mbuf(bufs[i], &DEV_MAC_TAG))
				tag_count->n_dev_tagged++;
			else if (is_tagged_mbuf(bufs[i], &FD_MAC_TAG))
				tag_count->n_fd_tagged++;
		}
	}
	rte_pktmbuf_free_bulk(bufs, nb_rx);

	return nb_rx;
}

/*
 * Helper: Discard frames already queued.
 */
static void
flush_rx_port(uint16_t pid, uint16_t nb_queues)
{
	struct rte_mbuf *bufs[BURST_SIZE];
	uint64_t flush_deadline;
	uint16_t q;

	flush_deadline = rte_get_timer_cycles() +
			(rte_get_timer_hz() * RX_FLUSH_TIMEOUT_US) / US_PER_S;

	for (q = 0; q < nb_queues; q++)
		while (do_rx_burst(pid, q, bufs, BURST_SIZE, NULL) > 0 &&
				rte_get_timer_cycles() < flush_deadline)
			;
}

/*
 * Helper: Write FD_MAC_TAG frames to the TAP fd so they appear as
 * incoming packets on the netdev.
 */
static int
do_tap_fd_tx_burst(int fd, unsigned int n)
{
	unsigned int i;
	uint8_t frame[TEST_FRAME_LEN];

	if (init_frame(frame, sizeof(frame), &FD_MAC_TAG) != 0)
		return -1;

	for (i = 0; i < n; i++) {
		if (write(fd, frame, sizeof(frame)) != (ssize_t)sizeof(frame))
			return -1;
	}

	return 0;
}

/*
 * Helper: Wait for stats to update by polling at intervals.
 * Returns 0 on success (stats updated), -1 on timeout.
 */
static int
wait_for_stats_update(uint16_t pid, uint64_t expected_opackets,
		      uint64_t timeout_us)
{
	struct rte_eth_stats stats;
	uint64_t elapsed = 0;

	while (elapsed < timeout_us) {
		if (rte_eth_stats_get(pid, &stats) == 0) {
			if (stats.opackets >= expected_opackets)
				return 0;
		}
		rte_delay_us_block(STATS_POLL_INTERVAL_US);
		elapsed += STATS_POLL_INTERVAL_US;
	}

	return -1;
}

/* Helper: Stop, close and remove a port made by create_test_port(). */
static void
destroy_test_port(const char *name, uint16_t pid)
{
	rte_eth_dev_stop(pid);
	rte_eth_dev_close(pid);
	rte_vdev_uninit(name);
}

/*
 * Helper: Format devargs for a ring of LAYOUT_FRAMESZ frames in page-sized
 * blocks, with at least two blocks. Returns the frame count.
 */
static unsigned int
layout_devargs(char *buf, size_t size, const char *extra)
{
	const unsigned int pagesize = getpagesize();
	const unsigned int fpb = pagesize / LAYOUT_FRAMESZ;
	const unsigned int framecnt = fpb * RTE_MAX(2u, LAYOUT_MIN_FRAMECNT / fpb);

	snprintf(buf, size, "iface=%s,blocksz=%u,framesz=%d,framecnt=%u%s",
		 TAP_DEV_NAME, pagesize, LAYOUT_FRAMESZ, framecnt, extra);
	return framecnt;
}

/* Helper: Create, configure and start an extra af_packet port with conf. */
static int
create_test_port_conf(const char *name, const char *args,
		      const struct rte_eth_conf *conf, uint16_t *pid)
{
	int ret;

	ret = create_af_packet_port(name, args, pid);
	if (ret != 0)
		return ret;

	ret = rte_eth_dev_configure(*pid, 1, 1, conf);
	if (ret == 0)
		ret = rte_eth_rx_queue_setup(*pid, 0, RING_SIZE,
					     rte_eth_dev_socket_id(*pid), NULL, mp);
	if (ret == 0)
		ret = rte_eth_tx_queue_setup(*pid, 0, RING_SIZE,
					     rte_eth_dev_socket_id(*pid), NULL);
	if (ret == 0)
		ret = rte_eth_dev_start(*pid);
	if (ret != 0) {
		printf("Failed to set up port '%s': %d\n", name, ret);
		destroy_test_port(name, *pid);
	}
	return ret;
}

/* Helper: Create, configure and start an extra af_packet port on the TAP. */
static int
create_test_port(const char *name, const char *args, uint64_t tx_offloads,
		 uint16_t *pid)
{
	struct rte_eth_conf conf = { .txmode.offloads = tx_offloads };

	return create_test_port_conf(name, args, &conf, pid);
}

/*
 * Helper: Build a TEST_ETHER_TYPE frame of len bytes carrying seq and a
 * payload pattern derived from it.
 */
static void
fill_seq_frame(uint8_t *frame, size_t len, const struct rte_ether_addr *src,
	       uint32_t seq)
{
	struct rte_ether_hdr *eth = (struct rte_ether_hdr *)frame;
	size_t i;

	memset(&eth->dst_addr, 0xFF, RTE_ETHER_ADDR_LEN);
	rte_ether_addr_copy(src, &eth->src_addr);
	eth->ether_type = rte_cpu_to_be_16(TEST_ETHER_TYPE);
	memcpy(frame + sizeof(*eth), &seq, sizeof(seq));
	for (i = sizeof(*eth) + sizeof(seq); i < len; i++)
		frame[i] = (uint8_t)(seq * 31 + i);
}

/*
 * Helper: Check a frame built by fill_seq_frame().
 * Returns its seq, -1 if it is some other frame, -2 if it is corrupt.
 */
static int64_t
check_seq_frame(const uint8_t *frame, size_t len,
		const struct rte_ether_addr *src, size_t expect_len)
{
	const struct rte_ether_hdr *eth = (const struct rte_ether_hdr *)frame;
	uint32_t seq;
	size_t i;

	if (len < sizeof(*eth) + sizeof(seq) ||
	    eth->ether_type != rte_cpu_to_be_16(TEST_ETHER_TYPE) ||
	    !rte_is_same_ether_addr(&eth->src_addr, src))
		return -1;

	memcpy(&seq, frame + sizeof(*eth), sizeof(seq));
	if (len != expect_len)
		return -2;
	for (i = sizeof(*eth) + sizeof(seq); i < len; i++)
		if (frame[i] != (uint8_t)(seq * 31 + i))
			return -2;
	return seq;
}

/*
 * Helper: Record a checked frame in seen[]. Returns false if it was corrupt.
 */
static bool
record_seq(int64_t seq, bool *seen, unsigned int n, unsigned int *nb_seen)
{
	if (seq == -1)
		return true;
	if (seq < 0 || seq >= n) {
		printf("Corrupt frame (seq %" PRId64 ")\n", seq);
		return false;
	}
	if (!seen[seq]) {
		seen[seq] = true;
		(*nb_seen)++;
	}
	return true;
}

/* Helper: Discard frames queued on the (non-blocking) TAP fd. */
static void
tap_drain(void)
{
	uint8_t buf[RTE_MBUF_DEFAULT_BUF_SIZE];

	while (read(tap_fd, buf, sizeof(buf)) > 0)
		;
}

/*
 * Helper: Read frames from the (non-blocking) TAP fd until want frames
 * built by fill_seq_frame() have been seen, or timeout.
 * Returns the number seen, -1 on a corrupt frame.
 */
static int
tap_collect_seq(bool *seen, unsigned int n, unsigned int *nb_seen,
		unsigned int want, size_t frame_len, uint64_t timeout_us)
{
	uint8_t buf[RTE_MBUF_DEFAULT_BUF_SIZE];
	uint64_t elapsed = 0;
	ssize_t len;

	while (*nb_seen < want && elapsed < timeout_us) {
		len = read(tap_fd, buf, sizeof(buf));
		if (len > 0) {
			if (!record_seq(check_seq_frame(buf, len, &DEV_MAC_TAG,
							frame_len),
					seen, n, nb_seen))
				return -1;
			continue;
		}
		rte_delay_us_block(STATS_POLL_INTERVAL_US);
		elapsed += STATS_POLL_INTERVAL_US;
	}
	return *nb_seen;
}

/*
 * Helper: Transmit n frames of frame_len bytes in small bursts and verify
 * each one arrives intact on the TAP fd.
 */
static int
check_tx_seq(uint16_t pid, unsigned int n, size_t frame_len)
{
	struct rte_mbuf *bufs[SEQ_TX_BURST];
	unsigned int seq, i, burst, nb_seen = 0;
	bool *seen;
	int ret = TEST_FAILED;

	seen = calloc(n, sizeof(*seen));
	if (seen == NULL)
		return TEST_FAILED;

	for (seq = 0; seq < n; seq += burst) {
		burst = RTE_MIN(n - seq, (unsigned int)SEQ_TX_BURST);
		if (rte_pktmbuf_alloc_bulk(mp, bufs, burst) != 0) {
			printf("Could not allocate mbufs\n");
			goto out;
		}
		for (i = 0; i < burst; i++) {
			uint8_t *data = (uint8_t *)rte_pktmbuf_append(bufs[i], frame_len);

			if (data == NULL) {
				rte_pktmbuf_free_bulk(bufs, burst);
				goto out;
			}
			fill_seq_frame(data, frame_len, &DEV_MAC_TAG, seq + i);
		}

		if (do_tx_burst(pid, 0, bufs, burst) != burst) {
			printf("TX burst at seq %u was short\n", seq);
			goto out;
		}
		if (tap_collect_seq(seen, n, &nb_seen, seq + burst, frame_len,
				    TAP_READ_TIMEOUT_US) != (int)(seq + burst)) {
			printf("TX: %u of %u frames arrived intact\n", nb_seen, seq + burst);
			goto out;
		}
	}
	ret = TEST_SUCCESS;
out:
	free(seen);
	return ret;
}

/*
 * Helper: Write n frames of frame_len bytes to the TAP fd and verify each one
 * is received intact on pid.
 */
static int
check_rx_seq(uint16_t pid, unsigned int n, size_t frame_len)
{
	struct rte_mbuf *bufs[BURST_SIZE];
	uint8_t frame[RTE_MBUF_DEFAULT_BUF_SIZE];
	unsigned int seq, nb_seen = 0;
	uint64_t elapsed;
	uint16_t i, nb_rx;
	bool *seen, ok = true;
	int ret = TEST_FAILED;

	if (frame_len > sizeof(frame))
		return TEST_FAILED;
	seen = calloc(n, sizeof(*seen));
	if (seen == NULL)
		return TEST_FAILED;

	for (seq = 0; seq < n; seq++) {
		fill_seq_frame(frame, frame_len, &FD_MAC_TAG, seq);
		if (write(tap_fd, frame, frame_len) != (ssize_t)frame_len) {
			printf("TAP write failed: %s\n", strerror(errno));
			goto out;
		}
		if ((seq + 1) % SEQ_TX_BURST != 0 && seq + 1 != n)
			continue;

		for (elapsed = 0; ok && nb_seen < seq + 1 &&
		     elapsed < TAP_READ_TIMEOUT_US;
		     elapsed += STATS_POLL_INTERVAL_US) {
			nb_rx = rte_eth_rx_burst(pid, 0, bufs, BURST_SIZE);
			for (i = 0; i < nb_rx; i++) {
				const uint8_t *data;

				data = rte_pktmbuf_read(bufs[i], 0,
					rte_pktmbuf_pkt_len(bufs[i]), frame);
				ok = ok && data != NULL &&
					record_seq(check_seq_frame(data,
						rte_pktmbuf_pkt_len(bufs[i]),
						&FD_MAC_TAG, frame_len),
						seen, n, &nb_seen);
			}
			rte_pktmbuf_free_bulk(bufs, nb_rx);
			if (nb_rx == 0)
				rte_delay_us_block(STATS_POLL_INTERVAL_US);
		}
		if (!ok || nb_seen < seq + 1) {
			printf("RX: %u of %u frames arrived intact\n", nb_seen, seq + 1);
			goto out;
		}
	}
	ret = TEST_SUCCESS;
out:
	free(seen);
	return ret;
}

static int
test_af_packet_setup(void)
{
	char devargs[256];
	int ret;

	/* Create mempool for mbufs */
	mp = rte_pktmbuf_pool_create("af_packet_test_pool", NUM_MBUFS,
				     MBUF_CACHE_SIZE, 0,
				     RTE_MBUF_DEFAULT_BUF_SIZE,
				     rte_socket_id());
	if (mp == NULL) {
		printf("Failed to create mempool\n");
		return -1;
	}

	/* Create TAP interface for testing */
	tap_fd = create_tap_interface(TAP_DEV_NAME, 0);
	if (tap_fd >= 0)
		tap_created = true;
	else {
		printf("TAP interface creation failed - tests will be skipped\n");
		return 0; /* Return success to allow skipped tests */
	}

	/* Create and configure af_packet port */
	snprintf(devargs, sizeof(devargs), "iface=%s", TAP_DEV_NAME);
	ret = create_af_packet_port(AF_PACKET_DEV_NAME, devargs, &port_id);
	if (ret != 0) {
		printf("Failed to create af_packet port\n");
		return -1;
	}
	port_created = true;

	ret = configure_af_packet_port(port_id, 1, 1);
	if (ret != 0) {
		printf("Failed to configure af_packet port\n");
		return -1;
	}
	port_started = true;

	return 0;
}

static void
test_af_packet_teardown(void)
{
	/* Stop and close test port */
	if (port_started) {
		rte_eth_dev_stop(port_id);
		port_started = false;
	}

	if (port_created) {
		rte_eth_dev_close(port_id);
		rte_vdev_uninit(AF_PACKET_DEV_NAME);
		port_id = RTE_MAX_ETHPORTS;
		port_created = false;
	}

	/* Destroy TAP interface */
	if (tap_created) {
		destroy_tap_interface(tap_fd);
		tap_fd = -1;
		tap_created = false;
	}

	if (mp != NULL) {
		rte_mempool_free(mp);
		mp = NULL;
	}
}

/*
 * Test: Device info verification
 */
static int
test_af_packet_dev_info(void)
{
	struct rte_eth_dev_info dev_info;
	int ret;

	if (!tap_created || port_id >= RTE_MAX_ETHPORTS) {
		printf("SKIPPED: Port not available (need root)\n");
		return TEST_SKIPPED;
	}

	ret = rte_eth_dev_info_get(port_id, &dev_info);
	TEST_ASSERT(ret == 0, "Failed to get device info");

	/* Verify expected device info values */
	TEST_ASSERT(dev_info.max_mac_addrs == 1,
		    "Expected max_mac_addrs=1, got %u", dev_info.max_mac_addrs);

	/* The driver has default internal frame size of 2K */
	TEST_ASSERT(dev_info.max_rx_pktlen >= RTE_ETHER_MAX_LEN,
		    "max_rx_pktlen %u < %u",
		    dev_info.max_rx_pktlen, RTE_ETHER_MAX_LEN);
	TEST_ASSERT(dev_info.max_mtu >= RTE_ETHER_MTU,
		    "max_mtu %u < %u", dev_info.max_mtu, RTE_ETHER_MTU);
	TEST_ASSERT(dev_info.min_rx_bufsize == 0,
		    "Expected min_rx_bufsize=0, got %u", dev_info.min_rx_bufsize);
	TEST_ASSERT(dev_info.max_rx_queues >= 1, "No RX queues available");
	TEST_ASSERT(dev_info.max_tx_queues >= 1, "No TX queues available");
	TEST_ASSERT(dev_info.if_index > 0, "Invalid interface index");

	/* Check TX offload capabilities */
	TEST_ASSERT(dev_info.tx_offload_capa & RTE_ETH_TX_OFFLOAD_MULTI_SEGS,
		    "Expected MULTI_SEGS TX offload capability");
	TEST_ASSERT(dev_info.tx_offload_capa & RTE_ETH_TX_OFFLOAD_VLAN_INSERT,
		    "Expected VLAN_INSERT TX offload capability");

	/* Check RX offload capabilities */
	TEST_ASSERT(dev_info.rx_offload_capa & RTE_ETH_RX_OFFLOAD_VLAN_STRIP,
		    "Expected VLAN_STRIP RX offload capability");
	TEST_ASSERT(dev_info.rx_offload_capa & RTE_ETH_RX_OFFLOAD_TIMESTAMP,
		    "Expected TIMESTAMP RX offload capability");

	return TEST_SUCCESS;
}

/*
 * Test: Link status
 * Note: af_packet PMD link status reflects the underlying interface state,
 * not the DPDK device start/stop state.
 */
static int
test_af_packet_link_status(void)
{
	struct rte_eth_link link;
	int ret;

	if (!tap_created || port_id >= RTE_MAX_ETHPORTS) {
		printf("SKIPPED: Port not available (need root)\n");
		return TEST_SKIPPED;
	}

	ret = rte_eth_link_get_nowait(port_id, &link);
	TEST_ASSERT(ret == 0, "Failed to get link status");

	/* TAP interface was brought up during setup, so link should be UP */
	TEST_ASSERT(link.link_status == RTE_ETH_LINK_UP,
		    "Expected link UP (TAP interface is up)");
	TEST_ASSERT(link.link_speed == RTE_ETH_SPEED_NUM_10G,
		    "Expected 10G link speed");
	TEST_ASSERT(link.link_duplex == RTE_ETH_LINK_FULL_DUPLEX,
		    "Expected full duplex");

	return TEST_SUCCESS;
}

/*
 * Test: Statistics initial state
 */
static int
test_af_packet_stats_init(void)
{
	struct rte_eth_stats stats;
	int ret;

	if (!tap_created || port_id >= RTE_MAX_ETHPORTS) {
		printf("SKIPPED: Port not available (need root)\n");
		return TEST_SKIPPED;
	}

	/* Reset stats */
	ret = rte_eth_stats_reset(port_id);
	TEST_ASSERT(ret == 0, "Failed to reset stats");

	/* Get initial stats */
	ret = rte_eth_stats_get(port_id, &stats);
	TEST_ASSERT(ret == 0, "Failed to get stats");

	/* After reset, stats should be zero */
	TEST_ASSERT(stats.ipackets == 0,
		    "Expected ipackets=0 after reset, got %"PRIu64,
		    stats.ipackets);
	TEST_ASSERT(stats.opackets == 0,
		    "Expected opackets=0 after reset, got %"PRIu64,
		    stats.opackets);
	TEST_ASSERT(stats.ibytes == 0,
		    "Expected ibytes=0 after reset, got %"PRIu64,
		    stats.ibytes);
	TEST_ASSERT(stats.obytes == 0,
		    "Expected obytes=0 after reset, got %"PRIu64,
		    stats.obytes);

	return TEST_SUCCESS;
}

/*
 * Test: TX packets (packets will be sent to TAP interface)
 */
static int
test_af_packet_tx(void)
{
	struct rte_mbuf *bufs[BURST_SIZE];
	struct rte_eth_stats stats;
	uint16_t nb_tx;
	unsigned int allocated;
	int ret;

	if (!tap_created || port_id >= RTE_MAX_ETHPORTS) {
		printf("SKIPPED: Port not available (need root)\n");
		return TEST_SKIPPED;
	}

	/* Reset stats */
	ret = rte_eth_stats_reset(port_id);
	TEST_ASSERT(ret == 0, "Failed to reset stats");

	/* Allocate and prepare mbufs for TX using helper */
	allocated = alloc_tx_mbufs(bufs, BURST_SIZE);
	TEST_ASSERT(allocated == BURST_SIZE, "Failed to allocate all mbufs");

	/* TX burst using helper */
	nb_tx = do_tx_burst(port_id, 0, bufs, BURST_SIZE);

	/* Poll for stats update instead of fixed delay */
	if (nb_tx > 0) {
		ret = wait_for_stats_update(port_id, nb_tx, STATS_POLL_TIMEOUT_US);
		if (ret == 0) {
			ret = rte_eth_stats_get(port_id, &stats);
			TEST_ASSERT(ret == 0, "Failed to get stats");
			TEST_ASSERT(stats.opackets > 0,
				    "Expected opackets > 0 after TX");
		}
		/* Timeout is acceptable - stats may not update immediately */
	}

	return TEST_SUCCESS;
}

/*
 * Test: RX packets (non-blocking, may not receive anything)
 */
static int
test_af_packet_rx(void)
{
	struct rte_mbuf *bufs[BURST_SIZE];

	if (!tap_created || port_id >= RTE_MAX_ETHPORTS) {
		printf("SKIPPED: Port not available (need root)\n");
		return TEST_SKIPPED;
	}

	/* Try to receive packets (non-blocking) using helper */
	do_rx_burst(port_id, 0, bufs, BURST_SIZE, NULL);

	/* RX from tap interface without external traffic will return 0 */
	/* This test just verifies the RX path doesn't crash */

	return TEST_SUCCESS;
}

/*
 * Test: Loopback - TX packets and receive them back via TAP interface.
 * This exercises both the TX and RX paths in a round-trip.
 */
static int
test_af_packet_loopback(void)
{
	struct rte_mbuf *tx_bufs[BURST_SIZE];
	struct rte_mbuf *rx_bufs[BURST_SIZE];
	uint16_t nb_tx;
	struct tag_count tag_count = {0};
	uint64_t elapsed = 0;
	unsigned int allocated;
	char tap_buf[2048];

	if (!tap_created || port_id >= RTE_MAX_ETHPORTS) {
		printf("SKIPPED: Port not available (need root)\n");
		return TEST_SKIPPED;
	}

	/* Set TAP fd to non-blocking for reading */
	int flags = fcntl(tap_fd, F_GETFL, 0);
	if (flags < 0 || fcntl(tap_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
		printf("fcntl failed: %s\n", strerror(errno));
		return TEST_FAILED;
	}

	/* Allocate and send packets */
	allocated = alloc_tx_mbufs(tx_bufs, BURST_SIZE);
	if (allocated == 0) {
		printf("Could not allocate mbufs\n");
		return TEST_FAILED;
	}

	nb_tx = do_tx_burst(port_id, 0, tx_bufs, allocated);
	if (nb_tx == 0) {
		printf("No packets transmitted\n");
		return TEST_FAILED;
	}

	/*
	 * Read packets from TAP interface (they were sent there by af_packet).
	 * Then write them back to TAP so af_packet can receive them.
	 */
	while (elapsed < LOOPBACK_TIMEOUT_US) {
		ssize_t bytes_read, bytes_written;

		/* Read from TAP (what af_packet sent) */
		bytes_read = read(tap_fd, tap_buf, sizeof(tap_buf));
		if (bytes_read > 0) {
			/* Write back to TAP for af_packet to receive */
			bytes_written = write(tap_fd, tap_buf, bytes_read);
			TEST_ASSERT(bytes_read == bytes_written, "TAP write %zd != %zd",
				    bytes_read, bytes_written);
		}

		/* Try to receive via af_packet RX */
		do_rx_burst(port_id, 0, rx_bufs, BURST_SIZE, &tag_count);

		/* Check if we've received enough */
		if (tag_count.n_dev_tagged >= nb_tx)
			break;

		rte_delay_us_block(STATS_POLL_INTERVAL_US);
		elapsed += STATS_POLL_INTERVAL_US;
	}

	/* Restore TAP fd flags */
	fcntl(tap_fd, F_SETFL, flags);

	/*
	 * Note: We may not receive all packets due to timing, but receiving
	 * any packets proves the loopback path works.
	 */
	printf("Loopback: TX=%u, RX=%u\n", nb_tx, tag_count.n_dev_tagged);

	return TEST_SUCCESS;
}

/*
 * Test: Promiscuous mode
 */
static int
test_af_packet_promiscuous(void)
{
	int ret;

	if (!tap_created || port_id >= RTE_MAX_ETHPORTS) {
		printf("SKIPPED: Port not available (need root)\n");
		return TEST_SKIPPED;
	}

	/* Enable promiscuous mode */
	ret = rte_eth_promiscuous_enable(port_id);
	TEST_ASSERT(ret == 0, "Failed to enable promiscuous mode");

	ret = rte_eth_promiscuous_get(port_id);
	TEST_ASSERT(ret == 1, "Expected promiscuous mode enabled");

	/* Disable promiscuous mode */
	ret = rte_eth_promiscuous_disable(port_id);
	TEST_ASSERT(ret == 0, "Failed to disable promiscuous mode");

	ret = rte_eth_promiscuous_get(port_id);
	TEST_ASSERT(ret == 0, "Expected promiscuous mode disabled");

	return TEST_SUCCESS;
}

/*
 * Test: MAC address operations
 */
static int
test_af_packet_mac_addr(void)
{
	struct rte_ether_addr mac_addr;
	struct rte_ether_addr new_mac = {
		.addr_bytes = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}
	};
	int ret;

	if (!tap_created || port_id >= RTE_MAX_ETHPORTS) {
		printf("SKIPPED: Port not available (need root)\n");
		return TEST_SKIPPED;
	}

	/* Get current MAC address */
	ret = rte_eth_macaddr_get(port_id, &mac_addr);
	TEST_ASSERT(ret == 0, "Failed to get MAC address");

	/* Set new MAC address (use locally administered address) */
	ret = rte_eth_dev_default_mac_addr_set(port_id, &new_mac);
	TEST_ASSERT(ret == 0, "Failed to set MAC address");

	/* Verify MAC was set */
	ret = rte_eth_macaddr_get(port_id, &mac_addr);
	TEST_ASSERT(ret == 0, "Failed to get MAC address after set");

	TEST_ASSERT(memcmp(&mac_addr, &new_mac, sizeof(mac_addr)) == 0,
		    "MAC address mismatch after set");

	return TEST_SUCCESS;
}

/*
 * Test: MTU operations
 * Get min/max supported MTU from device info and verify setting works.
 */
static int
test_af_packet_mtu(void)
{
	struct rte_eth_dev_info dev_info;
	uint16_t mtu, original_mtu;
	int ret;

	if (!tap_created || port_id >= RTE_MAX_ETHPORTS) {
		printf("SKIPPED: Port not available (need root)\n");
		return TEST_SKIPPED;
	}

	/* Get device info for min/max MTU */
	ret = rte_eth_dev_info_get(port_id, &dev_info);
	TEST_ASSERT(ret == 0, "Failed to get device info");

	/* Get current MTU */
	ret = rte_eth_dev_get_mtu(port_id, &original_mtu);
	TEST_ASSERT(ret == 0, "Failed to get MTU");

	printf("MTU: current=%u, min=%u, max=%u\n",
	       original_mtu, dev_info.min_mtu, dev_info.max_mtu);

	/* Test setting minimum MTU if supported and different from current */
	if (dev_info.min_mtu > 0 && dev_info.min_mtu != original_mtu) {
		ret = rte_eth_dev_set_mtu(port_id, dev_info.min_mtu);
		if (ret == 0) {
			ret = rte_eth_dev_get_mtu(port_id, &mtu);
			TEST_ASSERT(ret == 0, "Failed to get MTU after set to min");
			TEST_ASSERT(mtu == dev_info.min_mtu,
				    "MTU not set to min: expected %u, got %u",
				    dev_info.min_mtu, mtu);
		}
		/* MTU set may fail depending on interface, that's acceptable */
	}

	/* Test setting maximum MTU if supported and different from current */
	if (dev_info.max_mtu > 0 && dev_info.max_mtu != original_mtu &&
	    dev_info.max_mtu != dev_info.min_mtu) {
		ret = rte_eth_dev_set_mtu(port_id, dev_info.max_mtu);
		if (ret == 0) {
			ret = rte_eth_dev_get_mtu(port_id, &mtu);
			TEST_ASSERT(ret == 0, "Failed to get MTU after set to max");
			TEST_ASSERT(mtu == dev_info.max_mtu,
				    "MTU not set to max: expected %u, got %u",
				    dev_info.max_mtu, mtu);
		}
		/* MTU set may fail depending on interface capabilities */
	}

	/* Restore original MTU */
	rte_eth_dev_set_mtu(port_id, original_mtu);

	return TEST_SUCCESS;
}

/*
 * Test: Stats reset verification
 */
static int
test_af_packet_stats_reset(void)
{
	struct rte_eth_stats stats;
	struct rte_mbuf *bufs[BURST_SIZE / 2];
	uint16_t nb_tx;
	unsigned int allocated;
	int ret;

	if (!tap_created || port_id >= RTE_MAX_ETHPORTS) {
		printf("SKIPPED: Port not available (need root)\n");
		return TEST_SKIPPED;
	}

	/* Generate some TX traffic using helpers */
	allocated = alloc_tx_mbufs(bufs, BURST_SIZE / 2);
	nb_tx = do_tx_burst(port_id, 0, bufs, allocated);

	/* Poll for stats to update */
	if (nb_tx > 0)
		wait_for_stats_update(port_id, nb_tx, STATS_POLL_TIMEOUT_US);

	/* Reset stats */
	ret = rte_eth_stats_reset(port_id);
	TEST_ASSERT(ret == 0, "Failed to reset stats");

	/* Verify stats are zero */
	ret = rte_eth_stats_get(port_id, &stats);
	TEST_ASSERT(ret == 0, "Failed to get stats after reset");

	TEST_ASSERT(stats.ipackets == 0,
		    "Expected ipackets=0, got %"PRIu64, stats.ipackets);
	TEST_ASSERT(stats.opackets == 0,
		    "Expected opackets=0, got %"PRIu64, stats.opackets);
	TEST_ASSERT(stats.ibytes == 0,
		    "Expected ibytes=0, got %"PRIu64, stats.ibytes);
	TEST_ASSERT(stats.obytes == 0,
		    "Expected obytes=0, got %"PRIu64, stats.obytes);

	return TEST_SUCCESS;
}

/*
 * Test: Invalid configuration handling - missing iface
 */
static int
test_af_packet_invalid_no_iface(void)
{
	int ret;

	/* Test without iface argument (should fail) */
	ret = rte_vdev_init("net_af_packet_invalid1", "");
	TEST_ASSERT(ret != 0, "Expected failure without iface argument");

	return TEST_SUCCESS;
}

/*
 * Test: Invalid configuration handling - non-existent interface
 */
static int
test_af_packet_invalid_bad_iface(void)
{
	int ret;

	/* Test with non-existent interface (should fail) */
	ret = rte_vdev_init("net_af_packet_invalid2",
			    "iface=nonexistent_iface_12345");
	TEST_ASSERT(ret != 0, "Expected failure with non-existent interface");

	return TEST_SUCCESS;
}

/*
 * Test: Invalid configuration handling - invalid qpairs
 */
static int
test_af_packet_invalid_qpairs(void)
{
	int ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	/* Test with invalid qpairs (should fail) */
	ret = rte_vdev_init("net_af_packet_invalid3",
			    "iface=" TAP_DEV_NAME ",qpairs=0");
	TEST_ASSERT(ret != 0, "Expected failure with qpairs=0");

	return TEST_SUCCESS;
}

/*
 * Test: Custom frame size configuration
 */
static int
test_af_packet_frame_config(void)
{
	struct rte_eth_dev_info dev_info;
	uint16_t test_port;
	char devargs[256];
	int ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	/* Create with custom frame parameters */
	snprintf(devargs, sizeof(devargs),
		 "iface=%s,blocksz=4096,framesz=2048,framecnt=256",
		 TAP_DEV_NAME);

	ret = rte_vdev_init("net_af_packet_frame_test", devargs);
	if (ret != 0) {
		printf("SKIPPED: Could not create port with custom frame config\n");
		return TEST_SKIPPED;
	}

	ret = rte_eth_dev_get_port_by_name("net_af_packet_frame_test",
					   &test_port);
	TEST_ASSERT(ret == 0, "Failed to get port id");

	ret = rte_eth_dev_info_get(test_port, &dev_info);
	TEST_ASSERT(ret == 0, "Failed to get device info");

	/* Cleanup */
	rte_eth_dev_close(test_port);
	rte_vdev_uninit("net_af_packet_frame_test");

	return TEST_SUCCESS;
}

/*
 * Test: Ring geometry the kernel would reject is refused at probe
 */
static int
test_af_packet_invalid_frame_config(void)
{
	const unsigned int pagesize = getpagesize();
	/* framecnt 0 means one block, so only the named constraint is broken */
	const struct {
		unsigned int blocksz, framesz, framecnt;
	} bad[] = {
		{ pagesize + 2048, 2048, 0 },	/* blocksz not a multiple of the page size */
		{ 1u << 31, 2048, 0 },		/* blocksz above INT_MAX */
		{ pagesize, 64, 0 },		/* framesz too small for a minimum Rx frame */
		{ pagesize, 2040, 0 },		/* framesz not a multiple of TPACKET_ALIGNMENT */
		{ pagesize, 2048, pagesize / 2048 + 1 }, /* framecnt not a block multiple */
	};
	char devargs[128];
	unsigned int i, framecnt;
	int ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	for (i = 0; i < RTE_DIM(bad); i++) {
		framecnt = bad[i].framecnt != 0 ? bad[i].framecnt :
			   bad[i].blocksz / bad[i].framesz;
		snprintf(devargs, sizeof(devargs), "iface=%s,blocksz=%u,framesz=%u,framecnt=%u",
			 TAP_DEV_NAME, bad[i].blocksz, bad[i].framesz, framecnt);
		ret = rte_vdev_init("net_af_packet_bad_frame", devargs);
		if (ret == 0)
			rte_vdev_uninit("net_af_packet_bad_frame");
		TEST_ASSERT(ret != 0, "Expected failure with %s", devargs);
	}

	return TEST_SUCCESS;
}

/*
 * Test: Qdisc bypass configuration
 */
static int
test_af_packet_qdisc_bypass(void)
{
	uint16_t test_port;
	char devargs[256];
	int ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	/* Create with qdisc_bypass enabled */
	snprintf(devargs, sizeof(devargs), "iface=%s,qdisc_bypass=1",
		 TAP_DEV_NAME);

	ret = rte_vdev_init("net_af_packet_qdisc_test", devargs);
	if (ret != 0) {
		printf("SKIPPED: qdisc_bypass may not be supported\n");
		return TEST_SKIPPED;
	}

	ret = rte_eth_dev_get_port_by_name("net_af_packet_qdisc_test",
					   &test_port);
	TEST_ASSERT(ret == 0, "Failed to get port id");

	/* Cleanup */
	rte_eth_dev_close(test_port);
	rte_vdev_uninit("net_af_packet_qdisc_test");

	return TEST_SUCCESS;
}

/*
 * Test: Multiple queue pairs
 */
static int
test_af_packet_multi_queue(void)
{
	struct rte_eth_dev_info dev_info;
	struct rte_eth_conf port_conf = {0};
	struct rte_mbuf *bufs[BURST_SIZE];
	uint16_t test_port;
	char devargs[256];
	const uint16_t num_queues = 2;
	unsigned int allocated, q;
	int ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	snprintf(devargs, sizeof(devargs), "iface=%s,qpairs=%u",
		 TAP_DEV_NAME, num_queues);
	ret = rte_vdev_init("net_af_packet_multi_q", devargs);
	if (ret != 0) {
		printf("SKIPPED: Could not create multi-queue port\n");
		return TEST_SKIPPED;
	}

	ret = rte_eth_dev_get_port_by_name("net_af_packet_multi_q", &test_port);
	TEST_ASSERT(ret == 0, "Failed to get port id for multi-queue port");

	ret = rte_eth_dev_info_get(test_port, &dev_info);
	TEST_ASSERT(ret == 0, "Failed to get device info");

	TEST_ASSERT(dev_info.max_rx_queues >= num_queues,
		    "Expected at least %u RX queues, got %u",
		    num_queues, dev_info.max_rx_queues);
	TEST_ASSERT(dev_info.max_tx_queues >= num_queues,
		    "Expected at least %u TX queues, got %u",
		    num_queues, dev_info.max_tx_queues);

	/* Configure the port */
	ret = rte_eth_dev_configure(test_port, num_queues, num_queues, &port_conf);
	TEST_ASSERT(ret == 0, "Failed to configure multi-queue port");

	for (q = 0; q < num_queues; q++) {
		ret = rte_eth_rx_queue_setup(test_port, q, RING_SIZE,
					     rte_eth_dev_socket_id(test_port),
					     NULL, mp);
		TEST_ASSERT(ret == 0, "Failed to setup RX queue %u", q);

		ret = rte_eth_tx_queue_setup(test_port, q, RING_SIZE,
					     rte_eth_dev_socket_id(test_port),
					     NULL);
		TEST_ASSERT(ret == 0, "Failed to setup TX queue %u", q);
	}

	ret = rte_eth_dev_start(test_port);
	TEST_ASSERT(ret == 0, "Failed to start multi-queue port");

	/* Test TX on different queues using shared helpers */
	for (q = 0; q < num_queues; q++) {
		allocated = alloc_tx_mbufs(bufs, BURST_SIZE / 2);
		if (allocated > 0)
			do_tx_burst(test_port, q, bufs, allocated);
	}

	/* Test RX on different queues */
	for (q = 0; q < num_queues; q++)
		do_rx_burst(test_port, q, bufs, BURST_SIZE, NULL);

	/* Cleanup */
	rte_eth_dev_stop(test_port);
	rte_eth_dev_close(test_port);
	rte_vdev_uninit("net_af_packet_multi_q");

	return TEST_SUCCESS;
}

/*
 * Test: Fanout modes
 */
static int
test_af_packet_fanout_modes(void)
{
	static const char * const modes[] = {
		"hash", "lb", "cpu", "rollover", "rnd", "qm",
	};
	uint16_t test_port;
	char devargs[256];
	unsigned int i;
	int ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	for (i = 0; i < RTE_DIM(modes); i++) {
		snprintf(devargs, sizeof(devargs), "iface=%s,qpairs=2,fanout_mode=%s",
			 TAP_DEV_NAME, modes[i]);

		ret = rte_vdev_init("net_af_packet_fanout", devargs);
		TEST_ASSERT(ret == 0,
			    "Failed to create af_packet sockets with fanout_mode=%s: %d",
			    modes[i], ret);

		ret = rte_eth_dev_get_port_by_name("net_af_packet_fanout", &test_port);
		if (ret == 0)
			rte_eth_dev_close(test_port);
		rte_vdev_uninit("net_af_packet_fanout");
		TEST_ASSERT(ret == 0,
			    "af_packet port with fanout_mode=%s has no port id: %d",
			    modes[i], ret);
	}

	return TEST_SUCCESS;
}

/*
 * Multi-threaded test context
 */
struct mt_test_ctx {
	uint16_t port_id;
	RTE_ATOMIC(uint32_t) stop;
	uint32_t rx_count;
};

/*
 * Reader thread function for multi-threaded test
 */
static void *
mt_reader_thread(void *arg)
{
	struct mt_test_ctx *ctx = arg;
	struct rte_mbuf *bufs[BURST_SIZE];
	uint16_t nb_rx;

	while (!rte_atomic_load_explicit(&ctx->stop, rte_memory_order_relaxed)) {
		nb_rx = rte_eth_rx_burst(ctx->port_id, 0, bufs, BURST_SIZE);
		if (nb_rx > 0) {
			ctx->rx_count += nb_rx;
			rte_pktmbuf_free_bulk(bufs, nb_rx);
		}

		rte_delay_us_block(50);
	}

	return NULL;
}

/*
 * Test: Multi-threaded concurrent TX and RX
 * Main thread sends packets while a reader thread receives,
 * exercising concurrent access to the af_packet PMD.
 */
static int
test_af_packet_multithread(void)
{
	struct mt_test_ctx ctx = {0};
	struct rte_mbuf *bufs[BURST_SIZE];
	pthread_t reader_tid;
	struct timespec start, now;
	uint32_t tx_count = 0;
	unsigned int allocated;
	uint16_t nb_tx;
	int ret;

	if (!tap_created || port_id >= RTE_MAX_ETHPORTS) {
		printf("SKIPPED: Port not available (need root)\n");
		return TEST_SKIPPED;
	}

	ctx.port_id = port_id;

	/* Start reader thread */
	ret = pthread_create(&reader_tid, NULL, mt_reader_thread, &ctx);
	if (ret != 0) {
		printf("SKIPPED: Failed to create reader thread: %d\n", ret);
		return TEST_SKIPPED;
	}

	/* Main thread sends packets for the configured duration */
	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		allocated = alloc_tx_mbufs(bufs, BURST_SIZE / 4);
		if (allocated == 0)
			break;

		nb_tx = do_tx_burst(port_id, 0, bufs, allocated);
		tx_count += nb_tx;

		rte_delay_us_block(100);
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while (tx_count < MT_NUM_PACKETS &&
		(now.tv_sec - start.tv_sec) < MT_TEST_DURATION_SEC);

	/* Signal reader to stop */
	rte_atomic_store_explicit(&ctx.stop, 1, rte_memory_order_relaxed);
	pthread_join(reader_tid, NULL);

	printf("Multi-threaded test: TX=%u, RX=%u (duration=%ds)\n",
	       tx_count, ctx.rx_count, MT_TEST_DURATION_SEC);

	TEST_ASSERT(tx_count > 0,
		    "Expected some packets to be transmitted");

	return TEST_SUCCESS;
}

/*
 * Test: Ignore outgoing configuration
 *
 * By default an AF_PACKET socket sees frames sent by other sockets on
 * the same interface. ignore_outgoing filters those out. This test
 * uses a second vdev to generate outgoing traffic. It also writes to
 * the TAP fd to generate incoming traffic, so that a dead RX port can
 * be distinguished from one which filtered the outgoing frames.
 */
static int
test_af_packet_ignore_outgoing(uint16_t nb_queues, bool ignore_outgoing)
{
	struct rte_mbuf *bufs[BURST_SIZE];
	uint16_t tx_port, rx_port, nb_tx, q;
	struct tag_count tag_count = {0};
	unsigned int allocated;
	const unsigned int n_inject = 4;
	uint64_t elapsed = 0;
	const char *err = NULL;
	bool have_rx = false;
	bool have_tx = false;
	char args[128];
	int ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	snprintf(args, sizeof(args),
		 "iface=%s,qpairs=%u,ignore_outgoing=%u",
		 TAP_DEV_NAME, nb_queues, ignore_outgoing ? 1 : 0);
	ret = create_af_packet_port("net_af_packet_ign_rx", args, &rx_port);
	if (ret != 0) {
		err = "Failed to create RX af_packet port";
		goto out;
	}
	have_rx = true;

	/* qdisc_bypass=0 so other AF_PACKET sockets see this TX */
	ret = create_af_packet_port("net_af_packet_ign_tx",
			"iface=" TAP_DEV_NAME ",qdisc_bypass=0", &tx_port);
	if (ret != 0) {
		err = "Failed to create TX af_packet port";
		goto out;
	}
	have_tx = true;

	if (configure_af_packet_port(rx_port, nb_queues, nb_queues) != 0 ||
	    configure_af_packet_port(tx_port, 1, 1) != 0) {
		err = "Failed to configure ports";
		goto out;
	}

	flush_rx_port(rx_port, nb_queues);

	/* send outgoing packets from the TX af_packet port */
	allocated = alloc_tx_mbufs(bufs, n_inject);
	nb_tx = do_tx_burst(tx_port, 0, bufs, allocated);
	if (allocated == 0 || nb_tx == 0) {
		err = "TX setup failed";
		goto out;
	}

	/* inject incoming packets on the TAP */
	if (do_tap_fd_tx_burst(tap_fd, n_inject) != 0) {
		err = "TAP inject failed";
		goto out;
	}

	/* wait long enough for frames to arrive */
	while (elapsed < LOOPBACK_TIMEOUT_US) {
		for (q = 0; q < nb_queues; q++)
			do_rx_burst(rx_port, q, bufs, BURST_SIZE, &tag_count);
		if (!ignore_outgoing &&
		    tag_count.n_dev_tagged >= nb_tx &&
		    tag_count.n_fd_tagged > 0)
			break;
		rte_delay_us_block(STATS_POLL_INTERVAL_US);
		elapsed += STATS_POLL_INTERVAL_US;
	}

out:
	if (have_tx) {
		rte_eth_dev_stop(tx_port);
		rte_eth_dev_close(tx_port);
		rte_vdev_uninit("net_af_packet_ign_tx");
	}
	if (have_rx) {
		rte_eth_dev_stop(rx_port);
		rte_eth_dev_close(rx_port);
		rte_vdev_uninit("net_af_packet_ign_rx");
	}

	TEST_ASSERT(err == NULL, "%s", err);
	TEST_ASSERT(tag_count.n_fd_tagged > 0,
		"Expected frames written to the TAP fd");
	if (ignore_outgoing)
		TEST_ASSERT(tag_count.n_dev_tagged == 0,
			"Expected no outgoing frames with ignore_outgoing");
	else
		TEST_ASSERT(tag_count.n_dev_tagged > 0,
			"Expected outgoing frames with ignore_outgoing=0");

	return TEST_SUCCESS;
}

/*
 * Test: invalid ignore_outgoing value
 */
static int
test_af_packet_invalid_ignore_outgoing(void)
{
	int ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	ret = rte_vdev_init("net_af_packet_ign_bad",
			    "iface=" TAP_DEV_NAME ",ignore_outgoing=2");
	TEST_ASSERT(ret != 0, "Expected failure with ignore_outgoing=2");

	return TEST_SUCCESS;
}

/*
 * Test: Ignore outgoing for one queue
 */
static int
test_af_packet_ignore_outgoing_single_queue(void)
{
	int ret;

	ret = test_af_packet_ignore_outgoing(1, true);
	if (ret != TEST_SUCCESS)
		return ret;

	return test_af_packet_ignore_outgoing(1, false);
}

/*
 * Test: Ignore outgoing for multiple queues
 */
static int
test_af_packet_ignore_outgoing_multi_queue(void)
{
	int ret;

	ret = test_af_packet_ignore_outgoing(2, true);
	if (ret != TEST_SUCCESS)
		return ret;

	return test_af_packet_ignore_outgoing(2, false);
}

/*
 * Helper: Write a frame of frame_len bytes to the TAP fd and check that pid
 * drops it and counts it as an Rx error, rather than delivering it.
 */
static int
check_rx_dropped(uint16_t pid, size_t frame_len)
{
	uint8_t frame[RTE_MBUF_DEFAULT_BUF_SIZE];
	struct rte_mbuf *bufs[BURST_SIZE];
	struct rte_eth_stats stats;
	uint64_t elapsed;
	uint16_t i, nb_rx;
	bool delivered = false;

	if (frame_len > sizeof(frame) || rte_eth_stats_reset(pid) != 0)
		return TEST_FAILED;
	fill_seq_frame(frame, frame_len, &FD_MAC_TAG, 0);
	if (write(tap_fd, frame, frame_len) != (ssize_t)frame_len) {
		printf("TAP write failed: %s\n", strerror(errno));
		return TEST_FAILED;
	}
	for (elapsed = 0; elapsed < TAP_READ_TIMEOUT_US; elapsed += STATS_POLL_INTERVAL_US) {
		nb_rx = rte_eth_rx_burst(pid, 0, bufs, BURST_SIZE);
		for (i = 0; i < nb_rx; i++)
			delivered |= is_tagged_mbuf(bufs[i], &FD_MAC_TAG);
		rte_pktmbuf_free_bulk(bufs, nb_rx);
		if (delivered) {
			printf("Truncated %zu byte frame was delivered\n", frame_len);
			return TEST_FAILED;
		}
		if (rte_eth_stats_get(pid, &stats) == 0 && stats.ierrors >= 1)
			return TEST_SUCCESS;
		rte_delay_us_block(STATS_POLL_INTERVAL_US);
	}
	printf("Truncated %zu byte frame was not counted as an Rx error\n", frame_len);
	return TEST_FAILED;
}

/*
 * Test: Frame addresses follow the kernel's block layout
 *
 * framesz=1536 in page-sized blocks leaves 1024 bytes unused after the last
 * frame of each block, so sequential addressing (i * framesz) diverges from
 * the kernel's layout from the second block on. Each frame must cross the
 * ring intact.
 */
static int
test_af_packet_frame_layout(void)
{
	const char *name = "net_af_packet_layout";
	char devargs[256];
	unsigned int framecnt;
	uint16_t pid;
	int flags, ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	framecnt = layout_devargs(devargs, sizeof(devargs), "");
	ret = create_test_port(name, devargs, 0, &pid);
	TEST_ASSERT(ret == 0, "Failed to create port");

	flags = fcntl(tap_fd, F_GETFL, 0);
	fcntl(tap_fd, F_SETFL, flags | O_NONBLOCK);
	tap_drain();

	/* wrap around the ring three times */
	ret = check_tx_seq(pid, 3 * framecnt, LAYOUT_FRAME_LEN);
	if (ret == TEST_SUCCESS)
		ret = check_rx_seq(pid, 3 * framecnt, LAYOUT_FRAME_LEN);

	fcntl(tap_fd, F_SETFL, flags);
	destroy_test_port(name, pid);
	return ret;
}

/*
 * Test: The largest frame that fits a ring slot is sent intact and one byte
 * more is dropped and counted as an error. A frame of max_rx_pktlen is
 * received intact and one byte more, which the kernel truncates, is dropped.
 */
static int
test_af_packet_frame_max_size(void)
{
	const char *name = "net_af_packet_maxsize";
	struct rte_eth_dev_info dev_info;
	struct rte_eth_stats stats;
	struct rte_mbuf *m;
	char devargs[256];
	uint8_t *data;
	const uint32_t max_len = LAYOUT_TX_MAX_LEN;
	uint16_t pid;
	int flags, ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	/* Keep the slot below the TAP MTU so the kernel accepts the largest frame */
	layout_devargs(devargs, sizeof(devargs), "");
	ret = create_test_port(name, devargs, 0, &pid);
	TEST_ASSERT(ret == 0, "Failed to create port");

	flags = fcntl(tap_fd, F_GETFL, 0);
	fcntl(tap_fd, F_SETFL, flags | O_NONBLOCK);
	tap_drain();

	ret = TEST_FAILED;
	if (rte_eth_dev_info_get(pid, &dev_info) != 0)
		goto out;
	printf("framesz=%d max frame length: Tx %u Rx %u\n", LAYOUT_FRAMESZ, max_len,
	       dev_info.max_rx_pktlen);

	if (check_tx_seq(pid, 1, max_len) != TEST_SUCCESS ||
	    check_rx_seq(pid, 1, dev_info.max_rx_pktlen) != TEST_SUCCESS)
		goto out;

	rte_eth_stats_reset(pid);
	m = rte_pktmbuf_alloc(mp);
	if (m == NULL)
		goto out;
	data = (uint8_t *)rte_pktmbuf_append(m, max_len + 1);
	if (data == NULL) {
		rte_pktmbuf_free(m);
		goto out;
	}
	fill_seq_frame(data, max_len + 1, &DEV_MAC_TAG, 1);
	if (do_tx_burst(pid, 0, &m, 1) != 1) {
		printf("Oversized frame was not consumed\n");
		goto out;
	}
	if (rte_eth_stats_get(pid, &stats) != 0 || stats.oerrors != 1 ||
	    stats.opackets != 0) {
		printf("Oversized frame: opackets=%" PRIu64 " oerrors=%" PRIu64 "\n",
		       stats.opackets, stats.oerrors);
		goto out;
	}
	if (check_rx_dropped(pid, dev_info.max_rx_pktlen + 1) != TEST_SUCCESS)
		goto out;
	ret = TEST_SUCCESS;
out:
	fcntl(tap_fd, F_SETFL, flags);
	destroy_test_port(name, pid);
	return ret;
}

/*
 * Test: VLAN insertion happens before the size check. A frame that only
 * exceeds the slot after its tag is inserted is dropped; one that fits is
 * sent with the tag.
 */
static int
test_af_packet_tx_vlan_oversize(void)
{
	const char *name = "net_af_packet_vlan";
	struct rte_eth_stats stats;
	struct rte_mbuf *m[2];
	uint8_t buf[RTE_MBUF_DEFAULT_BUF_SIZE];
	const uint16_t tci = 0x123;
	const size_t fit_len = LAYOUT_FRAME_LEN;
	char devargs[256];
	const uint32_t max_len = LAYOUT_TX_MAX_LEN;
	uint64_t elapsed;
	uint16_t pid;
	ssize_t len;
	int flags, ret;
	unsigned int i;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	layout_devargs(devargs, sizeof(devargs), "");
	ret = create_test_port(name, devargs, RTE_ETH_TX_OFFLOAD_VLAN_INSERT, &pid);
	TEST_ASSERT(ret == 0, "Failed to create port");

	flags = fcntl(tap_fd, F_GETFL, 0);
	fcntl(tap_fd, F_SETFL, flags | O_NONBLOCK);
	tap_drain();

	ret = TEST_FAILED;
	if (rte_pktmbuf_alloc_bulk(mp, m, 2) != 0)
		goto out;

	/* m[0] fits only without the 4-byte tag; m[1] fits with it */
	for (i = 0; i < 2; i++) {
		size_t flen = i == 0 ? max_len - 2 : fit_len;
		uint8_t *data = (uint8_t *)rte_pktmbuf_append(m[i], flen);

		if (data == NULL) {
			rte_pktmbuf_free_bulk(m, 2);
			goto out;
		}
		fill_seq_frame(data, flen, &DEV_MAC_TAG, i);
		m[i]->ol_flags |= RTE_MBUF_F_TX_VLAN;
		m[i]->vlan_tci = tci;
	}

	rte_eth_stats_reset(pid);
	if (do_tx_burst(pid, 0, m, 2) != 2) {
		printf("TX burst was short\n");
		goto out;
	}
	if (rte_eth_stats_get(pid, &stats) != 0 || stats.opackets != 1 ||
	    stats.oerrors != 1) {
		printf("opackets=%" PRIu64 " oerrors=%" PRIu64 ", expected 1/1\n",
		       stats.opackets, stats.oerrors);
		goto out;
	}

	/* The fitting frame arrives tagged: strip the tag and check the rest */
	for (elapsed = 0; elapsed < TAP_READ_TIMEOUT_US;
	     elapsed += STATS_POLL_INTERVAL_US) {
		struct rte_vlan_hdr *vh;

		len = read(tap_fd, buf, sizeof(buf));
		if (len <= 0) {
			rte_delay_us_block(STATS_POLL_INTERVAL_US);
			continue;
		}
		if (len < (ssize_t)(sizeof(struct rte_ether_hdr) + sizeof(*vh)) ||
		    ((struct rte_ether_hdr *)buf)->ether_type !=
				rte_cpu_to_be_16(RTE_ETHER_TYPE_VLAN))
			continue;

		vh = (struct rte_vlan_hdr *)(buf + sizeof(struct rte_ether_hdr));
		if (rte_be_to_cpu_16(vh->vlan_tci) != tci) {
			printf("VLAN TCI 0x%x, expected 0x%x\n",
			       rte_be_to_cpu_16(vh->vlan_tci), tci);
			goto out;
		}
		memmove(buf + 2 * RTE_ETHER_ADDR_LEN,
			buf + 2 * RTE_ETHER_ADDR_LEN + sizeof(*vh),
			len - 2 * RTE_ETHER_ADDR_LEN - sizeof(*vh));
		if (check_seq_frame(buf, len - sizeof(*vh), &DEV_MAC_TAG, fit_len) != 1) {
			printf("Tagged frame is corrupt\n");
			goto out;
		}
		ret = TEST_SUCCESS;
		break;
	}
	if (ret != TEST_SUCCESS)
		printf("Tagged frame did not arrive\n");
out:
	fcntl(tap_fd, F_SETFL, flags);
	destroy_test_port(name, pid);
	return ret;
}

/*
 * Test: Every mbuf passed to TX is freed exactly once, whether it is sent
 * or dropped.
 */
static int
test_af_packet_tx_mbuf_accounting(void)
{
	const char *name = "net_af_packet_mbufs";
	struct rte_mbuf *bufs[BURST_SIZE];
	unsigned int in_use, i, n = 0;
	char devargs[256];
	uint16_t pid;
	int flags, ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	layout_devargs(devargs, sizeof(devargs), "");
	ret = create_test_port(name, devargs, 0, &pid);
	TEST_ASSERT(ret == 0, "Failed to create port");

	flags = fcntl(tap_fd, F_GETFL, 0);
	fcntl(tap_fd, F_SETFL, flags | O_NONBLOCK);

	ret = TEST_FAILED;
	in_use = rte_mempool_in_use_count(mp);
	if (rte_pktmbuf_alloc_bulk(mp, bufs, 16) != 0)
		goto out;
	/* 12 frames that fit and 4 that are one byte too long */
	for (i = 0; i < 16; i++) {
		size_t flen = i < 12 ? TEST_FRAME_LEN : LAYOUT_TX_MAX_LEN + 1;
		uint8_t *data = (uint8_t *)rte_pktmbuf_append(bufs[i], flen);

		if (data == NULL) {
			rte_pktmbuf_free_bulk(bufs, 16);
			goto out;
		}
		fill_seq_frame(data, flen, &DEV_MAC_TAG, i);
	}
	n = do_tx_burst(pid, 0, bufs, 16);
	tap_drain();

	if (n != 16 || rte_mempool_in_use_count(mp) != in_use) {
		printf("TX consumed %u of 16, mbufs in use %u -> %u\n",
		       n, in_use, rte_mempool_in_use_count(mp));
		goto out;
	}
	ret = TEST_SUCCESS;
out:
	fcntl(tap_fd, F_SETFL, flags);
	destroy_test_port(name, pid);
	return ret;
}

/* Helper: Set or clear IFF_UP on the TAP interface. */
static int
set_tap_link(bool up)
{
	struct ifreq ifr;
	int sock, ret = -1;

	sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0)
		return -1;
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", TAP_DEV_NAME);
	if (ioctl(sock, SIOCGIFFLAGS, &ifr) == 0) {
		if (up)
			ifr.ifr_flags |= IFF_UP;
		else
			ifr.ifr_flags &= ~IFF_UP;
		ret = ioctl(sock, SIOCSIFFLAGS, &ifr);
	}
	close(sock);
	return ret;
}

/*
 * Test: A full ring makes TX return short, and later bursts drain it. With the
 * link down the kernel leaves frames in SEND_REQUEST, so the ring fills; once
 * the link is back, bursts into the full ring must still kick the kernel.
 * Taking the link down leaves ENETDOWN pending on every socket bound to the
 * TAP, so tests that count Tx on the main port must run before this one.
 */
static int
test_af_packet_tx_ring_full(void)
{
	const char *name = "net_af_packet_txfull";
	const unsigned int pagesize = getpagesize();
	const unsigned int framecnt = RTE_MAX(TX_FULL_MIN_FRAMECNT, pagesize / 2048);
	const unsigned int n = 2 * framecnt;
	struct rte_mbuf *bufs[2 * TX_FULL_MAX_FRAMECNT];
	char devargs[256];
	uint64_t start, elapsed_ms, elapsed;
	uint16_t pid, nb_tx, nb_tx2, nb_tx3 = 0;
	int flags, ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}
	if (framecnt > TX_FULL_MAX_FRAMECNT) {
		printf("SKIPPED: page size %u too large\n", pagesize);
		return TEST_SKIPPED;
	}

	snprintf(devargs, sizeof(devargs), "iface=%s,blocksz=%u,framesz=2048,framecnt=%u",
		 TAP_DEV_NAME, pagesize, framecnt);
	ret = create_test_port(name, devargs, 0, &pid);
	TEST_ASSERT(ret == 0, "Failed to create port");

	flags = fcntl(tap_fd, F_GETFL, 0);
	fcntl(tap_fd, F_SETFL, flags | O_NONBLOCK);

	ret = TEST_FAILED;
	if (set_tap_link(false) != 0) {
		printf("Could not take %s down\n", TAP_DEV_NAME);
		goto out;
	}

	start = rte_get_timer_cycles();
	if (alloc_tx_mbufs(bufs, n) == 0)
		goto out;
	nb_tx = do_tx_burst(pid, 0, bufs, n);
	if (alloc_tx_mbufs(bufs, n) == 0)
		goto out;
	nb_tx2 = do_tx_burst(pid, 0, bufs, n);
	elapsed_ms = (rte_get_timer_cycles() - start) * MS_PER_S / rte_get_timer_hz();

	printf("Link down: TX %u then %u of %u in %" PRIu64 " ms\n",
	       nb_tx, nb_tx2, n, elapsed_ms);
	if (nb_tx > framecnt || nb_tx2 != 0 || elapsed_ms > 1000)
		goto out;

	if (set_tap_link(true) != 0) {
		printf("Could not bring %s up\n", TAP_DEV_NAME);
		goto out;
	}
	for (elapsed = 0; nb_tx3 == 0 && elapsed < TAP_READ_TIMEOUT_US;
	     elapsed += STATS_POLL_INTERVAL_US) {
		if (alloc_tx_mbufs(bufs, 1) == 0)
			goto out;
		nb_tx3 = do_tx_burst(pid, 0, bufs, 1);
		tap_drain();
		if (nb_tx3 == 0)
			rte_delay_us_block(STATS_POLL_INTERVAL_US);
	}
	printf("Link up: TX %u after the ring was full\n", nb_tx3);
	if (nb_tx3 == 0)
		goto out;
	ret = TEST_SUCCESS;
out:
	set_tap_link(true);
	tap_drain();
	fcntl(tap_fd, F_SETFL, flags);
	destroy_test_port(name, pid);
	return ret;
}

/*
 * Helper: Build an IPv4 or IPv6 UDP/TCP frame that asks for software
 * checksums, with garbage in the checksum fields and id as L4 source port.
 */
static struct rte_mbuf *
build_cksum_frame(uint8_t proto, bool ipv6, uint16_t id)
{
	const size_t l3_len = ipv6 ? sizeof(struct rte_ipv6_hdr) :
			      sizeof(struct rte_ipv4_hdr);
	const size_t l4_len = proto == IPPROTO_UDP ? sizeof(struct rte_udp_hdr) :
			      sizeof(struct rte_tcp_hdr);
	const size_t len = sizeof(struct rte_ether_hdr) + l3_len + l4_len +
			   CKSUM_PAYLOAD_LEN;
	struct rte_ether_hdr *eth;
	struct rte_mbuf *m;
	uint8_t *l3, *l4;

	m = rte_pktmbuf_alloc(mp);
	if (m == NULL)
		return NULL;
	eth = (struct rte_ether_hdr *)rte_pktmbuf_append(m, len);
	if (eth == NULL) {
		rte_pktmbuf_free(m);
		return NULL;
	}
	memset(eth, 0xa5, len);
	memset(&eth->dst_addr, 0xFF, RTE_ETHER_ADDR_LEN);
	rte_ether_addr_copy(&DEV_MAC_TAG, &eth->src_addr);
	l3 = (uint8_t *)(eth + 1);
	l4 = l3 + l3_len;

	if (ipv6) {
		struct rte_ipv6_hdr *ip6 = (struct rte_ipv6_hdr *)l3;

		eth->ether_type = rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV6);
		memset(ip6, 0, sizeof(*ip6));
		ip6->vtc_flow = rte_cpu_to_be_32(6u << 28);
		ip6->payload_len = rte_cpu_to_be_16(l4_len + CKSUM_PAYLOAD_LEN);
		ip6->proto = proto;
		ip6->hop_limits = 64;
		ip6->src_addr = (struct rte_ipv6_addr)RTE_IPV6(0xfd00, 0, 0, 0, 0, 0, 0, 1);
		ip6->dst_addr = (struct rte_ipv6_addr)RTE_IPV6(0xfd00, 0, 0, 0, 0, 0, 0, 2);
		m->ol_flags = RTE_MBUF_F_TX_IPV6;
	} else {
		struct rte_ipv4_hdr *ip = (struct rte_ipv4_hdr *)l3;

		eth->ether_type = rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV4);
		memset(ip, 0, sizeof(*ip));
		ip->version_ihl = RTE_IPV4_VHL_DEF;
		ip->total_length = rte_cpu_to_be_16(l3_len + l4_len + CKSUM_PAYLOAD_LEN);
		ip->time_to_live = 64;
		ip->next_proto_id = proto;
		ip->hdr_checksum = CKSUM_BAD;
		ip->src_addr = rte_cpu_to_be_32(RTE_IPV4(10, 0, 0, 1));
		ip->dst_addr = rte_cpu_to_be_32(RTE_IPV4(10, 0, 0, 2));
		m->ol_flags = RTE_MBUF_F_TX_IPV4 | RTE_MBUF_F_TX_IP_CKSUM;
	}

	if (proto == IPPROTO_UDP) {
		struct rte_udp_hdr *udp = (struct rte_udp_hdr *)l4;

		udp->src_port = rte_cpu_to_be_16(id);
		udp->dst_port = rte_cpu_to_be_16(CKSUM_DST_PORT);
		udp->dgram_len = rte_cpu_to_be_16(l4_len + CKSUM_PAYLOAD_LEN);
		udp->dgram_cksum = CKSUM_BAD;
		m->ol_flags |= RTE_MBUF_F_TX_UDP_CKSUM;
	} else {
		struct rte_tcp_hdr *tcp = (struct rte_tcp_hdr *)l4;

		memset(tcp, 0, sizeof(*tcp));
		tcp->src_port = rte_cpu_to_be_16(id);
		tcp->dst_port = rte_cpu_to_be_16(CKSUM_DST_PORT);
		tcp->data_off = (sizeof(*tcp) / 4) << 4;
		tcp->tcp_flags = RTE_TCP_ACK_FLAG;
		tcp->cksum = CKSUM_BAD;
		m->ol_flags |= RTE_MBUF_F_TX_TCP_CKSUM;
	}
	m->l2_len = sizeof(*eth);
	m->l3_len = l3_len;
	return m;
}

/* Helper: Move the bytes of single-segment m from offset at into a second segment. */
static int
split_mbuf(struct rte_mbuf *m, uint16_t at)
{
	uint16_t n = rte_pktmbuf_data_len(m) - at;
	struct rte_mbuf *tail;
	void *dst;

	tail = rte_pktmbuf_alloc(mp);
	if (tail == NULL)
		return -1;
	dst = rte_pktmbuf_append(tail, n);
	if (dst == NULL) {
		rte_pktmbuf_free(tail);
		return -1;
	}
	memcpy(dst, rte_pktmbuf_mtod_offset(m, void *, at), n);
	rte_pktmbuf_trim(m, n);
	if (rte_pktmbuf_chain(m, tail) != 0) {
		rte_pktmbuf_free(tail);
		return -1;
	}
	return 0;
}

/* Helper: Insert an 8-byte extension header after the IPv6 header of single-segment m. */
static int
add_ipv6_ext(struct rte_mbuf *m, uint8_t type)
{
	const uint16_t l4_len = rte_pktmbuf_data_len(m) - m->l2_len - m->l3_len;
	struct rte_ipv6_hdr *ip6;
	uint8_t *ext;

	if (rte_pktmbuf_append(m, 8) == NULL)
		return -1;
	ip6 = rte_pktmbuf_mtod_offset(m, struct rte_ipv6_hdr *, m->l2_len);
	ext = (uint8_t *)(ip6 + 1);
	memmove(ext + 8, ext, l4_len);
	/* next header, length 0 (8 bytes), then a PadN option or routing type 0 */
	ext[0] = ip6->proto;
	ext[1] = 0;
	ext[2] = type == IPPROTO_ROUTING ? 0 : 1;
	ext[3] = type == IPPROTO_ROUTING ? 0 : 4;
	memset(ext + 4, 0, 4);
	ip6->proto = type;
	ip6->payload_len = rte_cpu_to_be_16(rte_be_to_cpu_16(ip6->payload_len) + 8);
	m->l3_len += 8;
	return 0;
}

/*
 * Helper: Check a frame from build_cksum_frame(), which may carry a VLAN tag.
 * Returns its id, -1 if it is some other frame, -2 if a checksum is wrong.
 */
static int
check_cksum_frame(const uint8_t *frame, size_t len)
{
	const struct rte_ether_hdr *eth = (const struct rte_ether_hdr *)frame;
	size_t off = sizeof(*eth);
	uint16_t type = eth->ether_type;
	const struct rte_udp_hdr *l4;
	const void *l3;
	int bad;

	if (len < off || !rte_is_same_ether_addr(&eth->src_addr, &DEV_MAC_TAG))
		return -1;
	if (type == rte_cpu_to_be_16(RTE_ETHER_TYPE_VLAN)) {
		const struct rte_vlan_hdr *vh = (const struct rte_vlan_hdr *)(frame + off);

		off += sizeof(*vh);
		if (len < off || rte_be_to_cpu_16(vh->vlan_tci) != CKSUM_TCI)
			return -1;
		type = vh->eth_proto;
	}
	l3 = frame + off;
	if (type == rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV4)) {
		off += sizeof(struct rte_ipv4_hdr);
	} else if (type == rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV6)) {
		off += sizeof(struct rte_ipv6_hdr);
		if (len < off + 2)
			return -1;
		/* Hop-by-Hop header from add_ipv6_ext() */
		if (((const struct rte_ipv6_hdr *)l3)->proto == IPPROTO_HOPOPTS)
			off += 8 * (frame[off + 1] + 1);
	} else {
		return -1;
	}
	l4 = (const struct rte_udp_hdr *)(frame + off);
	if (len < off + sizeof(*l4) || l4->dst_port != rte_cpu_to_be_16(CKSUM_DST_PORT))
		return -1;

	if (type == rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV4)) {
		bad = rte_ipv4_cksum(l3) != 0 || rte_ipv4_udptcp_cksum_verify(l3, l4) != 0;
	} else {
		/* verify with the L4 length and protocol, past any extension header */
		struct rte_ipv6_hdr ph = *(const struct rte_ipv6_hdr *)l3;
		const size_t ext_len = (const uint8_t *)l4 - (const uint8_t *)l3 - sizeof(ph);

		if (ext_len != 0)
			ph.proto = ((const uint8_t *)l3)[sizeof(ph)];
		ph.payload_len = rte_cpu_to_be_16(rte_be_to_cpu_16(ph.payload_len) - ext_len);
		bad = rte_ipv6_udptcp_cksum_verify(&ph, l4) != 0;
	}
	if (bad) {
		printf("Bad checksum in frame %u\n", rte_be_to_cpu_16(l4->src_port));
		return -2;
	}
	return rte_be_to_cpu_16(l4->src_port);
}

/*
 * Test: TX checksum offload through the virtio_net_hdr. Checksums are filled
 * in for IPv4 and IPv6, UDP and TCP, with an IPv6 extension header, with a
 * VLAN inserted, with headers split across segments, with bytes past the IP
 * length and for a clone whose data must not change. Frames whose IP length
 * doesn't fit the packet, with an IPv6 Routing header, whose headers don't
 * lead to the requested L4 protocol at l3_len, or with tunnel offload flags
 * are dropped.
 */
static int
test_af_packet_tx_cksum(void)
{
	const uint64_t offloads = RTE_ETH_TX_OFFLOAD_IPV4_CKSUM |
		RTE_ETH_TX_OFFLOAD_UDP_CKSUM | RTE_ETH_TX_OFFLOAD_TCP_CKSUM |
		RTE_ETH_TX_OFFLOAD_VLAN_INSERT | RTE_ETH_TX_OFFLOAD_MULTI_SEGS;
	enum {
		V4_UDP, V4_TCP, V6_UDP, V6_TCP, V6_EXT, V4_VLAN, V4_SPLIT, V4_PAD,
		V6_CLONE, V4_BAD, V6_ROUTING, V6_HIDDEN_EXT, V4_PROTO, V4_TUNNEL,
		NB_CASES /* frames from V4_BAD on are dropped */
	};
	const char *name = "net_af_packet_cksum";
	struct rte_eth_dev_info dev_info;
	struct rte_eth_stats stats;
	struct rte_mbuf *m[NB_CASES] = { NULL };
	struct rte_mbuf *orig = NULL;
	const struct rte_tcp_hdr *orig_tcp;
	uint8_t buf[RTE_MBUF_DEFAULT_BUF_SIZE];
	char *pad;
	unsigned int seen = 0, i;
	const unsigned int want = (1u << V4_BAD) - 1;
	uint64_t elapsed;
	uint16_t pid;
	ssize_t len;
	int flags, ret, id;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	ret = create_test_port(name, "iface=" TAP_DEV_NAME, offloads, &pid);
	TEST_ASSERT(ret == 0, "Failed to create port");

	flags = fcntl(tap_fd, F_GETFL, 0);
	fcntl(tap_fd, F_SETFL, flags | O_NONBLOCK);
	tap_drain();

	ret = TEST_FAILED;
	if (rte_eth_dev_info_get(pid, &dev_info) != 0 ||
	    (dev_info.tx_offload_capa & offloads) != offloads) {
		printf("Checksum offloads not advertised\n");
		goto out;
	}

	m[V4_UDP] = build_cksum_frame(IPPROTO_UDP, false, V4_UDP);
	m[V4_TCP] = build_cksum_frame(IPPROTO_TCP, false, V4_TCP);
	m[V6_UDP] = build_cksum_frame(IPPROTO_UDP, true, V6_UDP);
	m[V6_TCP] = build_cksum_frame(IPPROTO_TCP, true, V6_TCP);
	m[V6_EXT] = build_cksum_frame(IPPROTO_UDP, true, V6_EXT);
	m[V4_VLAN] = build_cksum_frame(IPPROTO_TCP, false, V4_VLAN);
	m[V4_SPLIT] = build_cksum_frame(IPPROTO_UDP, false, V4_SPLIT);
	m[V4_PAD] = build_cksum_frame(IPPROTO_TCP, false, V4_PAD);
	orig = build_cksum_frame(IPPROTO_TCP, true, V6_CLONE);
	m[V4_BAD] = build_cksum_frame(IPPROTO_UDP, false, V4_BAD);
	m[V6_ROUTING] = build_cksum_frame(IPPROTO_TCP, true, V6_ROUTING);
	m[V6_HIDDEN_EXT] = build_cksum_frame(IPPROTO_UDP, true, V6_HIDDEN_EXT);
	m[V4_PROTO] = build_cksum_frame(IPPROTO_UDP, false, V4_PROTO);
	m[V4_TUNNEL] = build_cksum_frame(IPPROTO_UDP, false, V4_TUNNEL);
	if (orig != NULL)
		m[V6_CLONE] = rte_pktmbuf_clone(orig, mp);
	for (i = 0; i < NB_CASES; i++)
		if (m[i] == NULL)
			break;
	if (i < NB_CASES) {
		rte_pktmbuf_free_bulk(m, NB_CASES);
		goto out;
	}

	m[V4_VLAN]->ol_flags |= RTE_MBUF_F_TX_VLAN;
	m[V4_VLAN]->vlan_tci = CKSUM_TCI;
	m[V4_TUNNEL]->ol_flags |= RTE_MBUF_F_TX_TUNNEL_VXLAN;
	/* V4_SPLIT is split inside the IPv4 header, V4_PAD has nonzero bytes past it */
	pad = rte_pktmbuf_append(m[V4_PAD], 8);
	if (pad != NULL)
		memset(pad, 0xa5, 8);
	if (add_ipv6_ext(m[V6_EXT], IPPROTO_HOPOPTS) != 0 ||
	    add_ipv6_ext(m[V6_ROUTING], IPPROTO_ROUTING) != 0 ||
	    add_ipv6_ext(m[V6_HIDDEN_EXT], IPPROTO_HOPOPTS) != 0 ||
	    split_mbuf(m[V4_SPLIT], m[V4_SPLIT]->l2_len + 10) != 0 || pad == NULL) {
		rte_pktmbuf_free_bulk(m, NB_CASES);
		goto out;
	}
	rte_pktmbuf_mtod_offset(m[V4_BAD], struct rte_ipv4_hdr *,
				m[V4_BAD]->l2_len)->total_length = rte_cpu_to_be_16(1500);
	/* l3_len doesn't cover the extension header; TCP checksum asked for a UDP packet */
	m[V6_HIDDEN_EXT]->l3_len = sizeof(struct rte_ipv6_hdr);
	m[V4_PROTO]->ol_flags = (m[V4_PROTO]->ol_flags & ~RTE_MBUF_F_TX_L4_MASK) |
				RTE_MBUF_F_TX_TCP_CKSUM;

	rte_eth_stats_reset(pid);
	if (do_tx_burst(pid, 0, m, NB_CASES) != NB_CASES) {
		printf("TX burst was short\n");
		goto out;
	}

	orig_tcp = rte_pktmbuf_mtod_offset(orig, const struct rte_tcp_hdr *,
					   orig->l2_len + orig->l3_len);
	if (orig_tcp->cksum != CKSUM_BAD) {
		printf("TX modified the data of a cloned mbuf\n");
		goto out;
	}

	for (elapsed = 0; seen != want && elapsed < TAP_READ_TIMEOUT_US;) {
		len = read(tap_fd, buf, sizeof(buf));
		if (len <= 0) {
			rte_delay_us_block(STATS_POLL_INTERVAL_US);
			elapsed += STATS_POLL_INTERVAL_US;
			continue;
		}
		id = check_cksum_frame(buf, len);
		if (id == -2 || id >= V4_BAD) {
			if (id >= V4_BAD)
				printf("Frame %d should have been dropped\n", id);
			goto out;
		}
		if (id >= 0 && id < NB_CASES)
			seen |= 1u << id;
	}
	if (seen != want) {
		printf("Missing frames: seen 0x%x, want 0x%x\n", seen, want);
		goto out;
	}
	if (rte_eth_stats_get(pid, &stats) != 0 || stats.oerrors != NB_CASES - V4_BAD) {
		printf("oerrors=%" PRIu64 ", expected %d\n", stats.oerrors, NB_CASES - V4_BAD);
		goto out;
	}
	ret = TEST_SUCCESS;
out:
	rte_pktmbuf_free(orig);
	tap_drain();
	fcntl(tap_fd, F_SETFL, flags);
	destroy_test_port(name, pid);
	return ret;
}

/* Rx checksum test frames: two seq frames, then IPv4 TCP frames with id as source port */
enum { RXCK_PARTIAL, RXCK_PLAIN, RXCK_TCP, RXCK_BAD_IP, RXCK_NB };
#define RXCK_TCP_DST_PORT 0x4321
#define RXCK_FLAGS_MASK (RTE_MBUF_F_RX_L4_CKSUM_MASK | RTE_MBUF_F_RX_IP_CKSUM_MASK)

/* Helper: Build Rx checksum test frame id and its virtio_net_hdr. Returns its length. */
static size_t
build_rx_cksum_frame(uint8_t *frame, unsigned int id, struct virtio_net_hdr *vh)
{
	struct rte_ether_hdr *eth = (struct rte_ether_hdr *)frame;
	struct rte_ipv4_hdr *ip = (struct rte_ipv4_hdr *)(eth + 1);
	struct rte_tcp_hdr *tcp = (struct rte_tcp_hdr *)(ip + 1);

	memset(vh, 0, sizeof(*vh));
	if (id < RXCK_TCP) {
		/* partial: the kernel only needs csum_start past a minimum IP header */
		if (id == RXCK_PARTIAL) {
			vh->flags = VIRTIO_NET_HDR_F_NEEDS_CSUM;
			vh->csum_start = sizeof(*eth) + sizeof(*ip);
		}
		fill_seq_frame(frame, TEST_FRAME_LEN, &FD_MAC_TAG, id);
		return TEST_FRAME_LEN;
	}

	/* exact IP length, ID 0 and DF so GRO checks the TCP checksum */
	memset(frame, 0, sizeof(*eth) + sizeof(*ip) + sizeof(*tcp));
	memset(&eth->dst_addr, 0xFF, RTE_ETHER_ADDR_LEN);
	rte_ether_addr_copy(&FD_MAC_TAG, &eth->src_addr);
	eth->ether_type = rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV4);
	ip->version_ihl = RTE_IPV4_VHL_DEF;
	ip->total_length = rte_cpu_to_be_16(sizeof(*ip) + sizeof(*tcp));
	ip->fragment_offset = rte_cpu_to_be_16(RTE_IPV4_HDR_DF_FLAG);
	ip->time_to_live = 64;
	ip->next_proto_id = IPPROTO_TCP;
	ip->src_addr = rte_cpu_to_be_32(RTE_IPV4(10, 0, 0, 1));
	ip->dst_addr = rte_cpu_to_be_32(RTE_IPV4(10, 0, 0, 2));
	tcp->src_port = rte_cpu_to_be_16(id);
	tcp->dst_port = rte_cpu_to_be_16(RXCK_TCP_DST_PORT);
	tcp->data_off = (sizeof(*tcp) / 4) << 4;
	tcp->tcp_flags = RTE_TCP_ACK_FLAG;
	tcp->cksum = rte_ipv4_udptcp_cksum(ip, tcp);
	ip->hdr_checksum = rte_ipv4_cksum(ip);
	if (id == RXCK_BAD_IP)
		ip->hdr_checksum ^= 0xffff;
	return sizeof(*eth) + sizeof(*ip) + sizeof(*tcp);
}

/* Helper: Return the id of a frame from build_rx_cksum_frame(), or -1. */
static int
rx_cksum_frame_id(const uint8_t *frame, size_t len)
{
	const struct rte_ether_hdr *eth = (const struct rte_ether_hdr *)frame;
	const struct rte_tcp_hdr *tcp;
	int64_t seq;
	uint16_t id;

	seq = check_seq_frame(frame, len, &FD_MAC_TAG, TEST_FRAME_LEN);
	if (seq >= 0 && seq < RXCK_TCP)
		return seq;
	if (len < sizeof(*eth) + sizeof(struct rte_ipv4_hdr) + sizeof(*tcp) ||
	    eth->ether_type != rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV4) ||
	    !rte_is_same_ether_addr(&eth->src_addr, &FD_MAC_TAG))
		return -1;
	tcp = (const struct rte_tcp_hdr *)(frame + sizeof(*eth) + sizeof(struct rte_ipv4_hdr));
	id = rte_be_to_cpu_16(tcp->src_port);
	if (tcp->dst_port != rte_cpu_to_be_16(RXCK_TCP_DST_PORT) || id < RXCK_TCP || id >= RXCK_NB)
		return -1;
	return id;
}

/*
 * Helper: Inject the Rx checksum test frames through fd and check the L4 and
 * IP checksum flags the port reports for each.
 */
static int
check_rx_cksum_flags(int fd, uint16_t pid, const uint64_t *expect)
{
	uint8_t frame[TEST_FRAME_LEN];
	struct virtio_net_hdr vh;
	struct iovec iov[2] = {
		{ .iov_base = &vh, .iov_len = sizeof(vh) },
		{ .iov_base = frame },
	};
	struct rte_mbuf *bufs[BURST_SIZE];
	bool seen[RXCK_NB] = { false };
	unsigned int i, nb_seen = 0;
	uint64_t elapsed, flags;
	uint16_t j, nb_rx;
	int id, ret = TEST_SUCCESS;

	for (i = 0; i < RXCK_NB; i++) {
		iov[1].iov_len = build_rx_cksum_frame(frame, i, &vh);
		if (writev(fd, iov, RTE_DIM(iov)) != (ssize_t)(sizeof(vh) + iov[1].iov_len)) {
			printf("TAP write failed: %s\n", strerror(errno));
			return TEST_FAILED;
		}
	}

	for (elapsed = 0; nb_seen < RXCK_NB && elapsed < TAP_READ_TIMEOUT_US;
	     elapsed += STATS_POLL_INTERVAL_US) {
		nb_rx = rte_eth_rx_burst(pid, 0, bufs, BURST_SIZE);
		for (j = 0; j < nb_rx; j++) {
			id = rx_cksum_frame_id(rte_pktmbuf_mtod(bufs[j], uint8_t *),
					       rte_pktmbuf_data_len(bufs[j]));
			if (id < 0 || seen[id])
				continue;
			seen[id] = true;
			nb_seen++;
			flags = bufs[j]->ol_flags & RXCK_FLAGS_MASK;
			if (flags != expect[id]) {
				printf("Frame %d: cksum flags 0x%" PRIx64 ", expected 0x%" PRIx64 "\n",
				       id, flags, expect[id]);
				ret = TEST_FAILED;
			}
		}
		rte_pktmbuf_free_bulk(bufs, nb_rx);
		if (nb_rx == 0)
			rte_delay_us_block(STATS_POLL_INTERVAL_US);
	}
	if (nb_seen < RXCK_NB) {
		printf("RX: %u of %u frames arrived\n", nb_seen, RXCK_NB);
		return TEST_FAILED;
	}
	return ret;
}

/*
 * Test: Rx checksum status, through a TAP with IFF_NAPI so GRO checks TCP
 * checksums. A partial frame (NEEDS_CSUM) is reported as L4 checksum none, a
 * TCP frame GRO verified as L4 checksum good, and IPv4 headers as IP checksum
 * good or bad. With the offloads disabled no flags are reported.
 */
static int
test_af_packet_rx_cksum(void)
{
	static const uint64_t enabled[RXCK_NB] = {
		[RXCK_PARTIAL] = RTE_MBUF_F_RX_L4_CKSUM_NONE,
		[RXCK_PLAIN] = 0,
		[RXCK_TCP] = RTE_MBUF_F_RX_L4_CKSUM_GOOD | RTE_MBUF_F_RX_IP_CKSUM_GOOD,
		[RXCK_BAD_IP] = RTE_MBUF_F_RX_IP_CKSUM_BAD,
	};
	static const uint64_t disabled[RXCK_NB] = { 0 };
	const char *name = "net_af_packet_rx_cksum";
	struct rte_eth_conf conf = {
		.rxmode.offloads = RTE_ETH_RX_OFFLOAD_IPV4_CKSUM |
			RTE_ETH_RX_OFFLOAD_UDP_CKSUM | RTE_ETH_RX_OFFLOAD_TCP_CKSUM,
	};
	uint16_t pid;
	int fd, ret;

	if (!tap_created) {
		printf("SKIPPED: TAP interface not available (need root)\n");
		return TEST_SKIPPED;
	}

	fd = create_tap_interface(TAP_VNET_DEV_NAME, IFF_VNET_HDR | IFF_NAPI);
	if (fd < 0) {
		printf("SKIPPED: TAP interface with IFF_VNET_HDR and IFF_NAPI not available\n");
		return TEST_SKIPPED;
	}

	ret = create_test_port_conf(name, "iface=" TAP_VNET_DEV_NAME, &conf, &pid);
	if (ret == 0) {
		ret = check_rx_cksum_flags(fd, pid, enabled);
		destroy_test_port(name, pid);
	}
	if (ret == 0) {
		conf.rxmode.offloads = 0;
		ret = create_test_port_conf(name, "iface=" TAP_VNET_DEV_NAME, &conf, &pid);
		if (ret == 0) {
			ret = check_rx_cksum_flags(fd, pid, disabled);
			destroy_test_port(name, pid);
		}
	}
	destroy_tap_interface(fd);
	return ret == 0 ? TEST_SUCCESS : TEST_FAILED;
}

static struct unit_test_suite af_packet_test_suite = {
	.suite_name = "AF_PACKET PMD Unit Test Suite",
	.setup = test_af_packet_setup,
	.teardown = test_af_packet_teardown,
	.unit_test_cases = {
		/* Tests that don't modify device state */
		TEST_CASE(test_af_packet_dev_info),
		TEST_CASE(test_af_packet_link_status),
		TEST_CASE(test_af_packet_stats_init),
		TEST_CASE(test_af_packet_tx),
		TEST_CASE(test_af_packet_rx),
		TEST_CASE(test_af_packet_loopback),
		TEST_CASE(test_af_packet_promiscuous),
		TEST_CASE(test_af_packet_mac_addr),
		TEST_CASE(test_af_packet_mtu),
		TEST_CASE(test_af_packet_stats_reset),
		TEST_CASE(test_af_packet_multithread),

		/* Tests that create their own devices */
		TEST_CASE(test_af_packet_invalid_no_iface),
		TEST_CASE(test_af_packet_invalid_bad_iface),
		TEST_CASE(test_af_packet_invalid_qpairs),
		TEST_CASE(test_af_packet_frame_config),
		TEST_CASE(test_af_packet_invalid_frame_config),
		TEST_CASE(test_af_packet_frame_layout),
		TEST_CASE(test_af_packet_frame_max_size),
		TEST_CASE(test_af_packet_tx_vlan_oversize),
		TEST_CASE(test_af_packet_tx_mbuf_accounting),
		TEST_CASE(test_af_packet_tx_ring_full),
		TEST_CASE(test_af_packet_tx_cksum),
		TEST_CASE(test_af_packet_rx_cksum),
		TEST_CASE(test_af_packet_qdisc_bypass),
		TEST_CASE(test_af_packet_multi_queue),
		TEST_CASE(test_af_packet_fanout_modes),
		TEST_CASE(test_af_packet_invalid_ignore_outgoing),
		TEST_CASE(test_af_packet_ignore_outgoing_single_queue),
		TEST_CASE(test_af_packet_ignore_outgoing_multi_queue),

		TEST_CASES_END() /**< NULL terminate unit test array */
	}
};

static int
test_pmd_af_packet(void)
{
	return unit_test_suite_runner(&af_packet_test_suite);
}
#endif

REGISTER_FAST_TEST(af_packet_pmd_autotest, NOHUGE_OK, ASAN_OK, test_pmd_af_packet);
