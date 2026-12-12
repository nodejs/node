#include "quic/guard.h"
#ifndef OPENSSL_NO_QUIC
#include <env-inl.h>
#include <gtest/gtest.h>
#include <node_sockaddr-inl.h>
#include <quic/endpoint.h>
#include <util-inl.h>
#include <string>

using node::SocketAddress;
using node::quic::Endpoint;

namespace {

SocketAddress Make(int family, const char* host, uint32_t port) {
  sockaddr_storage storage;
  CHECK(SocketAddress::ToSockAddr(family, host, port, &storage));
  return SocketAddress(reinterpret_cast<const sockaddr*>(&storage));
}

}  // namespace

TEST(QuicEndpoint, HostKey) {
  // IPv4: the port is ignored.
  CHECK_EQ(Endpoint::HostKey(Make(AF_INET, "192.0.2.1", 1000)),
           Endpoint::HostKey(Make(AF_INET, "192.0.2.1", 2000)));
  CHECK_NE(Endpoint::HostKey(Make(AF_INET, "192.0.2.1", 1000)),
           Endpoint::HostKey(Make(AF_INET, "192.0.2.2", 1000)));

  // IPv6: addresses in the same /64 are the same host.
  const SocketAddress key = Endpoint::HostKey(Make(AF_INET6, "2001:db8::1", 1));
  CHECK_EQ(key.address(), "2001:db8::");
  CHECK_EQ(key.port(), 0);
  CHECK_EQ(
      key,
      Endpoint::HostKey(Make(AF_INET6, "2001:db8:0:0:ffff:ffff:ffff:ffff", 2)));
  CHECK_NE(key, Endpoint::HostKey(Make(AF_INET6, "2001:db8:0:1::1", 1)));

  // IPv4-mapped IPv6 addresses are kept whole, or every IPv4 client of a
  // dual-stack socket would be one host.
  CHECK_NE(Endpoint::HostKey(Make(AF_INET6, "::ffff:192.0.2.1", 1)),
           Endpoint::HostKey(Make(AF_INET6, "::ffff:192.0.2.2", 1)));

  // Every link-local peer shares fe80::/64, so those are kept whole too.
  CHECK_NE(Endpoint::HostKey(Make(AF_INET6, "fe80::1", 1)),
           Endpoint::HostKey(Make(AF_INET6, "fe80::2", 1)));
}
#endif  // OPENSSL_NO_QUIC
