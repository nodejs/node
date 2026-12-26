#include "node_sockaddr.h"  // NOLINT(build/include_inline)
#include "base_object-inl.h"
#include "env-inl.h"
#include "memory_tracker-inl.h"
#include "nbytes.h"
#include "node_cbor.h"
#include "node_debug.h"
#include "node_errors.h"
#include "node_hash.h"
#include "node_sockaddr-inl.h"  // NOLINT(build/include_inline)
#include "uv.h"
#include "v8-fast-api-calls.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace node {

using v8::Array;
using v8::ArrayBuffer;
using v8::CFunction;
using v8::Context;
using v8::FastApiCallbackOptions;
using v8::FastOneByteString;
using v8::FunctionCallbackInfo;
using v8::FunctionTemplate;
using v8::HandleScope;
using v8::Int32;
using v8::Isolate;
using v8::Local;
using v8::LocalVector;
using v8::MaybeLocal;
using v8::Object;
using v8::Uint32;
using v8::Uint8Array;
using v8::Value;

namespace {
template <typename T, typename F>
SocketAddress FromUVHandle(F fn, const T& handle) {
  SocketAddress addr;
  int len = sizeof(sockaddr_storage);
  if (fn(&handle, addr.storage(), &len) == 0)
    CHECK_EQ(static_cast<size_t>(len), addr.length());
  else
    addr.storage()->sa_family = 0;
  return addr;
}
}  // namespace

bool SocketAddress::ToSockAddr(int32_t family,
                               const char* host,
                               uint32_t port,
                               sockaddr_storage* addr) {
  switch (family) {
    case AF_INET:
      return uv_ip4_addr(host, port, reinterpret_cast<sockaddr_in*>(addr)) == 0;
    case AF_INET6:
      return uv_ip6_addr(host, port, reinterpret_cast<sockaddr_in6*>(addr)) ==
             0;
    default:
      UNREACHABLE();
  }
}

bool SocketAddress::New(const char* host, uint32_t port, SocketAddress* addr) {
  return New(AF_INET, host, port, addr) || New(AF_INET6, host, port, addr);
}

bool SocketAddress::New(int32_t family,
                        const char* host,
                        uint32_t port,
                        SocketAddress* addr) {
  return ToSockAddr(
      family, host, port, reinterpret_cast<sockaddr_storage*>(addr->storage()));
}

// Addresses used as map keys usually come from remote peers, which can
// choose them (any port, and 2^64 addresses within an IPv6 /64). An
// unkeyed hash would let a peer pick addresses that share a bucket, so
// these are hashed with a secret per-process key.
size_t SocketAddress::Hash::operator()(const SocketAddress& addr) const {
  // Hash only the meaningful bytes (family + port + address), not the
  // full 128-byte sockaddr_storage.
  switch (addr.family()) {
    case AF_INET: {
      const sockaddr_in* ipv4 =
          reinterpret_cast<const sockaddr_in*>(addr.raw());
      uint8_t buf[6];
      memcpy(buf, &ipv4->sin_port, 2);
      memcpy(buf + 2, &ipv4->sin_addr, 4);
      return KeyedHashBytes(GetPerProcessHashKey(), buf, sizeof(buf));
    }
    case AF_INET6: {
      const sockaddr_in6* ipv6 =
          reinterpret_cast<const sockaddr_in6*>(addr.raw());
      // Must hash exactly what Equal compares, scope_id included.
      uint8_t buf[22];
      memcpy(buf, &ipv6->sin6_port, 2);
      memcpy(buf + 2, &ipv6->sin6_addr, 16);
      memcpy(buf + 18, &ipv6->sin6_scope_id, 4);
      return KeyedHashBytes(GetPerProcessHashKey(), buf, sizeof(buf));
    }
    default:
      UNREACHABLE();
  }
}

bool SocketAddress::Equal::operator()(const SocketAddress& a,
                                      const SocketAddress& b) const {
  if (a.family() != b.family()) return false;
  switch (a.family()) {
    case AF_INET: {
      const sockaddr_in* a4 = reinterpret_cast<const sockaddr_in*>(a.raw());
      const sockaddr_in* b4 = reinterpret_cast<const sockaddr_in*>(b.raw());
      return a4->sin_port == b4->sin_port &&
             memcmp(&a4->sin_addr, &b4->sin_addr, 4) == 0;
    }
    case AF_INET6: {
      const sockaddr_in6* a6 = reinterpret_cast<const sockaddr_in6*>(a.raw());
      const sockaddr_in6* b6 = reinterpret_cast<const sockaddr_in6*>(b.raw());
      // scope_id is part of a link-local address's identity: fe80::1 on one
      // interface is a different peer from fe80::1 on another. flowinfo is a
      // QoS label and is not.
      return a6->sin6_port == b6->sin6_port &&
             a6->sin6_scope_id == b6->sin6_scope_id &&
             memcmp(&a6->sin6_addr, &b6->sin6_addr, 16) == 0;
    }
    default:
      UNREACHABLE();
  }
}

size_t SocketAddress::IpHash::operator()(const SocketAddress& addr) const {
  // Hash only the IP address bytes, ignoring the port.
  switch (addr.family()) {
    case AF_INET: {
      const sockaddr_in* ipv4 =
          reinterpret_cast<const sockaddr_in*>(addr.raw());
      return KeyedHashBytes(GetPerProcessHashKey(), &ipv4->sin_addr, 4);
    }
    case AF_INET6: {
      const sockaddr_in6* ipv6 =
          reinterpret_cast<const sockaddr_in6*>(addr.raw());
      return KeyedHashBytes(GetPerProcessHashKey(), &ipv6->sin6_addr, 16);
    }
    default:
      UNREACHABLE();
  }
}

bool SocketAddress::IpEqual::operator()(const SocketAddress& a,
                                        const SocketAddress& b) const {
  if (a.family() != b.family()) return false;
  switch (a.family()) {
    case AF_INET: {
      const sockaddr_in* a4 = reinterpret_cast<const sockaddr_in*>(a.raw());
      const sockaddr_in* b4 = reinterpret_cast<const sockaddr_in*>(b.raw());
      return memcmp(&a4->sin_addr, &b4->sin_addr, 4) == 0;
    }
    case AF_INET6: {
      const sockaddr_in6* a6 = reinterpret_cast<const sockaddr_in6*>(a.raw());
      const sockaddr_in6* b6 = reinterpret_cast<const sockaddr_in6*>(b.raw());
      return memcmp(&a6->sin6_addr, &b6->sin6_addr, 16) == 0;
    }
    default:
      UNREACHABLE();
  }
}

SocketAddress SocketAddress::FromSockName(const uv_tcp_t& handle) {
  return FromUVHandle(uv_tcp_getsockname, handle);
}

SocketAddress SocketAddress::FromSockName(const uv_udp_t& handle) {
  return FromUVHandle(uv_udp_getsockname, handle);
}

SocketAddress SocketAddress::FromPeerName(const uv_tcp_t& handle) {
  return FromUVHandle(uv_tcp_getpeername, handle);
}

SocketAddress SocketAddress::FromPeerName(const uv_udp_t& handle) {
  return FromUVHandle(uv_udp_getpeername, handle);
}

