#pragma once

/*
 * Common backend interface for AF_INET / AF_INET6 sockets.
 *
 * Implemented by the in-kernel TcpSock and UdpSock, and (when kernel_services
 * is enabled and a "net" service is bound) by InetSocketProxy.
 */

#include "device.h"
#include "inet.h"
#include "kresult.h"
#include "unixsock.h"

#include <cstddef>
#include <cstdint>
#include <memory>

class InetSocketBackend : public Device {
 public:
  ~InetSocketBackend() override = default;

  [[nodiscard]] InetSocketBackend* as_inet() override { return this; }

  /* DAVEOS_SOCK_STREAM or DAVEOS_SOCK_DGRAM. */
  [[nodiscard]] virtual int sock_type() const = 0;

  [[nodiscard]] virtual KStatus bind(const InetAddr& addr) = 0;
  [[nodiscard]] virtual KStatus listen(int backlog) {
    (void)backlog;
    return kerr(KError::Inval);
  }
  [[nodiscard]] virtual KResult<std::unique_ptr<InetSocketBackend>>
  accept_inet() {
    return kerr_t<std::unique_ptr<InetSocketBackend>>(KError::Inval);
  }
  [[nodiscard]] virtual KStatus connect(const InetAddr& addr) = 0;
  [[nodiscard]] virtual KStatus shutdown(int how) {
    (void)how;
    return kerr(KError::Inval);
  }

  [[nodiscard]] virtual KResult<int64_t> sendto_kbuf(const uint8_t* data,
                                                     size_t len,
                                                     const InetAddr* dest) {
    (void)data;
    (void)len;
    (void)dest;
    return kerr_t<int64_t>(KError::Inval);
  }
  [[nodiscard]] virtual KResult<int64_t> recvfrom(uintptr_t user_buf,
                                                  size_t len,
                                                  InetAddr* src_out) {
    (void)user_buf;
    (void)len;
    (void)src_out;
    return kerr_t<int64_t>(KError::Inval);
  }

  [[nodiscard]] virtual KStatus get_local_addr(InetAddr* out) const = 0;
  [[nodiscard]] virtual KStatus get_peer_addr(InetAddr* out) const = 0;

  /* Socket options. */
  [[nodiscard]] virtual int take_so_error() { return 0; }
  [[nodiscard]] virtual size_t rx_cap() const { return 65536; }
  [[nodiscard]] virtual KStatus set_rcvbuf(size_t bytes) {
    (void)bytes;
    return kok();
  }
  [[nodiscard]] virtual KStatus get_bound_if(char (&)[16]) const {
    return kerr(KError::Inval);
  }
  [[nodiscard]] virtual KStatus set_bound_if_checked(const char* name) {
    (void)name;
    return kerr(KError::Inval);
  }
  [[nodiscard]] virtual bool keepalive_enabled() const { return false; }
  [[nodiscard]] virtual int keepalive_idle() const { return 7200; }
  [[nodiscard]] virtual int keepalive_intvl() const { return 75; }
  [[nodiscard]] virtual int keepalive_cnt() const { return 9; }
  [[nodiscard]] virtual void set_keepalive(bool enabled) { (void)enabled; }
  [[nodiscard]] virtual KStatus set_keepalive_option(int optname, int value) {
    (void)optname;
    (void)value;
    return kerr(KError::Inval);
  }
};
