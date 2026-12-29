.. SPDX-License-Identifier: BSD-3-Clause
   Copyright 2026 The DPDK contributors

.. include:: <isonum.txt>

DPDK Release 27.03
==================

.. **Read this first.**

   The text in the sections below explains how to update the release notes.

   Use proper spelling, capitalization and punctuation in all sections.

   Variable and config names should be quoted as fixed width text:
   ``LIKE_THIS``.

   Build the docs and view the output file to ensure the changes are correct::

      ninja -C build doc
      xdg-open build/doc/guides/html/rel_notes/release_27_03.html


New Features
------------

.. This section should contain new features added in this release.
   Sample format:

   * **Add a title in the past tense with a full stop.**

     Add a short 1-2 sentence description in the past tense.
     The description should be enough to allow someone scanning
     the release notes to understand the new feature.

     If the feature adds a lot of sub-features you can use a bullet list
     like this:

     * Added feature foo to do something.
     * Enhanced feature bar to do something else.

     Refer to the previous release notes for examples.

     Suggested order in release notes items:
     * Core libs (EAL, mempool, ring, mbuf, buses)
     * Device abstraction libs and PMDs (ordered alphabetically by vendor name)
       - ethdev (lib, PMDs)
       - cryptodev (lib, PMDs)
       - eventdev (lib, PMDs)
       - etc
     * Other libs
     * Apps, Examples, Tools (if significant)

     This section is a comment. Do not overwrite or remove it.
     Also, make sure to start the actual text at the margin.
     =======================================================

* **Updated af_packet net driver.**

  * Added Tx checksum offload for IPv4, UDP and TCP, completed by the kernel
    through ``PACKET_VNET_HDR``. The header takes 10 bytes from every Rx and Tx
    frame, so the largest packet for a given ``framesz`` is 10 bytes smaller.
  * Added Rx L4 checksum status reported by the kernel, and Rx IPv4 header
    checksum verification.

* **Updated Google gve driver.**

  * Added scattered Rx support on DQO queues.
  * Added support for proactive device reset recovery
    (``RTE_ETH_ERROR_HANDLE_MODE_PROACTIVE``),
    replacing ``RTE_ETH_EVENT_INTR_RESET`` with the standard recovery events
    (``RTE_ETH_EVENT_ERR_RECOVERING``, ``RTE_ETH_EVENT_RECOVERY_SUCCESS``,
    and ``RTE_ETH_EVENT_RECOVERY_FAILED``).

* **Updated Huawei hinic3 ethernet driver.**

  * Added vport statistics, including CIR drop, and VF link
    aggregation (LAG) support.
  * Added FEC mode get and set support.
  * Added Class of Service (COS) mask and map support.
  * Added VF link up/down and promiscuous mode support.
  * Updated RSS hash type configuration.
  * Added Geneve and VXLAN-GPE flow items, and raised the dynamic TCAM
    limit to 2048 entries on the STN tile.
  * Added mailbox message counter reporting through the device private dump API.
  * Added support for the SP560 NIC.
  * Added device parameters for runtime configuration.
  * Added a compact CQE receive data path.
  * Extended TCP segmentation offload (TSO) to 255 segments.
  * Added a compact task transmit data path.
  * Added Tx burst mode reporting.
  * Added Tx queue copied-mbuf statistics.

* **Added Draco support to the Nebulamatrix NBL driver.**

  Added support for Draco PFs in coexistence mode and for VFs in
  non-coexistence mode. Added hardware Rx VLAN stripping and Tx VLAN
  insertion for PFs. Added Draco hardware xstats for 64-bit Ethernet
  counters.

* **Added NXP DPAA offline (O/H) port support.**

  Added a DPAA offline (O/H) port type that loops Rx/Tx frame queues through
  the FMAN and exposes them as a DPDK port, with uplink classification and
  LGW subnet configuration forwarded to the ASK/CDX kernel module via the
  experimental ``rte_pmd_dpaa_ol_set_classif_info()``,
  ``rte_pmd_dpaa_ol_reset_classif_info()``, ``rte_pmd_dpaa_ol_set_lgw_info()``
  and ``rte_pmd_dpaa_ol_reset_lgw_info()`` APIs declared in
  ``rte_pmd_dpaa_oldev.h``.


* **Added transceiver library.**

  Added a library for decoding module EEPROM data with
  ``rte_transceiver_decode()``. The SFF decoders moved from ethdev.

* **Updated ZTE zxdh ethernet driver.**

  * Added PCI device IDs for the E310S, E312SD, E316L and E318
    Ethernet controllers, covering PF and VF functions.


Removed Items
-------------

.. This section should contain removed items in this release. Sample format:

   * Add a short 1-2 sentence description of the removed item
     in the past tense.

   This section is a comment. Do not overwrite or remove it.
   Also, make sure to start the actual text at the margin.
   =======================================================


* ethdev: Removed the experimental function
  ``rte_eth_module_eeprom_parse()``
  and the type ``rte_eth_module_eeprom_field_cb``,
  use ``rte_transceiver_decode()`` from the transceiver library instead.


API Changes
-----------

.. This section should contain API changes. Sample format:

   * sample: Add a short 1-2 sentence description of the API change
     which was announced in the previous releases and made in this release.
     Start with a scope label like "ethdev:".
     Use fixed width quotes for ``function_names`` or ``struct_names``.
     Use the past tense.

   This section is a comment. Do not overwrite or remove it.
   Also, make sure to start the actual text at the margin.
   =======================================================


ABI Changes
-----------

.. This section should contain ABI changes. Sample format:

   * sample: Add a short 1-2 sentence description of the ABI change
     which was announced in the previous releases and made in this release.
     Start with a scope label like "ethdev:".
     Use fixed width quotes for ``function_names`` or ``struct_names``.
     Use the past tense.

   This section is a comment. Do not overwrite or remove it.
   Also, make sure to start the actual text at the margin.
   =======================================================

* No ABI change that would break compatibility with 26.11.


Known Issues
------------

.. This section should contain new known issues in this release. Sample format:

   * **Add title in present tense with full stop.**

     Add a short 1-2 sentence description of the known issue
     in the present tense. Add information on any known workarounds.

   This section is a comment. Do not overwrite or remove it.
   Also, make sure to start the actual text at the margin.
   =======================================================


Tested Platforms
----------------

.. This section should contain a list of platforms that were tested
   with this release.

   The format is:

   * <vendor> platform with <vendor> <type of devices> combinations

     * List of CPU
     * List of OS
     * List of devices
     * Other relevant details...

   This section is a comment. Do not overwrite or remove it.
   Also, make sure to start the actual text at the margin.
   =======================================================