namespace {
constexpr uint8_t mask[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};

bool is_match_ipv4(const SocketAddress& one, const SocketAddress& two) {
  const sockaddr_in* one_in = reinterpret_cast<const sockaddr_in*>(one.data());
  const sockaddr_in* two_in = reinterpret_cast<const sockaddr_in*>(two.data());
  return memcmp(&one_in->sin_addr, &two_in->sin_addr, sizeof(uint32_t)) == 0;
}

bool is_match_ipv6(const SocketAddress& one, const SocketAddress& two) {
  const sockaddr_in6* one_in =
      reinterpret_cast<const sockaddr_in6*>(one.data());
  const sockaddr_in6* two_in =
      reinterpret_cast<const sockaddr_in6*>(two.data());
  return memcmp(&one_in->sin6_addr, &two_in->sin6_addr, 16) == 0;
}

bool is_match_ipv4_ipv6(const SocketAddress& ipv4, const SocketAddress& ipv6) {
  const sockaddr_in* check_ipv4 =
      reinterpret_cast<const sockaddr_in*>(ipv4.data());
  const sockaddr_in6* check_ipv6 =
      reinterpret_cast<const sockaddr_in6*>(ipv6.data());

  const uint8_t* ptr = reinterpret_cast<const uint8_t*>(&check_ipv6->sin6_addr);

  return memcmp(ptr, mask, sizeof(mask)) == 0 &&
         memcmp(ptr + sizeof(mask), &check_ipv4->sin_addr, sizeof(uint32_t)) ==
             0;
}

std::partial_ordering compare_ipv4(const SocketAddress& one,
                                   const SocketAddress& two) {
  const sockaddr_in* one_in = reinterpret_cast<const sockaddr_in*>(one.data());
  const sockaddr_in* two_in = reinterpret_cast<const sockaddr_in*>(two.data());
  const uint32_t s_addr_one = ntohl(one_in->sin_addr.s_addr);
  const uint32_t s_addr_two = ntohl(two_in->sin_addr.s_addr);

  if (s_addr_one < s_addr_two)
    return std::partial_ordering::less;
  else if (s_addr_one == s_addr_two)
    return std::partial_ordering::equivalent;
  else
    return std::partial_ordering::greater;
}

std::partial_ordering compare_ipv6(const SocketAddress& one,
                                   const SocketAddress& two) {
  const sockaddr_in6* one_in =
      reinterpret_cast<const sockaddr_in6*>(one.data());
  const sockaddr_in6* two_in =
      reinterpret_cast<const sockaddr_in6*>(two.data());
  int ret = memcmp(&one_in->sin6_addr, &two_in->sin6_addr, 16);
  if (ret < 0)
    return std::partial_ordering::less;
  else if (ret > 0)
    return std::partial_ordering::greater;
  return std::partial_ordering::equivalent;
}

std::partial_ordering compare_ipv4_ipv6(const SocketAddress& ipv4,
                                        const SocketAddress& ipv6) {
  const sockaddr_in* ipv4_in =
      reinterpret_cast<const sockaddr_in*>(ipv4.data());
  const sockaddr_in6* ipv6_in =
      reinterpret_cast<const sockaddr_in6*>(ipv6.data());

  const uint8_t* ptr = reinterpret_cast<const uint8_t*>(&ipv6_in->sin6_addr);

  if (memcmp(ptr, mask, sizeof(mask)) != 0)
    return std::partial_ordering::unordered;

  int ret = memcmp(&ipv4_in->sin_addr, ptr + sizeof(mask), sizeof(uint32_t));

  if (ret < 0)
    return std::partial_ordering::less;
  else if (ret > 0)
    return std::partial_ordering::greater;
  return std::partial_ordering::equivalent;
}

bool in_network_ipv4(const SocketAddress& ip,
                     const SocketAddress& net,
                     int prefix) {
  uint32_t mask = ((1ull << prefix) - 1) << (32 - prefix);

  const sockaddr_in* ip_in = reinterpret_cast<const sockaddr_in*>(ip.data());
  const sockaddr_in* net_in = reinterpret_cast<const sockaddr_in*>(net.data());

  return (htonl(ip_in->sin_addr.s_addr) & mask) ==
         (htonl(net_in->sin_addr.s_addr) & mask);
}

bool in_network_ipv6(const SocketAddress& ip,
                     const SocketAddress& net,
                     int prefix) {
  // Special case, if prefix == 128, then just do a
  // straight comparison.
  if (prefix == 128)
    return compare_ipv6(ip, net) == std::partial_ordering::equivalent;

  uint8_t r = prefix % 8;
  int len = (prefix - r) / 8;
  uint8_t mask = ((1 << r) - 1) << (8 - r);

  const sockaddr_in6* ip_in = reinterpret_cast<const sockaddr_in6*>(ip.data());
  const sockaddr_in6* net_in =
      reinterpret_cast<const sockaddr_in6*>(net.data());

  if (memcmp(&ip_in->sin6_addr, &net_in->sin6_addr, len) != 0) return false;

  const uint8_t* p1 =
      reinterpret_cast<const uint8_t*>(ip_in->sin6_addr.s6_addr);
  const uint8_t* p2 =
      reinterpret_cast<const uint8_t*>(net_in->sin6_addr.s6_addr);

  return (p1[len] & mask) == (p2[len] & mask);
}

bool in_network_ipv4_ipv6(const SocketAddress& ip,
                          const SocketAddress& net,
                          int prefix) {
  if (prefix == 128)
    return compare_ipv4_ipv6(ip, net) == std::partial_ordering::equivalent;

  uint8_t r = prefix % 8;
  int len = (prefix - r) / 8;
  uint8_t mask = ((1 << r) - 1) << (8 - r);

  const sockaddr_in* ip_in = reinterpret_cast<const sockaddr_in*>(ip.data());
  const sockaddr_in6* net_in =
      reinterpret_cast<const sockaddr_in6*>(net.data());

  uint8_t ip_mask[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 0, 0};
  uint8_t* ptr = ip_mask;
  memcpy(ptr + 12, &ip_in->sin_addr, 4);

  if (memcmp(ptr, &net_in->sin6_addr, len) != 0) return false;

  ptr += len;
  const uint8_t* p2 =
      reinterpret_cast<const uint8_t*>(net_in->sin6_addr.s6_addr);

  return (ptr[0] & mask) == (p2[len] & mask);
}

bool in_network_ipv6_ipv4(const SocketAddress& ip,
                          const SocketAddress& net,
                          int prefix) {
  if (prefix == 32)
    return compare_ipv4_ipv6(net, ip) == std::partial_ordering::equivalent;

  uint32_t m = ((1ull << prefix) - 1) << (32 - prefix);

  const sockaddr_in6* ip_in = reinterpret_cast<const sockaddr_in6*>(ip.data());
  const sockaddr_in* net_in = reinterpret_cast<const sockaddr_in*>(net.data());

  const uint8_t* ptr = reinterpret_cast<const uint8_t*>(&ip_in->sin6_addr);

  if (memcmp(ptr, mask, sizeof(mask)) != 0) return false;

  ptr += sizeof(mask);
  uint32_t check = nbytes::ReadUint32BE(ptr);

  return (check & m) == (htonl(net_in->sin_addr.s_addr) & m);
}
}  // namespace

// TODO(@jasnell): The implementations of is_match, compare, and
// is_in_network have not been performance optimized and could
// likely benefit from work on more performant approaches.

bool SocketAddress::is_match(const SocketAddress& other) const {
  switch (family()) {
    case AF_INET:
      switch (other.family()) {
        case AF_INET:
          return is_match_ipv4(*this, other);
        case AF_INET6:
          return is_match_ipv4_ipv6(*this, other);
      }
      break;
    case AF_INET6:
      switch (other.family()) {
        case AF_INET:
          return is_match_ipv4_ipv6(other, *this);
        case AF_INET6:
          return is_match_ipv6(*this, other);
      }
      break;
  }
  return false;
}

std::partial_ordering SocketAddress::compare(const SocketAddress& other) const {
  switch (family()) {
    case AF_INET:
      switch (other.family()) {
        case AF_INET:
          return compare_ipv4(*this, other);
        case AF_INET6:
          return compare_ipv4_ipv6(*this, other);
      }
      break;
    case AF_INET6:
      switch (other.family()) {
        case AF_INET: {
          auto c = compare_ipv4_ipv6(other, *this);
          if (c == std::partial_ordering::unordered) {
            return std::partial_ordering::unordered;
          } else if (c == std::partial_ordering::equivalent) {
            return std::partial_ordering::equivalent;
          } else if (c == std::partial_ordering::less) {
            return std::partial_ordering::greater;
          } else if (c == std::partial_ordering::greater) {
            return std::partial_ordering::less;
          }
          break;
        }
        case AF_INET6:
          return compare_ipv6(*this, other);
      }
      break;
  }
  return std::partial_ordering::unordered;
}

bool SocketAddress::is_in_network(const SocketAddress& other,
                                  int prefix) const {
  switch (family()) {
    case AF_INET:
      switch (other.family()) {
        case AF_INET:
          return in_network_ipv4(*this, other, prefix);
        case AF_INET6:
          return in_network_ipv4_ipv6(*this, other, prefix);
      }
      break;
    case AF_INET6:
      switch (other.family()) {
        case AF_INET:
          return in_network_ipv6_ipv4(*this, other, prefix);
        case AF_INET6:
          return in_network_ipv6(*this, other, prefix);
      }
      break;
  }

  return false;
}

