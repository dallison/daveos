/*
 * Stubs for optional kernel subsystems disabled in daveos_config.bzl.
 * When a subsystem is enabled (DAVEOS_CONFIG_* == 1), its real .cc file is
 * compiled and this file contributes nothing for it.
 */

#include "kresult.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#if !DAVEOS_CONFIG_WIFI
#include "cyw43455.h"
namespace Cyw43455 {
int init() { return -1; }
KStatus join_wpa2(const char*, const char*) { return std::unexpected(KError::Notsup); }
bool associated() { return false; }
void service(uint64_t) {}
}  // namespace Cyw43455
#endif

#if !DAVEOS_CONFIG_USB_XHCI || DAVEOS_CONFIG_SERVICES
#include "usb_api.h"
// Keep the module ABI resolvable without exposing the service-owned bus.
extern "C" int daveos_usb_open_mass_storage() { return -1; }
extern "C" int daveos_usb_bulk(int, int, void*, uint32_t) { return -1; }
extern "C" void daveos_usb_close(int) {}
#endif

#if !DAVEOS_CONFIG_SOUND
#include "virtio_snd.h"
bool virtio_snd_probe() { return false; }
bool virtio_snd_register() { return false; }
void virtio_snd_unregister() {}
#endif

#if !DAVEOS_CONFIG_LOOP
#include "loop.h"
void LoopDevice::put() {}
KStatus LoopDevice::bind(KRefPtr<Vnode>, uint64_t) { return kerr(KError::Notsup); }
KStatus LoopDevice::unbind() { return kerr(KError::Notsup); }
uint32_t LoopDevice::block_count() const { return 0; }
KStatus LoopDevice::read(uint32_t, std::span<uint8_t>) {
  return std::unexpected(KError::Notsup);
}
KStatus LoopDevice::write(uint32_t, std::span<const uint8_t>) {
  return std::unexpected(KError::Notsup);
}
KStatus LoopDevice::read_sectors(uint32_t, uint32_t, void*) {
  return std::unexpected(KError::Notsup);
}
KStatus LoopDevice::write_sectors(uint32_t, uint32_t, const void*) {
  return std::unexpected(KError::Notsup);
}
KStatus LoopDevice::flush() { return kok(); }
namespace LoopCtl {
void init() {}
bool is_loop(uint32_t) { return false; }
int index_of(uint32_t) { return -1; }
LoopDevice* device(int) { return nullptr; }
bool uses_backing(const Vnode*) { return false; }
const char* path(int) { return nullptr; }
KStatus attach_vnode(int, KRefPtr<Vnode>, const char*) {
  return std::unexpected(KError::Notsup);
}
KStatus attach_path(int, std::string_view, Vnode*) {
  return std::unexpected(KError::Notsup);
}
KResult<int> attach_free(KRefPtr<Vnode>, const char*) {
  return std::unexpected(KError::Notsup);
}
KStatus detach(int) { return std::unexpected(KError::Notsup); }
KResult<int64_t> ioctl(uint32_t, unsigned long, uintptr_t) {
  return std::unexpected(KError::Notsup);
}
}  // namespace LoopCtl
#endif

#if !DAVEOS_CONFIG_PACKET
#include "packet.h"
namespace Packet {
void note(NetDevice*, std::span<const uint8_t>, bool) {}
}  // namespace Packet
std::unique_ptr<PacketSock> PacketSock::create(uint16_t) { return nullptr; }
PacketSock::~PacketSock() = default;
KStatus PacketSock::bind(const PacketAddr&) {
  return std::unexpected(KError::Notsup);
}
KResult<int64_t> PacketSock::read(uintptr_t, size_t) {
  return std::unexpected(KError::Notsup);
}
uint16_t PacketSock::poll(uint16_t) const { return 0; }
void PacketSock::poll_subscribe(PollWaiter&) {}
void PacketSock::poll_unsubscribe(PollWaiter&) {}
uint32_t PacketSock::mode() const { return 0; }
bool PacketSock::enqueue(NetDevice*, std::span<const uint8_t>, bool) {
  return false;
}
#endif

