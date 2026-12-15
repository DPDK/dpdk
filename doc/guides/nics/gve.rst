.. SPDX-License-Identifier: BSD-3-Clause
   Copyright(C) 2022 Intel Corporation.

GVE poll mode driver
====================

The GVE PMD (**librte_net_gve**) provides poll mode driver support for
Google Virtual Ethernet device (also called as gVNIC).

gVNIC is the standard virtual Ethernet interface on Google Cloud Platform (GCP),
which is one of the multiple virtual interfaces from those leading CSP
customers in the world.

Please refer to https://cloud.google.com/compute/docs/networking/using-gvnic
for the device description.

Having a well maintained/optimized gve PMD on DPDK community can help those
cloud instance consumers with better experience of performance, maintenance
who wants to run their own VNFs on GCP.

The base code is under MIT license and based on GVE kernel driver v1.3.0.
GVE base code files are:

- gve_adminq.h
- gve_adminq.c
- gve_desc.h
- gve_desc_dqo.h
- gve_register.h
- gve.h

Please refer to https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/tree/v1.3.0/google/gve
to find the original base code.

GVE has 3 queue formats:

- GQI_QPL - GQI with queue page list
- GQI_RDA - GQI with raw DMA addressing (deprecated)
- DQO_RDA - DQO with raw DMA addressing

GQI_QPL queue format is queue page list mode.
Driver needs to allocate memory and register this memory
as a Queue Page List (QPL) in hardware (Google Hypervisor/GVE Backend) first.
Each queue has its own QPL.
Then Tx needs to copy packets to QPL memory
and put this packet's offset in the QPL memory into hardware descriptors
so that hardware can get the packets data.
And Rx needs to read descriptors of offset in QPL to get QPL address
and copy packets from the address to get real packets data.

GQI_RDA queue format works like usual NICs
that driver can put packets' physical address into hardware descriptors.

DQO_RDA queue format has submission and completion queue pair
for each Tx/Rx queue.
And similar as GQI_RDA,
driver can put packets' physical address into hardware descriptors.

Please refer to https://www.kernel.org/doc/html/latest/networking/device_drivers/ethernet/google/gve.html
to get more information about GVE queue formats.

Features and Limitations
------------------------

In this release, the GVE PMD provides the basic functionality
of packet reception and transmission.
Supported features of the GVE PMD are:

- Multiple queues for Tx and Rx
- TSO offload
- Link state information
- Rx multi-segments (Scattered Rx)
- Tx multi-segments (Scatter Tx)
- Tx UDP/TCP/SCTP Checksum
- RSS hash configuration
- RSS redirection table query and update
- Timestamp offload

Currently, only GQI_QPL and GQI_RDA queue format are supported in PMD.
Jumbo Frame is not supported in PMD for now.
It'll be added in a future DPDK release.
Also, only GQI_QPL queue format is in use on GCP
since GQI_RDA hasn't been released in production.

Scattered Rx
^^^^^^^^^^^^

The driver supports receiving a frame into multiple chained mbufs
via the standard ``RTE_ETH_RX_OFFLOAD_SCATTER`` offload capability.

**Limitations**

- The device delivers frames up to its maximum MTU
  (``max_mtu`` reported by ``rte_eth_dev_info_get()``),
  regardless of the MTU configured on the port.
  When ``RTE_ETH_RX_OFFLOAD_SCATTER`` is not enabled,
  frames larger than a single Rx buffer are dropped.

RSS
^^^

GVE RSS can be enabled and configured using the standard interfaces.
The driver does not support querying the initial RSS configuration.

The RSS hash key must be exactly 40 bytes.
Upon RSS hash configuration, a default redirection table will be set
using a round-robin assignment of hash values to queues.
The default GVE redirection table has 128 entries.

Note that the initial configuration requires a hash key to be provided
if one had not been provided before.
Attempting to set hash types alone without the existence of a set key
will result in a failed request.

As stated above, the RSS redirection table has exactly 128 entries.
The RSS hash must be configured before the redirection table can be updated
using the standard interface.
Because the initial RSS hash creates a default redirection table,
the redirection table will be available for querying upon initial hash configuration.
When performing redirection table updates,
it is possible to update individual table entries.

Flow Steering
^^^^^^^^^^^^^

The driver supports receive flow steering (RFS) via the standard flow API.
This allows applications to steer traffic to specific queues
based on 5-tuple matching.
3-tuple matching may be supported in future releases.

**Supported Patterns**

L3 Protocols
  IPv4/IPv6 source and destination addresses.
L4 Protocols
  TCP/UDP/SCTP source and destination ports.
Security Protocols
  ESP/AH SPI.

**Supported Actions**

``RTE_FLOW_ACTION_TYPE_QUEUE``
  Steer packets to a specific Rx queue.

**Limitations**

- Flow steering operations are only supported in the primary process.
- Only ingress flow rules are allowed.
- Flow groups are not supported (must be 0).
- Flow priorities are not supported (must be 0).
- Masking is limited to full matches i.e. ``0x00...0`` or ``0xFF...F``.

Timestamp Offload
^^^^^^^^^^^^^^^^^

The driver supports hardware-based packet timestamping on supported devices
via the standard ``RTE_ETH_RX_OFFLOAD_TIMESTAMP`` offload capability.
Both the ethdev ``.read_clock`` operation and per-packet Rx timestamp offloading
require the DQO queue format.

**Limitations**

- If the driver fails to fetch the NIC hardware clock for 7 consecutive periods,
  the cached timestamp is marked as stale,
  and the reconstructed timestamps are no longer propagated to the mbuf.
- The timestamp reconstruction is only accurate
  if the time between a packet's reception
  and the last hardware clock sync is less than approximately 2 seconds.
  The driver's internal clock sync period is set to respect this limitation.


Device Reset
^^^^^^^^^^^^

The driver allows an application to reset the gVNIC device.
This function will tear down and reinitialize the device's resources,
including queues and administrative queues.

It is the application's responsibility to reinitialize
and restart the device after resetting it.

In addition, the driver supports device-requested resets,
which are triggered when the device encounters an unrecoverable error.
The driver detects this via a device status register
and raises an ``RTE_ETH_EVENT_INTR_RESET`` event.

The application must register a callback to handle this event.
The callback should handle the reset process (reset, reconfigure, restart).

.. code-block:: c

   static int
   dev_rst_req_callback(uint16_t port_id, enum rte_eth_event_type type,
                        void *param, void *ret_param)
   {
       RTE_SET_USED(param);
       RTE_SET_USED(ret_param);

       if (type == RTE_ETH_EVENT_INTR_RESET) {
           printf("Device requested reset on port %u\n", port_id);
           rte_eth_dev_reset(port_id);
           /* Reconfigure and restart port ... */
       }
       return 0;
   }

   /* Register this callback in the main execution flow */
   rte_eth_dev_callback_register(port_id, RTE_ETH_EVENT_INTR_RESET,
                     dev_rst_req_callback, NULL);