namespace {
// The part of a listed rule that is before the address.
std::string RulePrefix(const char* type, int family) {
  return std::string(type) + (family == AF_INET ? ": IPv4 " : ": IPv6 ");
}
}  // namespace

SocketAddressBlockList::Ip SocketAddressBlockList::Ip::From(
    const SocketAddress& address) {
  switch (address.family()) {
    case AF_INET: {
      const auto* in = reinterpret_cast<const sockaddr_in*>(address.data());
      return FromBytes(reinterpret_cast<const uint8_t*>(&in->sin_addr),
                       AF_INET);
    }
    case AF_INET6: {
      const auto* in6 = reinterpret_cast<const sockaddr_in6*>(address.data());
      return FromBytes(reinterpret_cast<const uint8_t*>(&in6->sin6_addr),
                       AF_INET6);
    }
    default:
      UNREACHABLE();
  }
}

SocketAddressBlockList::Ip SocketAddressBlockList::Ip::FromBytes(
    const uint8_t* bytes, int family) {
  const auto read = [](const uint8_t* bytes, size_t count) {
    uint64_t value = 0;
    for (size_t i = 0; i < count; i++) value = (value << 8) | bytes[i];
    return value;
  };
  if (family == AF_INET) {
    return {0, (uint64_t{0xffff} << 32) | read(bytes, 4)};
  }
  return {read(bytes, 8), read(bytes + 8, 8)};
}

std::array<uint8_t, 16> SocketAddressBlockList::Ip::ToBytes() const {
  std::array<uint8_t, 16> bytes;
  for (int i = 0; i < 8; i++) {
    bytes[i] = static_cast<uint8_t>(high >> (56 - 8 * i));
    bytes[i + 8] = static_cast<uint8_t>(low >> (56 - 8 * i));
  }
  return bytes;
}

std::string SocketAddressBlockList::Ip::ToString(int family) const {
  const std::array<uint8_t, 16> bytes = ToBytes();
  char host[INET6_ADDRSTRLEN];
  // An IPv4 address is the last 4 bytes of its IPv4-mapped form.
  const uint8_t* src = bytes.data() + (family == AF_INET ? 12 : 0);
  CHECK_EQ(uv_inet_ntop(family, src, host, sizeof(host)), 0);
  return host;
}

size_t SocketAddressBlockList::Ip::Hash::operator()(const Ip& ip) const {
  return KeyedHashBytes(GetPerProcessHashKey(),
                        reinterpret_cast<const uint8_t*>(&ip),
                        sizeof(ip));
}

void SocketAddressBlockList::IpRangeSet::Add(IpRange range) {
  // Whether a range that ends at last overlaps, or is directly followed by, one
  // that starts later, at first.
  const auto joins = [](const Ip& last, const Ip& first) {
    return last >= first || last.Next() == first;
  };
  auto it = ranges_.upper_bound(range.first);
  if (it != ranges_.begin()) {
    auto previous = std::prev(it);
    if (joins(previous->second, range.first)) {
      if (previous->second >= range.last) return;
      range.first = previous->first;
      it = previous;
    }
  }
  while (it != ranges_.end() && joins(range.last, it->first)) {
    range.last = std::max(range.last, it->second);
    it = ranges_.erase(it);
  }
  ranges_.emplace_hint(it, range.first, range.last);
}

bool SocketAddressBlockList::IpRangeSet::Contains(const Ip& ip) const {
  auto it = ranges_.upper_bound(ip);
  return it != ranges_.begin() && std::prev(it)->second >= ip;
}

std::optional<SocketAddressBlockList::IpRange>
SocketAddressBlockList::IpRangeSet::Find(const Ip& ip) const {
  auto it = ranges_.upper_bound(ip);
  if (it == ranges_.begin() || (--it)->second < ip) return std::nullopt;
  return IpRange{it->first, it->second};
}

SocketAddressBlockList::IpRange SocketAddressBlockList::IpRangeSet::Remove(
    const IpRange& range) {
  auto it = ranges_.upper_bound(range.first);
  CHECK(it != ranges_.begin());
  --it;
  const IpRange stored{it->first, it->second};
  CHECK(stored.Contains(range));
  it = ranges_.erase(it);
  // Put back what was before and after the range.
  if (range.last < stored.last) {
    it = ranges_.emplace_hint(it, range.last.Next(), stored.last);
  }
  if (stored.first < range.first) {
    ranges_.emplace_hint(it, stored.first, range.first.Previous());
  }
  return stored;
}

std::string SocketAddressBlockList::AddressRule::ToString() const {
  return RulePrefix("Address", family) + ip.ToString(family);
}

std::string SocketAddressBlockList::RangeRule::ToString() const {
  return RulePrefix("Range", family) + range.first.ToString(family) + "-" +
         range.last.ToString(family);
}

SocketAddressBlockList::IpRange SocketAddressBlockList::IpRange::FromPrefix(
    const Ip& ip, int bits) {
  // Returns the bits of a 64-bit half that come after the prefix. A shift by
  // the full width of the type is undefined.
  const auto host_mask = [](int prefix_bits) {
    return prefix_bits >= 64 ? 0 : ~uint64_t{0} >> std::max(prefix_bits, 0);
  };
  const uint64_t high = host_mask(bits);
  const uint64_t low = host_mask(bits - 64);
  return {{ip.high & ~high, ip.low & ~low}, {ip.high | high, ip.low | low}};
}

SocketAddressBlockList::SizedRange SocketAddressBlockList::SizedRange::From(
    const IpRange& range) {
  const Ip distance = range.last.Minus(range.first);
  const int size_bits = distance.high != 0 ? 64 + std::bit_width(distance.high)
                                           : std::bit_width(distance.low);
  return {size_bits, range};
}

SocketAddressBlockList::IpRange SocketAddressBlockList::SubnetRule::ToRange()
    const {
  return IpRange::FromPrefix(network, family == AF_INET ? prefix + 96 : prefix);
}

std::string SocketAddressBlockList::SubnetRule::ToString() const {
  return RulePrefix("Subnet", family) + network.ToString(family) + "/" +
         std::to_string(prefix);
}

SocketAddressBlockList::AddressRule SocketAddressBlockList::MakeAddressRule(
    const SocketAddress& address) {
  return {Ip::From(address), address.family()};
}

std::optional<SocketAddressBlockList::RangeRule>
SocketAddressBlockList::MakeRangeRule(const SocketAddress& start,
                                      const SocketAddress& end) {
  const IpRange range{Ip::From(start), Ip::From(end)};
  if (range.first > range.last) return std::nullopt;
  // A range with one end of each family is listed as IPv6, which can represent
  // both.
  const bool is_ipv4 = start.family() == AF_INET && end.family() == AF_INET;
  return RangeRule{range, is_ipv4 ? AF_INET : AF_INET6};
}

SocketAddressBlockList::SubnetRule SocketAddressBlockList::MakeSubnetRule(
    const SocketAddress& network, int prefix) {
  return {Ip::From(network), prefix, network.family()};
}

void SocketAddressBlockList::AddRule(const AddressRule& rule) {
  rules_.addresses.insert_or_assign(rule.ip, rule.family);
}

void SocketAddressBlockList::AddRule(const RangeRule& rule) {
  rules_.ranges_by_size.insert(SizedRange::From(rule.range));
  AddRule(&rules_.ranges, rule);
}

void SocketAddressBlockList::AddRule(const SubnetRule& rule) {
  AddRule(&rules_.subnets, rule);
}

template <typename T>
void SocketAddressBlockList::AddRule(RuleMap<T>* rules, const T& rule) {
  const IpRange range = rule.ToRange();
  rules->insert_or_assign(range, Entry<T>{rule, rules_.next_order++});
  rules_.blocked_ranges.Add(range);
}

void SocketAddressBlockList::AddRules(const std::vector<Rule>& rules) {
  RwLock::ScopedLock lock(mutex_);
  for (const Rule& rule : rules) {
    std::visit([this](const auto& value) { AddRule(value); }, rule);
  }
}

void SocketAddressBlockList::AddSocketAddress(const SocketAddress& address) {
  RwLock::ScopedLock lock(mutex_);
  AddRule(MakeAddressRule(address));
}

