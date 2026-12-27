/*
 * ngtcp2
 *
 * Copyright (c) 2017 ngtcp2 contributors
 * Copyright (c) 2012 nghttp2 contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE
 * LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
 * OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
 * WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
#include "util.h"

#ifdef HAVE_ARPA_INET_H
#  include <arpa/inet.h>
#endif // defined(HAVE_ARPA_INET_H)
#ifdef HAVE_NETINET_IN_H
#  include <netinet/in.h>
#endif // defined(HAVE_NETINET_IN_H)
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/mman.h>

#include <cassert>
#include <cstring>
#include <cstdlib>
#include <chrono>
#include <array>
#include <fstream>
#include <algorithm>
#include <limits>
#include <charconv>
#include <utility>

#include "template.h"

using namespace std::literals;

namespace ngtcp2 {

namespace util {

std::expected<HPKEPrivateKey, Error>
read_hpke_private_key_pem(const std::filesystem::path &path);

std::expected<std::vector<uint8_t>, Error>
read_pem(const std::filesystem::path &path, std::string_view name,
         std::string_view type);

std::expected<void, Error> write_pem(const std::filesystem::path &path,
                                     std::string_view name,
                                     std::string_view type,
                                     std::span<const uint8_t> data);

std::string decode_hex(std::string_view s) {
  assert(s.size() % 2 == 0);
  std::string res(s.size() / 2, '0');
  auto p = std::ranges::begin(res);
  for (auto it = std::ranges::begin(s); it != std::ranges::end(s); it += 2) {
    *p++ = static_cast<char>((hex_to_uint(*it) << 4) | hex_to_uint(*(it + 1)));
  }
  return res;
}

namespace {
// format_fraction2 formats |n| as fraction part of integer.  |n| is
// considered as fraction, and its precision is 3 digits.  The last
// digit is ignored.  The precision of the resulting fraction is 2
// digits.
std::string format_fraction2(uint32_t n) {
  n /= 10;

  if (n < 10) {
    return {'.', '0', static_cast<char>('0' + n)};
  }
  return {'.', static_cast<char>('0' + n / 10),
          static_cast<char>('0' + (n % 10))};
}
} // namespace

namespace {
// round2even rounds the last digit of |n| so that the n / 10 becomes
// even.
uint64_t round2even(uint64_t n) {
  if (n % 10 == 5) {
    if ((n / 10) & 1) {
      n += 10;
    }
  } else {
    n += 5;
  }
  return n;
}
} // namespace

std::string format_durationf(uint64_t ns) {
  static constexpr std::string_view units[] = {"us"sv, "ms"sv, "s"sv};
  if (ns < 1000) {
    return format_uint(ns) + "ns";
  }
  auto unit = 0;
  if (ns < 1000000) {
    // do nothing
  } else if (ns < 1000000000) {
    ns /= 1000;
    unit = 1;
  } else {
    ns /= 1000000;
    unit = 2;
  }

  ns = round2even(ns);

  if (ns / 1000 >= 1000 && unit < 2) {
    ns /= 1000;
    ++unit;
  }

  auto res = format_uint(ns / 1000);
  res += format_fraction2(static_cast<uint32_t>(ns % 1000));
  res += units[unit];

  return res;
}

std::mt19937 make_mt19937() {
  std::random_device rd;
  return std::mt19937(rd());
}

ngtcp2_tstamp timestamp() {
  return static_cast<ngtcp2_tstamp>(
    std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch())
      .count());
}

ngtcp2_tstamp system_clock_now() {
  return static_cast<ngtcp2_tstamp>(
    std::chrono::floor<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch())
      .count());
}

bool numeric_host(const char *hostname) {
  return numeric_host(hostname, AF_INET) || numeric_host(hostname, AF_INET6);
}

bool numeric_host(const char *hostname, int family) {
  int rv;
  std::array<uint8_t, sizeof(struct in6_addr)> dst;

  rv = inet_pton(family, hostname, dst.data());

  return rv == 1;
}

namespace {
uint8_t *hexdump_addr(uint8_t *dest, size_t addr) {
  // Lower 32 bits are displayed.
  return format_hex(static_cast<uint32_t>(addr), dest);
}
} // namespace

namespace {
uint8_t *hexdump_ascii(uint8_t *dest, std::span<const uint8_t> data) {
  *dest++ = '|';

  for (auto c : data) {
    if (0x20 <= c && c <= 0x7E) {
      *dest++ = c;
    } else {
      *dest++ = '.';
    }
  }

  *dest++ = '|';

  return dest;
}
} // namespace

namespace {
uint8_t *hexdump8(uint8_t *dest, std::span<const uint8_t> data) {
  for (auto c : data) {
    dest = format_hex(c, dest);
    *dest++ = ' ';
  }

  for (auto i = data.size(); i < 8; ++i) {
    *dest++ = ' ';
    *dest++ = ' ';
    *dest++ = ' ';
  }

  return dest;
}
} // namespace

namespace {
uint8_t *hexdump16(uint8_t *dest, std::span<const uint8_t> data) {
  if (data.size() > 8) {
    dest = hexdump8(dest, {data.data(), 8});
    *dest++ = ' ';
    dest = hexdump8(dest, data.subspan(8));
    *dest++ = ' ';
  } else {
    dest = hexdump8(dest, data);
    *dest++ = ' ';
    dest = hexdump8(dest, {});
    *dest++ = ' ';
  }

  return dest;
}
} // namespace

namespace {
uint8_t *hexdump_line(uint8_t *dest, std::span<const uint8_t> data,
                      size_t addr) {
  dest = hexdump_addr(dest, addr);
  *dest++ = ' ';
  *dest++ = ' ';

  dest = hexdump16(dest, data);

  return hexdump_ascii(dest, data);
}
} // namespace

namespace {
std::expected<void, Error> hexdump_write(int fd,
                                         std::span<const uint8_t> data) {
  ssize_t nwrite;

  for (;
       (nwrite = write(fd, data.data(), data.size())) == -1 && errno == EINTR;)
    ;
  if (nwrite == -1) {
    return std::unexpected{Error::IO};
  }

  return {};
}
} // namespace

std::expected<void, Error> hexdump(FILE *out, std::span<const uint8_t> data) {
  if (data.empty()) {
    return {};
  }

  // min_space is the additional minimum space that the buffer must
  // accept, which is the size of a single full line output + one
  // repeat line marker ("*\n").  If the remaining buffer size is less
  // than that, flush the buffer and reset.
  constexpr auto min_space = 79UZ + 2UZ;

  auto fd = fileno(out);
  std::array<uint8_t, 4096> buf;
  auto input = data;
  auto last = buf.data();
  auto repeated = false;
  std::span<const uint8_t> s, last_s{};

  for (; !input.empty(); input = input.subspan(s.size())) {
    s = input;

    if (s.size() >= 16) {
      s = s.first(16);

      if (std::ranges::equal(last_s, s)) {
        if (repeated) {
          continue;
        }

        repeated = true;

        *last++ = '*';
        *last++ = '\n';

        continue;
      }

      repeated = false;
    }

    last = hexdump_line(last, s, as_unsigned(s.data() - data.data()));
    *last++ = '\n';
    last_s = s;

    auto len = static_cast<size_t>(last - buf.data());
    if (len + min_space > buf.size()) {
      if (auto rv = hexdump_write(fd, {buf.data(), len}); !rv) {
        return rv;
      }

      last = buf.data();
    }
  }

  last = hexdump_addr(last, data.size());
  *last++ = '\n';

  auto len = static_cast<size_t>(last - buf.data());
  if (len) {
    return hexdump_write(fd, {buf.data(), len});
  }

  return {};
}

ngtcp2_cid make_cid_key(std::span<const uint8_t> cid) {
  assert(cid.size() <= NGTCP2_MAX_CIDLEN);

  ngtcp2_cid res;

  std::ranges::copy(cid, std::ranges::begin(res.data));
  res.datalen = cid.size();

  return res;
}

std::string straddr(const sockaddr *sa, socklen_t salen) {
  std::array<char, NI_MAXHOST> host;
  std::array<char, NI_MAXSERV> port;

  auto rv = getnameinfo(sa, salen, host.data(), host.size(), port.data(),
                        port.size(), NI_NUMERICHOST | NI_NUMERICSERV);
  if (rv != 0) {
    std::println(stderr, "getnameinfo: {}", gai_strerror(rv));
    return "";
  }
  std::string res = "[";
  res.append(host.data(), strlen(host.data()));
  res += "]:";
  res.append(port.data(), strlen(port.data()));
  return res;
}

std::string straddr(const Address &addr) {
  return straddr(addr.as_sockaddr(), addr.size());
}

bool prohibited_port(uint16_t port) {
  switch (port) {
  case 1900:
  case 5353:
  case 11211:
  case 20800:
  case 27015:
    return true;
  default:
    return port < 1024;
  }
}

std::string_view strccalgo(ngtcp2_cc_algo cc_algo) {
  switch (cc_algo) {
  case NGTCP2_CC_ALGO_RENO:
    return "reno"sv;
  case NGTCP2_CC_ALGO_CUBIC:
    return "cubic"sv;
  case NGTCP2_CC_ALGO_BBR:
    return "bbr"sv;
  default:
    assert(0);
    abort();
  }
}

namespace {
constexpr bool rws(char c) { return c == '\t' || c == ' '; }
} // namespace

std::expected<std::unordered_map<std::string, std::string>, Error>
read_mime_types(const std::filesystem::path &filename) {
  std::ifstream f(filename);
  if (!f) {
    return std::unexpected{Error::IO};
  }

  std::unordered_map<std::string, std::string> dest;

  std::string line;
  while (std::getline(f, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }

    auto p = std::ranges::find_if(line, rws);
    if (p == std::ranges::begin(line) || p == std::ranges::end(line)) {
      continue;
    }

    auto media_type = std::string{std::ranges::begin(line), p};
    for (;;) {
      auto ext = std::ranges::find_if_not(p, std::ranges::end(line), rws);
      if (ext == std::ranges::end(line)) {
        break;
      }

      p = std::ranges::find_if(ext, std::ranges::end(line), rws);
      auto key = "."s;
      key += std::string{ext, p};
      dest.emplace(key, media_type);
    }
  }

  return dest;
}

std::string format_duration(ngtcp2_duration n) {
  if (n >= 3600 * NGTCP2_SECONDS && (n % (3600 * NGTCP2_SECONDS)) == 0) {
    return format_uint(n / (3600 * NGTCP2_SECONDS)) + 'h';
  }
  if (n >= 60 * NGTCP2_SECONDS && (n % (60 * NGTCP2_SECONDS)) == 0) {
    return format_uint(n / (60 * NGTCP2_SECONDS)) + 'm';
  }
  if (n >= NGTCP2_SECONDS && (n % NGTCP2_SECONDS) == 0) {
    return format_uint(n / NGTCP2_SECONDS) + 's';
  }
  if (n >= NGTCP2_MILLISECONDS && (n % NGTCP2_MILLISECONDS) == 0) {
    return format_uint(n / NGTCP2_MILLISECONDS) + "ms";
  }
  if (n >= NGTCP2_MICROSECONDS && (n % NGTCP2_MICROSECONDS) == 0) {
    return format_uint(n / NGTCP2_MICROSECONDS) + "us";
  }
  return format_uint(n) + "ns";
}

namespace {
std::expected<std::pair<uint64_t, size_t>, Error>
parse_uint_internal(std::string_view s) {
  uint64_t res = 0;

  if (s.empty()) {
    return std::unexpected{Error::INVALID_ARGUMENT};
  }

  for (size_t i = 0; i < s.size(); ++i) {
    auto c = s[i];
    if (!is_digit(c)) {
      if (i == 0) {
        return std::unexpected{Error::INVALID_ARGUMENT};
      }

      return {{res, i}};
    }

    auto d = static_cast<uint64_t>(c - '0');
    if (res > (std::numeric_limits<uint64_t>::max() - d) / 10) {
      return std::unexpected{Error::INTEGER_OVERFLOW};
    }

    res *= 10;
    res += d;
  }

  return {{res, s.size()}};
}
} // namespace

std::expected<uint64_t, Error> parse_uint(std::string_view s) {
  auto o = parse_uint_internal(s);
  if (!o) {
    return std::unexpected{o.error()};
  }
  auto [res, idx] = *o;
  if (idx != s.size()) {
    return std::unexpected{Error::INVALID_ARGUMENT};
  }
  return res;
}

std::expected<uint64_t, Error> parse_uint_iec(std::string_view s) {
  auto o = parse_uint_internal(s);
  if (!o) {
    return std::unexpected{o.error()};
  }
  auto [res, idx] = *o;
  if (idx == s.size()) {
    return res;
  }
  if (idx + 1 != s.size()) {
    return std::unexpected{Error::INVALID_ARGUMENT};
  }

  uint64_t m;
  switch (s[idx]) {
  case 'G':
  case 'g':
    m = 1 << 30;
    break;
  case 'M':
  case 'm':
    m = 1 << 20;
    break;
  case 'K':
  case 'k':
    m = 1 << 10;
    break;
  default:
    return std::unexpected{Error::INVALID_ARGUMENT};
  }

  if (res > std::numeric_limits<uint64_t>::max() / m) {
    return std::unexpected{Error::INTEGER_OVERFLOW};
  }

  return res * m;
}

std::expected<uint64_t, Error> parse_duration(std::string_view s) {
  auto o = parse_uint_internal(s);
  if (!o) {
    return std::unexpected{o.error()};
  }
  auto [res, idx] = *o;
  if (idx == s.size()) {
    return res * NGTCP2_SECONDS;
  }

  uint64_t m;
  if (idx + 1 == s.size()) {
    switch (s[idx]) {
    case 'H':
    case 'h':
      m = 3600 * NGTCP2_SECONDS;
      break;
    case 'M':
    case 'm':
      m = 60 * NGTCP2_SECONDS;
      break;
    case 'S':
    case 's':
      m = NGTCP2_SECONDS;
      break;
    default:
      return std::unexpected{Error::INVALID_ARGUMENT};
    }
  } else if (idx + 2 == s.size() && (s[idx + 1] == 's' || s[idx + 1] == 'S')) {
    switch (s[idx]) {
    case 'M':
    case 'm':
      m = NGTCP2_MILLISECONDS;
      break;
    case 'U':
    case 'u':
      m = NGTCP2_MICROSECONDS;
      break;
    case 'N':
    case 'n':
      return res;
    default:
      return std::unexpected{Error::INVALID_ARGUMENT};
    }
  } else {
    return std::unexpected{Error::INVALID_ARGUMENT};
  }

  if (res > std::numeric_limits<uint64_t>::max() / m) {
    return std::unexpected{Error::INTEGER_OVERFLOW};
  }

  return res * m;
}

namespace {
template <typename InputIt> InputIt eat_file(InputIt first, InputIt last) {
  if (first == last) {
    *first++ = '/';
    return first;
  }

  if (*(last - 1) == '/') {
    return last;
  }

  auto p = last;
  for (; p != first && *(p - 1) != '/'; --p)
    ;
  if (p == first) {
    // this should not happened in normal case, where we expect path
    // starts with '/'
    *first++ = '/';
    return first;
  }

  return p;
}
} // namespace

namespace {
template <typename InputIt> InputIt eat_dir(InputIt first, InputIt last) {
  auto p = eat_file(first, last);

  --p;

  assert(*p == '/');

  return eat_file(first, p);
}
} // namespace

namespace {
template <typename InputIt> InputIt skip_slash(InputIt first, InputIt last) {
  return std::ranges::find_if(first, last, [](auto c) { return c != '/'; });
}
} // namespace

std::expected<std::string, Error> normalize_path(std::string_view path) {
  constexpr auto max_path = 1024UZ;

  if (path.size() > max_path) {
    return std::unexpected{Error::INVALID_ARGUMENT};
  }

  assert(path.size() > 0);
  assert(path[0] == '/');

  std::array<char, max_path> res;
  auto p = res.data();

  auto first = std::ranges::begin(path);
  auto last = std::ranges::end(path);

  *p++ = '/';
  ++first;
  for (; first != last && *first == '/'; ++first)
    ;

  for (; first != last;) {
    if (*first == '.') {
      if (first + 1 == last) {
        break;
      }
      if (*(first + 1) == '/') {
        first += 2;
        first = skip_slash(first, last);
        continue;
      }
      if (*(first + 1) == '.') {
        if (first + 2 == last) {
          p = eat_dir(res.data(), p);
          break;
        }
        if (*(first + 2) == '/') {
          p = eat_dir(res.data(), p);
          first += 3;
          first = skip_slash(first, last);
          continue;
        }
      }
    }
    auto slash = std::ranges::find(first, last, '/');
    if (slash == last) {
      p = std::ranges::copy(first, last, p).out;
      break;
    }
    p = std::ranges::copy(first, slash + 1, p).out;
    first = skip_slash(slash + 1, last);
  }
  return std::string{res.data(), p};
}

std::expected<void, Error> make_socket_nonblocking(int fd) {
  int rv;
  int flags;

  while ((flags = fcntl(fd, F_GETFL, 0)) == -1 && errno == EINTR)
    ;
  if (flags == -1) {
    return std::unexpected{Error::SYSCALL};
  }

  while ((rv = fcntl(fd, F_SETFL, flags | O_NONBLOCK)) == -1 && errno == EINTR)
    ;

  if (rv == -1) {
    return std::unexpected{Error::SYSCALL};
  }

  return {};
}

std::expected<int, Error> create_nonblock_socket(int domain, int type,
                                                 int protocol) {
#ifdef SOCK_NONBLOCK
  auto fd = socket(domain, type | SOCK_NONBLOCK, protocol);
  if (fd == -1) {
    return std::unexpected{Error::SYSCALL};
  }
#else  // !defined(SOCK_NONBLOCK)
  auto fd = socket(domain, type, protocol);
  if (fd == -1) {
    return std::unexpected{Error::SYSCALL};
  }

  make_socket_nonblocking(fd);
#endif // !defined(SOCK_NONBLOCK)

  return fd;
}

std::expected<uint32_t, Error> parse_version(std::string_view s) {
  if (!util::istarts_with(s, "0x"sv)) {
    return std::unexpected{Error::INVALID_ARGUMENT};
  }
  auto k = s.substr(2);
  auto k_last = k.data() + k.size();
  uint32_t v;
  auto rv = std::from_chars(k.data(), k_last, v, 16);
  if (rv.ptr != k_last || rv.ec != std::errc{}) {
    return std::unexpected{Error::INVALID_ARGUMENT};
  }

  return v;
}

std::expected<std::vector<uint8_t>, Error>
read_token(const std::filesystem::path &path) {
  return read_pem(path, "token"sv, "QUIC TOKEN"sv);
}

std::expected<void, Error> write_token(const std::filesystem::path &path,
                                       std::span<const uint8_t> token) {
  return write_pem(path, "token"sv, "QUIC TOKEN"sv, token);
}

std::expected<std::vector<uint8_t>, Error>
read_transport_params(const std::filesystem::path &path) {
  return read_pem(path, "transport parameters"sv,
                  "QUIC TRANSPORT PARAMETERS"sv);
}

std::expected<void, Error>
write_transport_params(const std::filesystem::path &path,
                       std::span<const uint8_t> data) {
  return write_pem(path, "transport parameters"sv,
                   "QUIC TRANSPORT PARAMETERS"sv, data);
}

std::string percent_decode(std::string_view s) {
  std::string result;

  result.resize_and_overwrite(s.size(), [s](auto p, auto len) {
    auto head = p;

    for (auto first = std::ranges::begin(s), last = std::ranges::end(s);
         first != last; ++first) {
      if (*first != '%') {
        *p++ = *first;
        continue;
      }

      if (first + 1 != last && first + 2 != last &&
          is_hex_digit(*(first + 1)) && is_hex_digit(*(first + 2))) {
        *p++ = static_cast<char>((hex_to_uint(*(first + 1)) << 4) +
                                 hex_to_uint(*(first + 2)));
        first += 2;
        continue;
      }

      *p++ = *first;
    }

    return p - head;
  });

  return result;
}

std::expected<std::vector<uint8_t>, Error>
read_file(const std::filesystem::path &path) {
  auto fd = open(path.c_str(), O_RDONLY);
  if (fd == -1) {
    return std::unexpected{Error::IO};
  }

  auto fd_d = defer([fd] { close(fd); });

  auto size = lseek(fd, 0, SEEK_END);
  if (size == static_cast<off_t>(-1)) {
    return std::unexpected{Error::IO};
  }

  if (!std::in_range<size_t>(size)) {
    return std::unexpected{Error::IO};
  }

  auto addr =
    mmap(nullptr, static_cast<size_t>(size), PROT_READ, MAP_SHARED, fd, 0);
  if (addr == MAP_FAILED) {
    return std::unexpected{Error::IO};
  }

  auto addr_d =
    defer([addr, size] { munmap(addr, static_cast<size_t>(size)); });

  auto p = static_cast<uint8_t *>(addr);

  return {{p, p + size}};
}

size_t clamp_buffer_size(ngtcp2_conn *conn, size_t buflen, size_t gso_burst) {
  return std::min(gso_burst == 0
                    ? ngtcp2_conn_get_send_quantum2(conn)
                    : ngtcp2_conn_get_path_max_tx_udp_payload_size2(conn) *
                        gso_burst,
                  buflen);
}

bool recv_pkt_time_threshold_exceeded(bool time_sensitive, ngtcp2_tstamp start,
                                      size_t pktcnt) {
  return time_sensitive && pktcnt &&
         util::timestamp() - start >= NGTCP2_MILLISECONDS;
}

std::expected<ECHServerConfig, Error>
read_ech_server_config(const std::filesystem::path &path) {
  auto pkey = read_hpke_private_key_pem(path);
  if (!pkey) {
    return std::unexpected{pkey.error()};
  }

  auto maybe_ech_config_list = read_pem(path, "ECH config"sv, "ECHCONFIG"sv);
  if (!maybe_ech_config_list) {
    return std::unexpected{maybe_ech_config_list.error()};
  }

  auto ech_config_list = std::span{*maybe_ech_config_list};
  if (ech_config_list.size() < 2) {
    return std::unexpected{Error::INVALID_ARGUMENT};
  }

  auto data = ech_config_list.subspan(2);

  if (auto len =
        static_cast<size_t>((ech_config_list[0] << 8) + ech_config_list[1]);
      len != data.size()) {
    return std::unexpected{Error::INVALID_ARGUMENT};
  }

  std::vector<std::vector<uint8_t>> ech_configs;

  for (; !data.empty();) {
    // version and length, each 2 bytes
    if (data.size() < 4) {
      return std::unexpected{Error::INVALID_ARGUMENT};
    }

    auto version = (data[0] << 8) + data[1];

    auto conflen = static_cast<size_t>(4 + (data[2] << 8) + data[3]);
    if (data.size() < conflen) {
      return std::unexpected{Error::INVALID_ARGUMENT};
    }

    if (version == 0xFE0D) {
      auto conf = data.first(conflen);
      ech_configs.emplace_back(std::ranges::begin(conf),
                               std::ranges::end(conf));
    } else {
      std::println(stderr, "Skipping the unsupported ECH version {:#x}",
                   version);
    }

    data = data.subspan(conflen);
  }

  return ECHServerConfig{
    .private_key = std::move(*pkey),
    .ech_config_list = std::move(ech_configs),
  };
}

std::span<uint64_t, 2> generate_siphash_key() {
  static auto key = [] {
    std::array<uint64_t, 2> key;

    if (!generate_secure_random(as_writable_uint8_span(std::span{key}))) {
      assert(0);
      abort();
    }

    return key;
  }();

  ++key[0];

  return key;
}

std::filesystem::path realpath(const std::filesystem::path &path) {
  std::error_code ec;

  auto abspath = std::filesystem::canonical(path, ec);
  if (ec) {
    std::println(stderr, "Could not get canonical path for {}: {}",
                 path.native(), ec.message());
    abort();
  }

  return abspath;
}

std::string format_app_error_code(std::optional<uint64_t> app_error_code) {
  return app_error_code
    .transform([](auto &&r) { return std::format("{:#x}", r); })
    .value_or("(no error)");
}

} // namespace util

std::ostream &operator<<(std::ostream &os, const ngtcp2_cid &cid) {
  return os << "0x" << util::format_hex(cid.data, as_signed(cid.datalen));
}

} // namespace ngtcp2