#if !DAVEOS_CONFIG_IPV6
#include "ipv6.h"
namespace Ipv6 {
void input(NetDevice*, uint8_t const[6], std::span<const uint8_t>) {}
KStatus set_ifconfig(char const*, IfConfig const&) {
  return std::unexpected(KError::Notsup);
}
KStatus get_ifconfig(char const*, IfConfig&) {
  return std::unexpected(KError::Notsup);
}
KStatus configure_loopback() { return kok(); }
uint16_t upper_checksum(uint8_t const[16], uint8_t const[16], uint8_t,
                        std::span<const uint8_t>) {
  return 0;
}
bool choose_source(uint8_t const[16], uint8_t (&)[16]) { return false; }
KStatus send(uint8_t const[16], uint8_t const[16], uint8_t,
             std::span<const uint8_t>) {
  return std::unexpected(KError::Notsup);
}
KStatus ping(uint8_t const[16], uint32_t) { return std::unexpected(KError::Notsup); }
}  // namespace Ipv6
#endif

#if !DAVEOS_CONFIG_UDP && !DAVEOS_CONFIG_SVC_UDP
#include "udp.h"
namespace Udp {
void input(uint32_t, uint32_t, std::span<const uint8_t>, NetDevice*) {}
void input6(uint8_t const[16], uint8_t const[16], std::span<const uint8_t>,
            NetDevice*) {}
size_t snapshot(std::span<DaveOsSockInfo>) { return 0; }
}  // namespace Udp
std::unique_ptr<UdpSock> UdpSock::create() { return nullptr; }
UdpSock::~UdpSock() = default;
KStatus UdpSock::bind(const InetAddr&) { return std::unexpected(KError::Notsup); }
KStatus UdpSock::connect(const InetAddr&) { return std::unexpected(KError::Notsup); }
KResult<int64_t> UdpSock::read(uintptr_t, size_t) {
  return std::unexpected(KError::Notsup);
}
KResult<int64_t> UdpSock::write(uintptr_t, size_t) {
  return std::unexpected(KError::Notsup);
}
KResult<int64_t> UdpSock::sendto(uintptr_t, size_t, const InetAddr*) {
  return std::unexpected(KError::Notsup);
}
KResult<int64_t> UdpSock::sendto_kbuf(const uint8_t*, size_t, const InetAddr*) {
  return std::unexpected(KError::Notsup);
}
KResult<int64_t> UdpSock::recvfrom(uintptr_t, size_t, InetAddr*) {
  return std::unexpected(KError::Notsup);
}
uint16_t UdpSock::poll(uint16_t) const { return 0; }
void UdpSock::poll_subscribe(PollWaiter&) {}
void UdpSock::poll_unsubscribe(PollWaiter&) {}
uint32_t UdpSock::mode() const { return 0; }
bool UdpSock::enqueue_rx(uint32_t, uint16_t, std::span<const uint8_t>) {
  return false;
}
bool UdpSock::enqueue_rx6(uint8_t const[16], uint16_t,
                          std::span<const uint8_t>) {
  return false;
}
bool UdpSock::matches(uint32_t, uint16_t) const { return false; }
bool UdpSock::matches6(uint8_t const[16], uint16_t) const { return false; }
bool UdpSock::accepts_if(NetDevice const*) const { return false; }
void UdpSock::set_bound_if(char const*) {}
#endif

#if !DAVEOS_CONFIG_SYSVIPC
#include "daveos_syscalls.h"
#include "process.h"
#include "sysvipc.h"