void SocketAddressBlockList::AddSocketAddresses(const SocketAddress* addresses,
                                                size_t count) {
  RwLock::ScopedLock lock(mutex_);
  for (size_t i = 0; i < count; i++) {
    AddRule(MakeAddressRule(addresses[i]));
  }
}

size_t SocketAddressBlockList::RemoveRules(const std::vector<Rule>& rules) {
  RwLock::ScopedLock lock(mutex_);
  return std::ranges::count_if(rules, [this](const Rule& rule) {
    return std::visit([this](const auto& value) { return RemoveRule(value); },
                      rule);
  });
}

void SocketAddressBlockList::RemoveSocketAddress(const SocketAddress& address) {
  RwLock::ScopedLock lock(mutex_);
  RemoveRule(MakeAddressRule(address));
}

bool SocketAddressBlockList::RemoveRule(const AddressRule& rule) {
  return rules_.addresses.erase(rule.ip) != 0;
}

bool SocketAddressBlockList::RemoveRule(const RangeRule& rule) {
  rules_.ranges_by_size.erase(SizedRange::From(rule.range));
  return RemoveRule(&rules_.ranges, rule);
}

bool SocketAddressBlockList::RemoveRule(const SubnetRule& rule) {
  return RemoveRule(&rules_.subnets, rule);
}

template <typename Fn>
void SocketAddressBlockList::ForEachRuleAt(const Ip& ip,
                                           const IpRange& within,
                                           Fn&& fn) const {
  // There is at most one subnet for each prefix length.
  for (int bits = 128; bits >= 0; bits--) {
    const IpRange range = IpRange::FromPrefix(ip, bits);
    if (!within.Contains(range)) break;
    const auto it = rules_.subnets.find(range);
    if (it != rules_.subnets.end()) fn(it->second);
  }
  // For each size, only look at the ranges that start close enough to the
  // address to reach it. If ranges do not overlap, those are at most two.
  auto it = rules_.ranges_by_size.begin();
  while (it != rules_.ranges_by_size.end()) {
    const int size_bits = it->size_bits;
    const Ip reach = IpRange::FromPrefix({0, 0}, 128 - size_bits).last;
    const Ip first = ip > reach ? ip.Minus(reach) : Ip{0, 0};
    it = rules_.ranges_by_size.lower_bound({size_bits, {first, {0, 0}}});
    for (; it != rules_.ranges_by_size.end() && it->size_bits == size_bits &&
           it->range.first <= ip;
         ++it) {
      if (it->range.last >= ip) fn(rules_.ranges.find(it->range)->second);
    }
    it = rules_.ranges_by_size.lower_bound({size_bits + 1, {{0, 0}, {0, 0}}});
  }
}

template <typename T>
bool SocketAddressBlockList::RemoveRule(RuleMap<T>* rules, const T& rule) {
  const IpRange removed = rule.ToRange();
  if (rules->erase(removed) == 0) return false;

  // Other rules can cover some of the same addresses. They either cover the
  // first address that is removed, or start at one of those after it.
  const IpRange stored = rules_.blocked_ranges.Remove(removed);
  ForEachRuleAt(removed.first, stored, [&](const auto& entry) {
    rules_.blocked_ranges.Add(entry.rule.ToRange());
  });
  const auto restore = [&](const auto& others) {
    for (auto it = others.lower_bound({removed.first, removed.first});
         it != others.end() && it->first.first <= removed.last;
         ++it) {
      rules_.blocked_ranges.Add(it->first);
    }
  };
  restore(rules_.ranges);
  restore(rules_.subnets);
  return true;
}

std::vector<SocketAddressBlockList::AddressRule>
SocketAddressBlockList::SortedAddresses() const {
  std::vector<AddressRule> addresses;
  addresses.reserve(rules_.addresses.size());
  for (const auto& [ip, family] : rules_.addresses) {
    addresses.push_back({ip, family});
  }
  std::ranges::sort(addresses, Ip::Less(), &AddressRule::ip);
  return addresses;
}

template <typename T>
std::vector<T> SocketAddressBlockList::OldestFirst(const RuleMap<T>& rules) {
  std::vector<const Entry<T>*> entries;
  entries.reserve(rules.size());
  for (const auto& [_, entry] : rules) entries.push_back(&entry);
  std::ranges::sort(entries, {}, &Entry<T>::order);
  std::vector<T> result;
  result.reserve(entries.size());
  for (const auto* entry : entries) result.push_back(entry->rule);
  return result;
}

bool SocketAddressBlockList::AddSocketAddressRange(const SocketAddress& start,
                                                   const SocketAddress& end) {
  const auto rule = MakeRangeRule(start, end);
  if (!rule) return false;
  RwLock::ScopedLock lock(mutex_);
  AddRule(*rule);
  return true;
}

void SocketAddressBlockList::AddSocketAddressMask(const SocketAddress& network,
                                                  int prefix) {
  RwLock::ScopedLock lock(mutex_);
  AddRule(MakeSubnetRule(network, prefix));
}

void SocketAddressBlockList::RemoveSocketAddressRange(
    const SocketAddress& start, const SocketAddress& end) {
  const auto rule = MakeRangeRule(start, end);
  if (!rule) return;
  RwLock::ScopedLock lock(mutex_);
  RemoveRule(*rule);
}

void SocketAddressBlockList::RemoveSocketAddressMask(
    const SocketAddress& network, int prefix) {
  RwLock::ScopedLock lock(mutex_);
  RemoveRule(MakeSubnetRule(network, prefix));
}

bool SocketAddressBlockList::Apply(const SocketAddress& address) {
  const Ip ip = Ip::From(address);
  RwLock::ScopedReadLock lock(mutex_);
  return rules_.addresses.contains(ip) || rules_.blocked_ranges.Contains(ip);
}

std::vector<std::string> SocketAddressBlockList::Match(
    const SocketAddress& address) const {
  const Ip ip = Ip::From(address);
  std::vector<std::string> result;
  RwLock::ScopedReadLock lock(mutex_);
  const auto it = rules_.addresses.find(ip);
  if (it != rules_.addresses.end()) {
    result.push_back(AddressRule{it->first, it->second}.ToString());
  }
  const std::optional<IpRange> stored = rules_.blocked_ranges.Find(ip);
  if (!stored) return result;

  std::vector<Entry<SubnetRule>> subnets;
  std::vector<Entry<RangeRule>> ranges;
  ForEachRuleAt(ip, *stored, [&]<typename T>(const Entry<T>& entry) {
    if constexpr (std::is_same_v<T, SubnetRule>) {
      subnets.push_back(entry);
    } else {
      ranges.push_back(entry);
    }
  });
  const auto list = [&]<typename T>(std::vector<Entry<T>>* entries) {
    std::ranges::sort(*entries, std::ranges::greater(), &Entry<T>::order);
    for (const auto& entry : *entries) result.push_back(entry.rule.ToString());
  };
  list(&subnets);
  list(&ranges);
  return result;
}

void SocketAddressBlockList::ReplaceRules(const SocketAddressBlockList& other) {
  if (&other == this) return;
  // The two locks are never held together, so that lists can replace each
  // other's rules without a deadlock.
  Rules rules;
  {
    RwLock::ScopedReadLock lock(other.mutex_);
    rules = other.rules_;
  }
  SwapRules(&rules);
}

void SocketAddressBlockList::Clear() {
  Rules rules;
  SwapRules(&rules);
}

void SocketAddressBlockList::SwapRules(Rules* rules) {
  RwLock::ScopedLock lock(mutex_);
  std::swap(rules_, *rules);
}

size_t SocketAddressBlockList::size() const {
  RwLock::ScopedReadLock lock(mutex_);
  return rules_.addresses.size() + rules_.ranges.size() + rules_.subnets.size();
}

MaybeLocal<Array> SocketAddressBlockList::ListRules(Environment* env) {
  LocalVector<Value> rules(env->isolate());
  RwLock::ScopedReadLock lock(mutex_);
  const auto list = [&](const std::string& rule) {
    Local<Value> str;
    if (!ToV8Value(env->context(), rule).ToLocal(&str)) return false;
    rules.push_back(str);
    return true;
  };
  // Addresses are listed in ascending order, and subnets and ranges newest
  // first.
  for (const auto& rule : SortedAddresses()) {
    if (!list(rule.ToString())) return {};
  }
  for (const auto& rule : OldestFirst(rules_.subnets) | std::views::reverse) {
    if (!list(rule.ToString())) return {};
  }
  for (const auto& rule : OldestFirst(rules_.ranges) | std::views::reverse) {
    if (!list(rule.ToString())) return {};
  }
  return Array::New(env->isolate(), rules.data(), rules.size());
}

