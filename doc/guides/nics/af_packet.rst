..  SPDX-License-Identifier: BSD-3-Clause
    Copyright(c) 2018 Intel Corporation.

AF_PACKET Poll Mode Driver
==========================

The AF_PACKET socket in Linux allows an application to receive and send raw
packets. This Linux-specific PMD binds to an AF_PACKET socket and allows
a DPDK application to send and receive raw packets through the Kernel.

In order to improve Rx and Tx performance this implementation makes use of
PACKET_MMAP, which provides a mmapped ring buffer, shared between user space
and kernel, that's used to send and receive packets. This helps reducing system
calls and the copies needed between user space and Kernel.

Options and inherent limitations
--------------------------------

The following options can be provided to set up an af_packet port in DPDK.
Some of these, in turn, will be used to configure the PACKET_MMAP settings.

*   ``iface`` - name of the Kernel interface to attach to (required);
*   ``qpairs`` - number of Rx and Tx queues (optional, default 1);
*   ``qdisc_bypass`` - set PACKET_QDISC_BYPASS option in AF_PACKET (optional,
    enabled by default);
*   ``fanout_mode`` - set fanout algorithm.
    Possible choices: hash, lb, cpu, rollover, rnd, qm (optional, default hash);
*   ``ignore_outgoing`` - ``rte_eth_rx_burst()`` returns only incoming packets
    (optional, disabled by default);
*   ``blocksz`` - PACKET_MMAP block size (optional, default page size; Note:
    multiple of page size, less than 2GB);
*   ``framesz`` - PACKET_MMAP frame size (optional, default 2048B; Note: multiple
    of 16B, at least 144B);
*   ``framecnt`` - PACKET_MMAP frame count (optional, default 512; Note: multiple
    of ``blocksz`` / ``framesz``, and each ring, ``blocksz`` times the number of
    blocks, must be less than 2GB).

For details regarding ``fanout_mode`` argument, you can consult the
`PACKET_FANOUT documentation <https://www.man7.org/linux/man-pages/man7/packet.7.html>`_.

As an example, when ``fanout_mode=cpu`` is selected, the PACKET_FANOUT_CPU mode
will be set on the sockets, so that on frame reception,
the socket will be selected based on the CPU on which the packet arrived.

Only one ``fanout_mode`` can be chosen.
If left unspecified, the default is to use the ``PACKET_FANOUT_HASH`` behavior
of AF_PACKET for frame reception.

When ``ignore_outgoing`` is set, ``PACKET_IGNORE_OUTGOING`` is set for single-queue ports,
which moves the filtering from the PMD to the kernel.
This option requires Linux 4.20; on older kernels the PMD does the filtering.
For multi-queue ports ``PACKET_FANOUT_FLAG_IGNORE_OUTGOING`` is set
to achieve the same but this only works from Linux 6.2.
For earlier Linux versions, the PMD does the filtering for multi-queue ports.

The PMD sets PACKET_VNET_HDR, so a 10B ``struct virtio_net_hdr`` precedes the
packet in each Rx and Tx "frame" and carries the Tx checksum offloads to the kernel.

Because this implementation is based on PACKET_MMAP, and PACKET_MMAP has its
own pre-requisites, it should be noted that the inner workings of PACKET_MMAP
should be carefully considered before modifying some of these options (namely,
``blocksz``, ``framesz`` and ``framecnt`` above).

As an example, ``blocksz`` must be a multiple of the page size, so with 4KB
pages a ``blocksz`` of 4096B holds two "frames" of 2048B in each "block".

A "frame" must fit inside a "block". Several "frames" can share a "block", but
a "frame" may not span two "blocks".

For the full details behind PACKET_MMAP's structures and settings, consider
reading the `PACKET_MMAP documentation in the Kernel
<https://www.kernel.org/doc/Documentation/networking/packet_mmap.txt>`_.

Prerequisites
-------------

This is a Linux-specific PMD, thus the following prerequisites apply:

*  A Linux Kernel;
*  A Kernel bound interface to attach to (e.g. a tap interface).

Set up an af_packet interface
-----------------------------

The following example will set up an af_packet interface in DPDK with the
default options described above, on a system with 4KB pages (blocksz=4096B,
framesz=2048B and framecnt=512):

.. code-block:: console

    --vdev=eth_af_packet0,iface=tap0,blocksz=4096,framesz=2048,framecnt=512,qpairs=1,qdisc_bypass=1,fanout_mode=hash

Features and Limitations
------------------------

*  The PMD will re-insert the VLAN tag transparently to the packet if the kernel
   strips it, as long as the ``RTE_ETH_RX_OFFLOAD_VLAN_STRIP`` is not enabled by the
   application.
*  The PMD supports ``RTE_ETH_TX_OFFLOAD_IPV4_CKSUM``,
   ``RTE_ETH_TX_OFFLOAD_UDP_CKSUM`` and ``RTE_ETH_TX_OFFLOAD_TCP_CKSUM``.
   The PMD computes the IPv4 header checksum and the kernel completes the L4
   checksum, in the NIC when it supports it. Tunnel offloads are not supported;
   packets that request checksums with tunnel offload flags, or with IPv6
   extension headers other than Hop-by-Hop and Destination Options, are dropped.
*  With ``RTE_ETH_RX_OFFLOAD_UDP_CKSUM`` or ``RTE_ETH_RX_OFFLOAD_TCP_CKSUM``
   enabled, the PMD reports the checksum status from the Rx ``virtio_net_hdr``:
   ``RTE_MBUF_F_RX_L4_CKSUM_GOOD`` when the NIC or kernel verified the L4
   checksum (``CHECKSUM_UNNECESSARY``), ``RTE_MBUF_F_RX_L4_CKSUM_NONE`` for
   packets from the local stack whose checksum is not yet filled in, and
   unknown otherwise.
   With ``RTE_ETH_RX_OFFLOAD_IPV4_CKSUM`` enabled, the PMD verifies the IPv4
   header checksum, which the kernel does not report.
*  The PMD will add the kernel packet timestamp with nanoseconds resolution and
   UNIX origo, i.e. time since 1-JAN-1970 UTC, if ``RTE_ETH_RX_OFFLOAD_TIMESTAMP`` is enabled.