int64_t sysv_shmget(int, uint64_t, int) { return -DAVEOS_ENOSYS; }
int64_t sysv_shmat(int, uintptr_t, int) { return -DAVEOS_ENOSYS; }
int64_t sysv_shmdt(uintptr_t) { return -DAVEOS_ENOSYS; }
int64_t sysv_shmctl(int, int, uintptr_t) { return -DAVEOS_ENOSYS; }
int64_t sysv_msgget(int, int) { return -DAVEOS_ENOSYS; }
int64_t sysv_msgsnd(int, uintptr_t, uint64_t, int) { return -DAVEOS_ENOSYS; }
int64_t sysv_msgrcv(int, uintptr_t, uint64_t, int64_t, int) {
  return -DAVEOS_ENOSYS;
}
int64_t sysv_msgctl(int, int, uintptr_t) { return -DAVEOS_ENOSYS; }
int64_t sysv_semget(int, int, int) { return -DAVEOS_ENOSYS; }
int64_t sysv_semop(int, uintptr_t, uint64_t) { return -DAVEOS_ENOSYS; }
int64_t sysv_semtimedop(int, uintptr_t, uint64_t, uintptr_t) {
  return -DAVEOS_ENOSYS;
}
int64_t sysv_semctl(int, int, int, uintptr_t) { return -DAVEOS_ENOSYS; }
void sysvipc_on_fork(Process*, Process*) {}
void sysvipc_on_exit(Process*) {}
void sysvipc_note_unmap(Process*, uintptr_t, uintptr_t) {}
size_t sysvipc_format_shm(char* buf, size_t buflen) {
  if (buf == nullptr || buflen == 0) {
    return 0;
  }
  buf[0] = '\0';
  return 0;
}
size_t sysvipc_format_msg(char* buf, size_t buflen) {
  return sysvipc_format_shm(buf, buflen);
}
size_t sysvipc_format_sem(char* buf, size_t buflen) {
  return sysvipc_format_shm(buf, buflen);
}
#endif

#if !DAVEOS_CONFIG_TCP
#include "tcp.h"
namespace Tcp {
#if !DAVEOS_CONFIG_SVC_TCP
void input(uint32_t, uint32_t, std::span<const uint8_t>) {}
void input6(uint8_t const[16], uint8_t const[16], std::span<const uint8_t>) {}
#endif
void service(uint64_t) {}
size_t snapshot(std::span<DaveOsSockInfo>) { return 0; }
}  // namespace Tcp
#if !DAVEOS_CONFIG_SVC_TCP
std::unique_ptr<TcpSock> TcpSock::create() { return nullptr; }
void TcpSock::service_timers(uint64_t) {}
TcpSock::~TcpSock() = default;
KStatus TcpSock::bind(const InetAddr&) { return std::unexpected(KError::Notsup); }
KStatus TcpSock::listen(int) { return std::unexpected(KError::Notsup); }
KResult<std::unique_ptr<TcpSock>> TcpSock::accept() {
  return std::unexpected(KError::Notsup);
}
KStatus TcpSock::connect(const InetAddr&) { return std::unexpected(KError::Notsup); }
KStatus TcpSock::shutdown(int) { return std::unexpected(KError::Notsup); }
KResult<int64_t> TcpSock::read(uintptr_t, size_t) {
  return std::unexpected(KError::Notsup);
}
KResult<int64_t> TcpSock::write(uintptr_t, size_t) {
  return std::unexpected(KError::Notsup);
}
uint16_t TcpSock::poll(uint16_t) const { return 0; }
void TcpSock::poll_subscribe(PollWaiter&) {}
void TcpSock::poll_unsubscribe(PollWaiter&) {}
uint32_t TcpSock::mode() const { return 0; }
KStatus TcpSock::set_rcvbuf(size_t) { return std::unexpected(KError::Notsup); }
TcpSock::Keepalive TcpSock::keepalive() const { return {}; }
void TcpSock::set_keepalive(bool) {}
KStatus TcpSock::set_keepalive_option(int, int) {
  return std::unexpected(KError::Notsup);
}
int TcpSock::take_so_error() { return 0; }
bool TcpSock::matches_listen(uint32_t, uint16_t) const { return false; }
bool TcpSock::matches_listen6(uint8_t const[16], uint16_t) const {
  return false;
}
bool TcpSock::matches_conn(uint32_t, uint16_t, uint32_t, uint16_t) const {
  return false;
}
#endif
#endif