// The export format is a CBOR (RFC 8949) map with integer keys:
//   0 -> uint   format version (currently 1)
//   1 -> array  addresses, sorted, so that the output does not depend on the
//               hash order
//   2 -> array  subnets, oldest first
//   3 -> array  ranges, oldest first, each an array of the start and the end
//
// Addresses and subnets are encoded with the tags of RFC 9164. A subnet is in
// its Prefix Format, or in its Interface Format if the network address has bits
// set after the prefix, because that is how the rule is listed and removed.
//
// Compatibility works as it does for the export format of Histogram. Import()
// skips keys that it does not recognize, so new fields can be added without
// changing the version. Only do that for fields that are safe to ignore: a new
// kind of rule, or anything else that changes what is blocked, needs a new
// version, which older importers reject. Any field may be absent. Data without
// a version key is imported as version 1.
namespace {
using Ip = SocketAddressBlockList::Ip;
using IpRange = SocketAddressBlockList::IpRange;
using AddressRule = SocketAddressBlockList::AddressRule;
using RangeRule = SocketAddressBlockList::RangeRule;
using SubnetRule = SocketAddressBlockList::SubnetRule;
using Rule = SocketAddressBlockList::Rule;

constexpr uint64_t kExportVersion = 1;

constexpr uint64_t kExportKeyVersion = 0;
constexpr uint64_t kExportKeyAddresses = 1;
constexpr uint64_t kExportKeySubnets = 2;
constexpr uint64_t kExportKeyRanges = 3;
constexpr uint64_t kExportKeyCount = 4;

// The tag numbers of RFC 9164.
constexpr uint64_t kCborTagIPv4 = 52;
constexpr uint64_t kCborTagIPv6 = 54;

constexpr size_t AddressSize(int family) {
  return family == AF_INET ? 4 : 16;
}

void WriteFamilyTag(std::vector<uint8_t>& out, int family) {
  CborWriteUint(out, kCborTag, family == AF_INET ? kCborTagIPv4 : kCborTagIPv6);
}

// Writes the first size bytes of an address.
void WriteAddressBytes(std::vector<uint8_t>& out,
                       const Ip& ip,
                       int family,
                       size_t size) {
  const std::array<uint8_t, 16> bytes = ip.ToBytes();
  // An IPv4 address is the last 4 bytes of its IPv4-mapped form.
  CborWriteBytes(out, bytes.data() + 16 - AddressSize(family), size);
}

void WriteAddress(std::vector<uint8_t>& out, const Ip& ip, int family) {
  WriteFamilyTag(out, family);
  WriteAddressBytes(out, ip, family, AddressSize(family));
}

void WriteSubnet(std::vector<uint8_t>& out, const SubnetRule& rule) {
  WriteFamilyTag(out, rule.family);
  CborWriteUint(out, kCborArray, 2);
  size_t size = AddressSize(rule.family);
  if (rule.network != rule.ToRange().first) {
    WriteAddressBytes(out, rule.network, rule.family, size);
    CborWriteUint(out, kCborUint, rule.prefix);
    return;
  }
  // The Prefix Format leaves out the zero bytes at the end.
  const std::array<uint8_t, 16> bytes = rule.network.ToBytes();
  const uint8_t* address = bytes.data() + bytes.size() - size;
  while (size > 0 && address[size - 1] == 0) size--;
  CborWriteUint(out, kCborUint, rule.prefix);
  WriteAddressBytes(out, rule.network, rule.family, size);
}

bool ReadFamilyTag(const uint8_t*& p, const uint8_t* end, int* family) {
  uint64_t tag;
  if (!CborReadArgument(p, end, kCborTag, &tag)) return false;
  if (tag != kCborTagIPv4 && tag != kCborTagIPv6) return false;
  *family = tag == kCborTagIPv4 ? AF_INET : AF_INET6;
  return true;
}

bool ReadAddressBytes(const uint8_t*& p,
                      const uint8_t* end,
                      int family,
                      Ip* ip) {
  const uint8_t* bytes;
  size_t size;
  if (!CborReadBytes(p, end, &bytes, &size) || size != AddressSize(family)) {
    return false;
  }
  *ip = Ip::FromBytes(bytes, family);
  return true;
}

bool ReadAddress(const uint8_t*& p, const uint8_t* end, AddressRule* rule) {
  return ReadFamilyTag(p, end, &rule->family) &&
         ReadAddressBytes(p, end, rule->family, &rule->ip);
}

bool ReadPrefix(const uint8_t*& p, const uint8_t* end, SubnetRule* rule) {
  uint64_t prefix;
  if (!CborReadArgument(p, end, kCborUint, &prefix) ||
      prefix > AddressSize(rule->family) * 8) {
    return false;
  }
  rule->prefix = static_cast<int>(prefix);
  return true;
}

bool ReadSubnet(const uint8_t*& p, const uint8_t* end, SubnetRule* rule) {
  if (!ReadFamilyTag(p, end, &rule->family)) return false;
  uint64_t length;
  if (!CborReadArgument(p, end, kCborArray, &length) || length != 2) {
    return false;
  }

  // The Interface Format starts with the address.
  if (p < end && (*p & 0xe0) == kCborBytes) {
    return ReadAddressBytes(p, end, rule->family, &rule->network) &&
           ReadPrefix(p, end, rule);
  }

  // The Prefix Format starts with the prefix length. RFC 9164 requires decoders
  // to reject an address that ends with a zero byte or that has bits set after
  // the prefix.
  const uint8_t* bytes;
  size_t size;
  if (!ReadPrefix(p, end, rule) || !CborReadBytes(p, end, &bytes, &size) ||
      size > AddressSize(rule->family) || (size > 0 && bytes[size - 1] == 0)) {
    return false;
  }
  std::array<uint8_t, 16> padded{};
  std::copy_n(bytes, size, padded.begin());
  rule->network = Ip::FromBytes(padded.data(), rule->family);
  return rule->network == rule->ToRange().first;
}

bool ReadRange(const uint8_t*& p, const uint8_t* end, RangeRule* rule) {
  uint64_t length;
  AddressRule first;
  AddressRule last;
  if (!CborReadArgument(p, end, kCborArray, &length) || length != 2 ||
      !ReadAddress(p, end, &first) || !ReadAddress(p, end, &last) ||
      first.ip > last.ip) {
    return false;
  }
  rule->range = {first.ip, last.ip};
  rule->family = first.family == last.family ? first.family : AF_INET6;
  return true;
}

template <typename T>
bool ReadRules(const uint8_t*& p,
               const uint8_t* end,
               bool (*read)(const uint8_t*&, const uint8_t*, T*),
               std::vector<Rule>* rules) {
  uint64_t count;
  if (!CborReadArgument(p, end, kCborArray, &count)) return false;
  // Do not reserve memory for the count, because it could be false.
  for (uint64_t i = 0; i < count; i++) {
    T rule;
    if (!read(p, end, &rule)) return false;
    rules->emplace_back(rule);
  }
  return true;
}
}  // namespace

std::vector<uint8_t> SocketAddressBlockList::Export() const {
  std::vector<AddressRule> addresses;
  std::vector<RangeRule> ranges;
  std::vector<SubnetRule> subnets;
  {
    RwLock::ScopedReadLock lock(mutex_);
    addresses = SortedAddresses();
    ranges = OldestFirst(rules_.ranges);
    subnets = OldestFirst(rules_.subnets);
  }

  std::vector<uint8_t> out;
  CborWriteUint(out, kCborMap, kExportKeyCount);

  CborWriteUint(out, kCborUint, kExportKeyVersion);
  CborWriteUint(out, kCborUint, kExportVersion);

  CborWriteUint(out, kCborUint, kExportKeyAddresses);
  CborWriteUint(out, kCborArray, addresses.size());
  for (const auto& rule : addresses) WriteAddress(out, rule.ip, rule.family);

  CborWriteUint(out, kCborUint, kExportKeySubnets);
  CborWriteUint(out, kCborArray, subnets.size());
  for (const auto& rule : subnets) WriteSubnet(out, rule);

  CborWriteUint(out, kCborUint, kExportKeyRanges);
  CborWriteUint(out, kCborArray, ranges.size());
  for (const auto& rule : ranges) {
    CborWriteUint(out, kCborArray, 2);
    WriteAddress(out, rule.range.first, rule.family);
    WriteAddress(out, rule.range.last, rule.family);
  }
  return out;
}

