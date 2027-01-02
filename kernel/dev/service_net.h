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
 * bound and has a live endpoint. Returns NotFound during restart; a
 * service build never falls back to a competing kernel transport. */
[[nodiscard]] KResult<std::unique_ptr<InetSocketBackend>> service_net_socket(
    int domain, int type, int protocol);

/* Registration, teardown and descriptor programming for NIC-class
 * ("netnic") endpoints. Implemented in
 * dev/service_net_device.cc. */
[[nodiscard]] KStatus service_nic_announce(
    ServiceEndpoint& ep, const DaveosServiceNicAnnounce& req);
[[nodiscard]] KStatus service_nic_dma_addr(
    ServiceEndpoint& ep, const DaveosServiceNicDmaAddr& req);
/* HwGrantManifest::quiesce for the NIC class. */
[[nodiscard]] bool service_nic_quiesce(uint32_t written);
#endif
