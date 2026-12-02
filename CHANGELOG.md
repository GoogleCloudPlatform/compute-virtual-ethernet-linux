# Feature Changelog
Below is a changelog of features and major fixes which have been introduced to GVE. Note that it is recommended to always use the latest version of GVE, regardless of the features being used, as there might be smaller stability and compatibility patches introduced in more minor releases.

#### [v1.4.13](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.4.13)
* Add rx_critical_low_bufs ethtool statistic for DQO Rx starvation recovery.
* Simplify device reset and control plane logic to prevent recursive resets and teardown races.
* Fix HW-GRO TCP checksum state and gso_segs calculation for forwarded traffic.
* Fix RX page refcount overflow and refuse XDP on unsupported queue formats (DQO-QPL, GQI-RDA).
* Fix flow-rule cache handling (empty-cache out-of-bounds read and stale cache after failed updates).
* Fix ethtool and reconfiguration issues: stats query races, backward stats counters, and 0 minimum ring size NULL dereference.
* Improve compatibility with Linux 6.14, pre-6.14 XDP metadata, SLES 15 (SP5-SP7), Ubuntu 20.04 Pro (5.15), and RHEL 9.8+/10.2+.
#### [v1.4.12](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.4.12)
* Enable full XDP metadata support (bpf_xdp_adjust_meta) for DQO RDA.
* Fix TX timeout caused by zero-length fragments with header-split.
* Fix NULL dereference when adjusting the PTP clock frequency.
* Fix TSO/GSO handling in DQO: UDP GSO header length, small and out-of-range MSS, and non-protocol gso_type bits.
* Fix AF_XDP zero-copy buffer leaks and a deadlock when disabling XSK pools.
* Improve compatibility with RHEL 8.7+ and RHEL 9 (rx-buf-len ring param, timestamping ioctls) and Linux 6.18.45+.
#### [v1.4.11](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.4.11)
* Fix header buffer corruption when using header-split with HW-GRO.
* Fix Rx queue stall on buffer allocation failures under memory pressure.
* Migrate to standard generic power management.
#### [v1.4.10](https://github.com/googlecloudplatform/compute-virtual-ethernet-linux/releases/tag/v1.4.10)
* Optimize and enable HW GRO for DQO.
* Enable support for UDP GSO when using DQO format.
* Improve QPL management and enable support for larger ring sizes when using the DQO-QPL queue format.
* Fix out-of-bounds access in `gve_tx_stop_ring_dqo()` due to incorrect QPL buffer cleanup.
#### [v1.4.9](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.4.9)
* Convert to use `.get_rx_ring_count`.
* Fix probe failure if clock read fails.
* Stats reporting fixes.
#### [v1.4.8](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.4.8)
* Add support for modifying RX buffer length via ethtool for DQO.
* Add XDP HW RX Timestamping support for DQ.
* Decouple header split from RX buffer length.
* Fix: prevent ethtool operations after device shutdown.
* Fix: check for valid timestamp bit in RX descriptor before applying hardware timestamp.
#### [v1.4.7](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.4.7)
* Coccinelle fixes for XDP
* Documentation updates
#### [v1.4.6](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.4.6)[Deprecated]
* Control/dataplane interaction fixes for XDP
* SKB RX timestamping
* XDP for DQO-RDA queue format (including AF_XDP zero-copy)
#### [v1.4.5](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.4.5)
* Page pool buffer support
#### [v1.4.3](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.4.3)
* RSS support
#### [v1.4.2](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.4.2)
* Receive flow steering
* TSO descriptor limit fix
* XDP GQ counter overflow fix
#### [v1.4.0](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.4.0)[Deprecated]
* DQO QPL queue format
* Non-4K page size support
* Header-data split
* Modify ring size
#### [v1.3.4](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.3.4)[Deprecated]
* XDP support for GQI-QPL (including AF_XDP zero-copy)
* IPv6 BigTCP support on DQ
#### [v1.3.0](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.3.0)[Deprecated]
* DQO RDA queue format
#### [v1.2.0](https://github.com/GoogleCloudPlatform/compute-virtual-ethernet-linux/releases/tag/v1.2.0)
* Support for driver suspend/resume