bool SocketAddressBlockList::Import(const uint8_t* data, size_t size) {
  const uint8_t* p = data;
  const uint8_t* end = data + size;

  uint64_t key_count;
  if (!CborReadArgument(p, end, kCborMap, &key_count)) return false;

  std::vector<Rule> rules;
  bool seen[kExportKeyCount] = {};
  for (uint64_t i = 0; i < key_count; i++) {
    uint64_t key;
    if (!CborReadArgument(p, end, kCborUint, &key)) return false;
    if (key >= kExportKeyCount) {
      // Unknown key.
      if (!CborSkipItem(p, end)) return false;
      continue;
    }
    if (seen[key]) return false;  // Duplicate key.
    seen[key] = true;

    bool ok = false;
    switch (key) {
      case kExportKeyVersion: {
        uint64_t version;
        ok = CborReadArgument(p, end, kCborUint, &version) &&
             version == kExportVersion;
        break;
      }
      case kExportKeyAddresses:
        ok = ReadRules(p, end, ReadAddress, &rules);
        break;
      case kExportKeySubnets:
        ok = ReadRules(p, end, ReadSubnet, &rules);
        break;
      case kExportKeyRanges:
        ok = ReadRules(p, end, ReadRange, &rules);
        break;
    }
    if (!ok) return false;
  }
  if (p != end) return false;

  AddRules(rules);
  return true;
}

size_t SocketAddressBlockList::EstimateMemory() const {
  // The common implementations of the standard library have this many pointers
  // in each node of a container, in addition to the value.
  constexpr size_t kHashNode = 2 * sizeof(void*);
  constexpr size_t kTreeNode = 4 * sizeof(void*);
  const auto nodes = [](const auto& container, size_t overhead) {
    using Value = typename std::decay_t<decltype(container)>::value_type;
    return container.size() * (sizeof(Value) + overhead);
  };
  RwLock::ScopedReadLock lock(mutex_);
  return nodes(rules_.addresses, kHashNode) +
         rules_.addresses.bucket_count() * sizeof(void*) +
         nodes(rules_.ranges, kTreeNode) +
         nodes(rules_.ranges_by_size, kTreeNode) +
         nodes(rules_.subnets, kTreeNode) +
         rules_.blocked_ranges.size() * (sizeof(IpRange) + kTreeNode);
}

void SocketAddressBlockList::MemoryInfo(node::MemoryTracker* tracker) const {
  RwLock::ScopedReadLock lock(mutex_);
  tracker->TrackFieldWithSize(
      "address_rules",
      rules_.addresses.size() * sizeof(decltype(rules_.addresses)::value_type));
  tracker->TrackFieldWithSize(
      "range_rules",
      rules_.ranges.size() * sizeof(decltype(rules_.ranges)::value_type));
  tracker->TrackFieldWithSize(
      "ranges_by_size", rules_.ranges_by_size.size() * sizeof(SizedRange));
  tracker->TrackFieldWithSize(
      "subnet_rules",
      rules_.subnets.size() * sizeof(decltype(rules_.subnets)::value_type));
  tracker->TrackFieldWithSize("blocked_ranges",
                              rules_.blocked_ranges.size() * sizeof(IpRange));
}

SocketAddressBlockListWrap::SocketAddressBlockListWrap(
    Environment* env,
    Local<Object> wrap,
    std::shared_ptr<SocketAddressBlockList> blocklist)
    : BaseObject(env, wrap), blocklist_(std::move(blocklist)) {
  MakeWeak();
  UpdateExternalMemory();
}

SocketAddressBlockListWrap::~SocketAddressBlockListWrap() {
  env()->external_memory_accounter()->Decrease(env()->isolate(),
                                               external_memory_);
}

void SocketAddressBlockListWrap::UpdateExternalMemory() {
  const size_t previous =
      std::exchange(external_memory_, blocklist_->EstimateMemory());
  env()->external_memory_accounter()->Update(
      env()->isolate(),
      static_cast<int64_t>(external_memory_) - static_cast<int64_t>(previous));
}

BaseObjectPtr<SocketAddressBlockListWrap> SocketAddressBlockListWrap::New(
    Environment* env) {
  Local<Object> obj;
  if (!env->blocklist_constructor_template()
           ->InstanceTemplate()
           ->NewInstance(env->context())
           .ToLocal(&obj)) {
    return nullptr;
  }
  BaseObjectPtr<SocketAddressBlockListWrap> wrap =
      MakeBaseObject<SocketAddressBlockListWrap>(env, obj);
  CHECK(wrap);
  return wrap;
}

BaseObjectPtr<SocketAddressBlockListWrap> SocketAddressBlockListWrap::New(
    Environment* env, std::shared_ptr<SocketAddressBlockList> blocklist) {
  Local<Object> obj;
  if (!env->blocklist_constructor_template()
           ->InstanceTemplate()
           ->NewInstance(env->context())
           .ToLocal(&obj)) {
    return nullptr;
  }
  BaseObjectPtr<SocketAddressBlockListWrap> wrap =
      MakeBaseObject<SocketAddressBlockListWrap>(
          env, obj, std::move(blocklist));
  CHECK(wrap);
  return wrap;
}

void SocketAddressBlockListWrap::New(const FunctionCallbackInfo<Value>& args) {
  CHECK(args.IsConstructCall());
  Environment* env = Environment::GetCurrent(args);
  new SocketAddressBlockListWrap(env, args.This());
}

namespace {
// Replaces AF_UNSPEC with the family that the address is written in. Only IPv6
// addresses have colons.
int32_t ResolveFamily(int32_t family, std::string_view address) {
  if (family != AF_UNSPEC) return family;
  return address.find(':') == std::string_view::npos ? AF_INET : AF_INET6;
}

// Reads an address that is a string or a SocketAddress. Returns false if it is
// a string that is not valid.
bool ReadAddress(Environment* env,
                 Local<Value> value,
                 int32_t family,
                 SocketAddress* address) {
  if (value->IsString()) {
    Utf8Value host(env->isolate(), value);
    return SocketAddress::New(
        ResolveFamily(family, host.ToStringView()), *host, 0, address);
  }
  CHECK(SocketAddressBase::HasInstance(env, value));
  *address = *BaseObject::FromJSObject<SocketAddressBase>(value)->address();
  return true;
}
}  // namespace

bool SocketAddressBlockListWrap::ReadRules(
    const FunctionCallbackInfo<Value>& args,
    std::vector<SocketAddressBlockList::Rule>* rules) {
  Environment* env = Environment::GetCurrent(args);
  Isolate* isolate = env->isolate();
  constexpr uint32_t kElementsPerRule = 4;
  CHECK(args[0]->IsArray());
  Local<Array> elements = args[0].As<Array>();
  CHECK_EQ(elements->Length() % kElementsPerRule, 0);
  const uint32_t count = elements->Length() / kElementsPerRule;

  const auto invalid = [&](uint32_t index) {
    args.GetReturnValue().Set(-1 - static_cast<int32_t>(index));
    return false;
  };

  rules->reserve(count);
  for (uint32_t i = 0; i < count; i++) {
    HandleScope handle_scope(isolate);
    Local<Value> element[kElementsPerRule];
    for (uint32_t j = 0; j < kElementsPerRule; j++) {
      if (!elements->Get(env->context(), i * kElementsPerRule + j)
               .ToLocal(&element[j])) {
        return false;
      }
    }

    CHECK(element[0]->IsUint32());
    CHECK(element[1]->IsInt32());
    const int32_t family = element[1].As<Int32>()->Value();
    SocketAddress first;
    if (!ReadAddress(env, element[2], family, &first)) {
      return invalid(i);
    }
    switch (element[0].As<Uint32>()->Value()) {
      case kAddressRule:
        rules->emplace_back(SocketAddressBlockList::MakeAddressRule(first));
        break;
      case kRangeRule: {
        SocketAddress last;
        if (!ReadAddress(env, element[3], family, &last)) {
          return invalid(i);
        }
        const auto rule = SocketAddressBlockList::MakeRangeRule(first, last);
        if (!rule) return invalid(i);
        rules->emplace_back(*rule);
        break;
      }
      case kSubnetRule: {
        CHECK(element[3]->IsInt32());
        const int prefix = element[3].As<Int32>()->Value();
        CHECK_GE(prefix, 0);
        CHECK_LE(prefix, first.family() == AF_INET ? 32 : 128);
        rules->emplace_back(
            SocketAddressBlockList::MakeSubnetRule(first, prefix));
        break;
      }
      default:
        UNREACHABLE();
    }
  }

  return true;
}

