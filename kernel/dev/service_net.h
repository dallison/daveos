#pragma once

#include "inet_socket.h"
#include "kresult.h"
#include "service_protocol.h"

#include <cstdint>
#include <memory>
#include <string_view>

class ServiceEndpoint;
class BlockDevice;
class Filesystem;
class Vnode;

#if DAVEOS_CONFIG_SERVICES
/* Consumes the unregistered boot disk. No path lookup or raw block node. */
[[nodiscard]] KResult<Filesystem*> service_ext4_root(std::unique_ptr<BlockDevice> disk);
/* Phase E: mount a userspace-backed filesystem via the "fs" service. */
[[nodiscard]] KStatus service_fs_mount(std::string_view source, Vnode* cwd,
                                       Filesystem** fs_out,
                                       uint32_t* root_out, bool* owns_out,
                                       char* src_label, size_t src_label_len);
[[nodiscard]] KStatus service_ext4_mount(std::string_view source, Vnode* cwd,
                                         Filesystem** fs_out, uint32_t* root_out,
                                         bool* owns_out, char* src_label,
                                         size_t src_label_len);
/* Create a userspace-backed AF_INET/AF_INET6 socket if the "net" service is
 * bound and has a live endpoint. Returns NotFound when no net service is
 * active so FdTable falls back to the in-kernel stack. */
[[nodiscard]] KResult<std::unique_ptr<InetSocketBackend>> service_net_socket(
    int domain, int type, int protocol);

/* Phase D2/D3: register/teardown, descriptor programming, and doorbell-driven
 * RX drain for NIC-class ("netnic") endpoints. Implemented in
 * dev/service_net_device.cc. */
[[nodiscard]] KStatus service_nic_announce(
    ServiceEndpoint& ep, const DaveosServiceNicAnnounce& req);
[[nodiscard]] KStatus service_nic_dma_addr(
    ServiceEndpoint& ep, const DaveosServiceNicDmaAddr& req);
/* Drain published RX frames into the network stack. False if the endpoint
 * is dead. Called from ServiceDoorbellDevice::write() on the driver thread. */
[[nodiscard]] bool service_nic_drain_rx(ServiceEndpoint& ep);
/* HwGrantManifest::quiesce for the NIC class. */
[[nodiscard]] bool service_nic_quiesce(uint32_t written);
#endif