void SocketAddressBlockListWrap::AddRules(
    const FunctionCallbackInfo<Value>& args) {
  SocketAddressBlockListWrap* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());
  std::vector<SocketAddressBlockList::Rule> rules;
  if (!ReadRules(args, &rules)) return;
  wrap->blocklist_->AddRules(rules);
  wrap->UpdateExternalMemory();
  args.GetReturnValue().Set(static_cast<uint32_t>(rules.size()));
}

void SocketAddressBlockListWrap::RemoveRules(
    const FunctionCallbackInfo<Value>& args) {
  SocketAddressBlockListWrap* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());
  std::vector<SocketAddressBlockList::Rule> rules;
  if (!ReadRules(args, &rules)) return;
  const size_t removed = wrap->blocklist_->RemoveRules(rules);
  wrap->UpdateExternalMemory();
  args.GetReturnValue().Set(static_cast<uint32_t>(removed));
}

void SocketAddressBlockListWrap::Check(
    const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  SocketAddressBlockListWrap* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());

  CHECK(SocketAddressBase::HasInstance(env, args[0]));
  SocketAddressBase* addr;
  ASSIGN_OR_RETURN_UNWRAP(&addr, args[0]);

  args.GetReturnValue().Set(wrap->blocklist_->Apply(*addr->address()));
}

bool SocketAddressBlockListWrap::FastCheck(Local<Object> receiver,
                                           Local<Object> addr_obj) {
  TRACK_V8_FAST_API_CALL("blocklist.check");
  SocketAddressBlockListWrap* wrap =
      FromJSObject<SocketAddressBlockListWrap>(receiver);
  SocketAddressBase* addr = FromJSObject<SocketAddressBase>(addr_obj);
  return wrap->blocklist_->Apply(*addr->address());
}

CFunction SocketAddressBlockListWrap::fast_check_(
    CFunction::Make(&SocketAddressBlockListWrap::FastCheck));

void SocketAddressBlockListWrap::CheckString(
    const FunctionCallbackInfo<Value>& args) {
  SocketAddressBlockListWrap* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());

  CHECK(args[0]->IsString());
  CHECK(args[1]->IsInt32());

  Utf8Value address(args.GetIsolate(), args[0]);
  int32_t family =
      ResolveFamily(args[1].As<Int32>()->Value(), address.ToStringView());

  SocketAddress addr;
  if (!SocketAddress::New(family, *address, 0, &addr)) {
    // Invalid address string — return false (not blocked).
    args.GetReturnValue().Set(false);
    return;
  }

  args.GetReturnValue().Set(wrap->blocklist_->Apply(addr));
}

bool SocketAddressBlockListWrap::FastCheckString(
    Local<Object> receiver,
    const FastOneByteString& address,
    int32_t family,
    // NOLINTNEXTLINE(runtime/references) This is V8 api.
    FastApiCallbackOptions& options) {
  family = ResolveFamily(family, {address.data, address.length});

  // FastOneByteString is not NUL-terminated. Copy onto the stack
  // before any other work: a GC would invalidate `address`.
  //
  // uv_ip6_addr only needs the address part (≤39 chars) plus an
  // optional %zone. A zone longer than UV_IF_NAMESIZE is unknown
  // (scope_id 0), same as omitting it. Keep that behavior when the
  // full string does not fit so Fast API and CheckString agree.
  constexpr size_t kMax = INET6_ADDRSTRLEN + UV_IF_NAMESIZE;
  char buf[kMax];
  if (address.length < kMax) {
    memcpy(buf, address.data, address.length);
    buf[address.length] = '\0';
  } else if (family == AF_INET6) {
    // uv_ip4_addr rejects %zone. Only IPv6 may drop an overlong zone
    // (unknown zone → scope_id 0, same as uv_ip6_addr).
    // uv_ip6_addr copies the address part into a 40-byte buffer
    // (39 chars + NUL). A 40+ char prefix (mixed notation) is
    // truncated and fails inet_pton — do not keep the full prefix.
    const char* percent =
        static_cast<const char*>(memchr(address.data, '%', address.length));
    if (percent == nullptr) return false;
    const size_t addr_len = static_cast<size_t>(percent - address.data);
    if (addr_len >= 40) return false;
    memcpy(buf, address.data, addr_len);
    buf[addr_len] = '\0';
  } else {
    return false;
  }
  USE(options);

  TRACK_V8_FAST_API_CALL("blocklist.checkString");
  SocketAddressBlockListWrap* wrap =
      FromJSObject<SocketAddressBlockListWrap>(receiver);
  SocketAddress addr;
  if (!SocketAddress::New(family, buf, 0, &addr)) return false;
  return wrap->blocklist_->Apply(addr);
}

CFunction SocketAddressBlockListWrap::fast_check_string_(
    CFunction::Make(&SocketAddressBlockListWrap::FastCheckString));

void SocketAddressBlockListWrap::Match(
    const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  SocketAddressBlockListWrap* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());
  CHECK(args[1]->IsInt32());

  SocketAddress address;
  std::vector<std::string> rules;
  if (ReadAddress(env, args[0], args[1].As<Int32>()->Value(), &address)) {
    rules = wrap->blocklist_->Match(address);
  }
  Local<Value> result;
  if (ToV8Value(env->context(), rules).ToLocal(&result)) {
    args.GetReturnValue().Set(result);
  }
}

void SocketAddressBlockListWrap::GetRules(
    const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  SocketAddressBlockListWrap* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());
  Local<Array> rules;
  if (wrap->blocklist_->ListRules(env).ToLocal(&rules))
    args.GetReturnValue().Set(rules);
}

void SocketAddressBlockListWrap::Export(
    const FunctionCallbackInfo<Value>& args) {
  SocketAddressBlockListWrap* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());
  Isolate* isolate = args.GetIsolate();
  const std::vector<uint8_t> data = wrap->blocklist_->Export();
  auto store = ArrayBuffer::NewBackingStore(isolate, data.size());
  memcpy(store->Data(), data.data(), data.size());
  args.GetReturnValue().Set(Uint8Array::New(
      ArrayBuffer::New(isolate, std::move(store)), 0, data.size()));
}

void SocketAddressBlockListWrap::Import(
    const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  SocketAddressBlockListWrap* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());
  CHECK(args[0]->IsUint8Array());
  ArrayBufferViewContents<uint8_t> data(args[0]);
  if (!wrap->blocklist_->Import(data.data(), data.length())) {
    return THROW_ERR_INVALID_ARG_VALUE(env, "Invalid BlockList export data");
  }
  wrap->UpdateExternalMemory();
}

void SocketAddressBlockListWrap::GetSize(
    const FunctionCallbackInfo<Value>& args) {
  SocketAddressBlockListWrap* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());
  args.GetReturnValue().Set(static_cast<double>(wrap->blocklist_->size()));
}

void SocketAddressBlockListWrap::ReplaceRules(
    const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  SocketAddressBlockListWrap* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());
  CHECK(HasInstance(env, args[0]));
  SocketAddressBlockListWrap* other;
  ASSIGN_OR_RETURN_UNWRAP(&other, args[0]);
  wrap->blocklist_->ReplaceRules(*other->blocklist_);
  wrap->UpdateExternalMemory();
}

void SocketAddressBlockListWrap::Clear(
    const FunctionCallbackInfo<Value>& args) {
  SocketAddressBlockListWrap* wrap;
  ASSIGN_OR_RETURN_UNWRAP(&wrap, args.This());
  wrap->blocklist_->Clear();
  wrap->UpdateExternalMemory();
}

void SocketAddressBlockListWrap::MemoryInfo(MemoryTracker* tracker) const {
  blocklist_->MemoryInfo(tracker);
}

std::unique_ptr<worker::TransferData>
SocketAddressBlockListWrap::CloneForMessaging() const {
  return std::make_unique<TransferData>(this);
}

bool SocketAddressBlockListWrap::HasInstance(Environment* env,
                                             Local<Value> value) {
  return GetConstructorTemplate(env)->HasInstance(value);
}

Local<FunctionTemplate> SocketAddressBlockListWrap::GetConstructorTemplate(
    Environment* env) {
  Local<FunctionTemplate> tmpl = env->blocklist_constructor_template();
  if (tmpl.IsEmpty()) {
    Isolate* isolate = env->isolate();
    tmpl = NewFunctionTemplate(isolate, SocketAddressBlockListWrap::New);
    tmpl->SetClassName(FIXED_ONE_BYTE_STRING(env->isolate(), "BlockList"));
    tmpl->InstanceTemplate()->SetInternalFieldCount(kInternalFieldCount);
    SetProtoMethod(isolate, tmpl, "addRules", AddRules);
    SetProtoMethod(isolate, tmpl, "removeRules", RemoveRules);
    SetFastMethod(
        isolate, tmpl->PrototypeTemplate(), "check", Check, &fast_check_);
    SetFastMethod(isolate,
                  tmpl->PrototypeTemplate(),
                  "checkString",
                  CheckString,
                  &fast_check_string_);
    SetProtoMethodNoSideEffect(isolate, tmpl, "match", Match);
    SetProtoMethod(isolate, tmpl, "getRules", GetRules);
    SetProtoMethodNoSideEffect(isolate, tmpl, "getSize", GetSize);
    SetProtoMethod(isolate, tmpl, "replaceRules", ReplaceRules);
    SetProtoMethod(isolate, tmpl, "clear", Clear);
    SetProtoMethodNoSideEffect(isolate, tmpl, "export", Export);
    SetProtoMethod(isolate, tmpl, "import", Import);
    env->set_blocklist_constructor_template(tmpl);
  }
  return tmpl;
}

void SocketAddressBlockListWrap::Initialize(Local<Object> target,
                                            Local<Value> unused,
                                            Local<Context> context,
                                            void* priv) {
  Environment* env = Environment::GetCurrent(context);

  SetConstructorFunction(context,
                         target,
                         "BlockList",
                         GetConstructorTemplate(env),
                         SetConstructorFunctionFlag::NONE);

  SocketAddressBase::Initialize(env, target);

  NODE_DEFINE_CONSTANT(target, AF_INET);
  NODE_DEFINE_CONSTANT(target, AF_INET6);
  NODE_DEFINE_CONSTANT(target, AF_UNSPEC);
  NODE_DEFINE_CONSTANT(target, kAddressRule);
  NODE_DEFINE_CONSTANT(target, kRangeRule);
  NODE_DEFINE_CONSTANT(target, kSubnetRule);
}

BaseObjectPtr<BaseObject> SocketAddressBlockListWrap::TransferData::Deserialize(
    Environment* env,
    Local<Context> context,
    std::unique_ptr<worker::TransferData> self) {
  return New(env, std::move(blocklist_));
}

void SocketAddressBlockListWrap::TransferData::MemoryInfo(
    MemoryTracker* tracker) const {
  blocklist_->MemoryInfo(tracker);
}

bool SocketAddressBase::HasInstance(Environment* env, Local<Value> value) {
  return GetConstructorTemplate(env)->HasInstance(value);
}

Local<FunctionTemplate> SocketAddressBase::GetConstructorTemplate(
    Environment* env) {
  Local<FunctionTemplate> tmpl = env->socketaddress_constructor_template();
  if (tmpl.IsEmpty()) {
    Isolate* isolate = env->isolate();
    tmpl = NewFunctionTemplate(isolate, New);
    tmpl->SetClassName(FIXED_ONE_BYTE_STRING(env->isolate(), "SocketAddress"));
    tmpl->InstanceTemplate()->SetInternalFieldCount(
        SocketAddressBase::kInternalFieldCount);
    SetProtoMethod(isolate, tmpl, "detail", Detail);
    SetProtoMethod(isolate, tmpl, "legacyDetail", LegacyDetail);
    SetProtoMethodNoSideEffect(isolate, tmpl, "flowlabel", GetFlowLabel);
    env->set_socketaddress_constructor_template(tmpl);
  }
  return tmpl;
}

void SocketAddressBase::Initialize(Environment* env, Local<Object> target) {
  SetConstructorFunction(env->context(),
                         target,
                         "SocketAddress",
                         GetConstructorTemplate(env),
                         SetConstructorFunctionFlag::NONE);
}

BaseObjectPtr<SocketAddressBase> SocketAddressBase::Create(
    Environment* env, std::shared_ptr<SocketAddress> address) {
  Local<Object> obj;
  if (!GetConstructorTemplate(env)
           ->InstanceTemplate()
           ->NewInstance(env->context())
           .ToLocal(&obj)) {
    return nullptr;
  }

  return MakeBaseObject<SocketAddressBase>(env, obj, std::move(address));
}

void SocketAddressBase::New(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  CHECK(args.IsConstructCall());
  CHECK(args[0]->IsString());  // address
  CHECK(args[1]->IsInt32());   // port
  CHECK(args[2]->IsInt32());   // family
  CHECK(args[3]->IsUint32());  // flow label

  Utf8Value address(env->isolate(), args[0]);
  int32_t port = args[1].As<Int32>()->Value();
  int32_t family = args[2].As<Int32>()->Value();
  uint32_t flow_label = args[3].As<Uint32>()->Value();

  std::shared_ptr<SocketAddress> addr = std::make_shared<SocketAddress>();

  if (!SocketAddress::New(family, *address, port, addr.get()))
    return THROW_ERR_INVALID_ADDRESS(env);

  addr->set_flow_label(flow_label);

  new SocketAddressBase(env, args.This(), std::move(addr));
}

void SocketAddressBase::Detail(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  CHECK(args[0]->IsObject());
  Local<Object> detail = args[0].As<Object>();

  SocketAddressBase* base;
  ASSIGN_OR_RETURN_UNWRAP(&base, args.This());

  Local<Value> address;
  if (!ToV8Value(env->context(), base->address_->address()).ToLocal(&address))
    return;

  if (detail->Set(env->context(), env->address_string(), address).IsJust() &&
      detail
          ->Set(env->context(),
                env->port_string(),
                Int32::New(env->isolate(), base->address_->port()))
          .IsJust() &&
      detail
          ->Set(env->context(),
                env->family_string(),
                Int32::New(env->isolate(), base->address_->family()))
          .IsJust() &&
      detail
          ->Set(env->context(),
                env->flowlabel_string(),
                Uint32::New(env->isolate(), base->address_->flow_label()))
          .IsJust()) {
    args.GetReturnValue().Set(detail);
  }
}

void SocketAddressBase::GetFlowLabel(const FunctionCallbackInfo<Value>& args) {
  SocketAddressBase* base;
  ASSIGN_OR_RETURN_UNWRAP(&base, args.This());
  args.GetReturnValue().Set(base->address_->flow_label());
}

void SocketAddressBase::LegacyDetail(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  SocketAddressBase* base;
  ASSIGN_OR_RETURN_UNWRAP(&base, args.This());
  Local<Object> address;
  if (!base->address_->ToJS(env).ToLocal(&address)) return;
  args.GetReturnValue().Set(address);
}

SocketAddressBase::SocketAddressBase(Environment* env,
                                     Local<Object> wrap,
                                     std::shared_ptr<SocketAddress> address)
    : BaseObject(env, wrap), address_(std::move(address)) {
  MakeWeak();
}

void SocketAddressBase::MemoryInfo(MemoryTracker* tracker) const {
  tracker->TrackField("address", address_);
}

std::unique_ptr<worker::TransferData> SocketAddressBase::CloneForMessaging()
    const {
  return std::make_unique<TransferData>(this);
}

void SocketAddressBase::TransferData::MemoryInfo(MemoryTracker* tracker) const {
  tracker->TrackField("address", address_);
}

BaseObjectPtr<BaseObject> SocketAddressBase::TransferData::Deserialize(
    Environment* env,
    v8::Local<v8::Context> context,
    std::unique_ptr<worker::TransferData> self) {
  return SocketAddressBase::Create(env, std::move(address_));
}

}  // namespace node

NODE_BINDING_CONTEXT_AWARE_INTERNAL(
    block_list, node::SocketAddressBlockListWrap::Initialize)
