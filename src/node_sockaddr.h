#ifndef SRC_NODE_SOCKADDR_H_
#define SRC_NODE_SOCKADDR_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include "base_object.h"
#include "env.h"
#include "memory_tracker.h"
#include "node.h"
#include "node_worker.h"
#include "uv.h"
#include "v8-fast-api-calls.h"
#include "v8.h"

#include <array>
#include <compare>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace node {

class Environment;

class SocketAddress : public MemoryRetainer {
 public:
  struct Hash {
    size_t operator()(const SocketAddress& addr) const;
  };

  // Compares what identifies a peer: family, port, address, and scope_id for
  // IPv6. operator== memcmps the whole sockaddr, so it also distinguishes
  // sin6_flowinfo, which is a QoS label a peer may vary between datagrams,
  // and sin_zero, which is padding. Pair this with Hash where two datagrams
  // from one peer have to reach one entry.
  struct Equal {
    bool operator()(const SocketAddress& a, const SocketAddress& b) const;
  };

  // Hashes and compares only the IP address, ignoring the port.
  // Useful for per-host connection counting where clients from
  // the same IP but different ports should be treated as one host.
  struct IpHash {
    size_t operator()(const SocketAddress& addr) const;
  };
  struct IpEqual {
    bool operator()(const SocketAddress& a, const SocketAddress& b) const;
  };

  inline bool operator==(const SocketAddress& other) const;
  inline bool operator!=(const SocketAddress& other) const;

  inline std::partial_ordering operator<=>(const SocketAddress& other) const;

  inline static bool is_numeric_host(const char* hostname);
  inline static bool is_numeric_host(const char* hostname, int family);

  // Returns true if converting {family, host, port} to *addr succeeded.
  static bool ToSockAddr(int32_t family,
                         const char* host,
                         uint32_t port,
                         sockaddr_storage* addr);

  // Returns true if converting {family, host, port} to *addr succeeded.
  static bool New(int32_t family,
                  const char* host,
                  uint32_t port,
                  SocketAddress* addr);

  static bool New(const char* host, uint32_t port, SocketAddress* addr);

  // Returns the port for an IPv4 or IPv6 address.
  inline static int GetPort(const sockaddr* addr);
  inline static int GetPort(const sockaddr_storage* addr);

  // Returns the numeric host as a string for an IPv4 or IPv6 address.
  inline static std::string GetAddress(const sockaddr* addr);
  inline static std::string GetAddress(const sockaddr_storage* addr);

  // Returns the struct length for an IPv4, IPv6 or UNIX domain.
  inline static size_t GetLength(const sockaddr* addr);
  inline static size_t GetLength(const sockaddr_storage* addr);

  SocketAddress() = default;

  inline explicit SocketAddress(const sockaddr* addr);
  inline SocketAddress(const SocketAddress& addr);
  inline SocketAddress& operator=(const sockaddr* other);
  inline SocketAddress& operator=(const SocketAddress& other);

  inline const sockaddr& operator*() const;
  inline const sockaddr* operator->() const;

  inline const sockaddr* data() const;
  inline const uint8_t* raw() const;
  inline sockaddr* storage();
  inline size_t length() const;

  inline int family() const;
  inline std::string address() const;
  inline int port() const;

  // Returns true if the given other SocketAddress is a match
  // for this one. The addresses are a match if:
  // 1. They are the same family and match identically
  // 2. They are different family but match semantically (
  //     for instance, an IPv4 address in IPv6 notation)
  bool is_match(const SocketAddress& other) const;

  // Compares this SocketAddress to the given other SocketAddress.
  std::partial_ordering compare(const SocketAddress& other) const;

  // Returns true if this SocketAddress is within the subnet
  // identified by the given network address and CIDR prefix.
  bool is_in_network(const SocketAddress& network, int prefix) const;

  // If the SocketAddress is an IPv6 address, returns the
  // current value of the IPv6 flow label, if set. Otherwise
  // returns 0.
  inline uint32_t flow_label() const;

  // If the SocketAddress is an IPv6 address, sets the
  // current value of the IPv6 flow label. If not an
  // IPv6 address, set_flow_label is a non-op. It
  // is important to note that the flow label,
  // while represented as an uint32_t, the flow
  // label is strictly limited to 20 bits, and
  // this will assert if any value larger than
  // 20-bits is specified.
  inline void set_flow_label(uint32_t label = 0);

  inline void Update(uint8_t* data, size_t len);
  inline void Update(const sockaddr* data, size_t len);

  static SocketAddress FromSockName(const uv_udp_t& handle);
  static SocketAddress FromSockName(const uv_tcp_t& handle);
  static SocketAddress FromPeerName(const uv_udp_t& handle);
  static SocketAddress FromPeerName(const uv_tcp_t& handle);

  inline v8::MaybeLocal<v8::Object> ToJS(
      Environment* env,
      v8::Local<v8::Object> obj = v8::Local<v8::Object>()) const;

  inline std::string ToString() const;

  SET_NO_MEMORY_INFO()
  SET_MEMORY_INFO_NAME(SocketAddress)
  SET_SELF_SIZE(SocketAddress)

  // Keyed on what identifies a peer (family, port, address and IPv6 scope
  // ID), which is exactly what Hash covers. Comparing every byte of the
  // sockaddr instead would let addresses that differ only in fields Hash
  // ignores (such as sin6_flowinfo) be distinct keys with the same hash.
  template <typename T>
  using Map = std::unordered_map<SocketAddress, T, Hash, Equal>;

  // Same as Map.
  template <typename T>
  using PeerMap = Map<T>;

  template <typename T>
  using IpMap = std::unordered_map<SocketAddress, T, IpHash, IpEqual>;

 private:
  sockaddr_storage address_;
};

class SocketAddressBase : public BaseObject {
 public:
  static bool HasInstance(Environment* env, v8::Local<v8::Value> value);
  static v8::Local<v8::FunctionTemplate> GetConstructorTemplate(
      Environment* env);
  static void Initialize(Environment* env, v8::Local<v8::Object> target);
  static BaseObjectPtr<SocketAddressBase> Create(
      Environment* env, std::shared_ptr<SocketAddress> address);

  static void New(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Detail(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void LegacyDetail(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetFlowLabel(const v8::FunctionCallbackInfo<v8::Value>& args);

  SocketAddressBase(Environment* env,
                    v8::Local<v8::Object> wrap,
                    std::shared_ptr<SocketAddress> address);

  inline const std::shared_ptr<SocketAddress>& address() const {
    return address_;
  }

  void MemoryInfo(MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(SocketAddressBase)
  SET_SELF_SIZE(SocketAddressBase)

  BaseObject::TransferMode GetTransferMode() const override {
    return TransferMode::kCloneable;
  }
  std::unique_ptr<worker::TransferData> CloneForMessaging() const override;

  class TransferData : public worker::TransferData {
   public:
    inline explicit TransferData(const SocketAddressBase* wrap)
        : address_(wrap->address_) {}

    inline explicit TransferData(std::shared_ptr<SocketAddress> address)
        : address_(std::move(address)) {}

    BaseObjectPtr<BaseObject> Deserialize(
        Environment* env,
        v8::Local<v8::Context> context,
        std::unique_ptr<worker::TransferData> self) override;

    void MemoryInfo(MemoryTracker* tracker) const override;
    SET_MEMORY_INFO_NAME(SocketAddressBase::TransferData)
    SET_SELF_SIZE(TransferData)

   private:
    std::shared_ptr<SocketAddress> address_;
  };

 private:
  std::shared_ptr<SocketAddress> address_;
};

template <typename T>
class SocketAddressLRU : public MemoryRetainer {
 public:
  using Type = typename T::Type;

  inline explicit SocketAddressLRU(size_t max_size);

  // If the item already exists, returns a reference to
  // the existing item, adjusting items position in the
  // LRU. If the item does not exist, emplaces the item
  // and returns the new item. The caller provides a
  // timestamp to avoid redundant uv_hrtime() calls.
  Type* Upsert(const SocketAddress& address, uint64_t now);

  // Returns a reference to the item if it exists, or
  // nullptr. The position in the LRU is not modified.
  Type* Peek(const SocketAddress& address) const;

  size_t size() const { return map_.size(); }
  size_t max_size() const { return max_size_; }

  void MemoryInfo(MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(SocketAddressLRU)
  SET_SELF_SIZE(SocketAddressLRU)

 private:
  using Pair = std::pair<SocketAddress, Type>;
  using Iterator = typename std::list<Pair>::iterator;

  void CheckExpired(uint64_t now);

  std::list<Pair> list_;
  SocketAddress::Map<Iterator> map_;
  size_t max_size_;
};

// A BlockList is used to evaluate whether a given
// SocketAddress should be accepted for inbound or
// outbound network activity.
//
// Rules match IP addresses only. Ports, flow labels and scope IDs are ignored.
// An IPv4 address and its IPv4-mapped IPv6 form (::ffff:a.b.c.d) are the same
// address to every kind of rule.
class SocketAddressBlockList : public MemoryRetainer {
 public:
  // An IP address as a 128-bit number, most significant half first. IPv4
  // addresses are held in their IPv4-mapped IPv6 form.
  struct Ip {
    uint64_t high;
    uint64_t low;

    static Ip From(const SocketAddress& address);
    // The bytes are in network order. There are 4 of them for AF_INET, and 16
    // for AF_INET6.
    static Ip FromBytes(const uint8_t* bytes, int family);
    std::array<uint8_t, 16> ToBytes() const;
    std::string ToString(int family) const;

    // The addresses that come directly after and before this one. The last
    // address has no next one, and the first has no previous one.
    Ip Next() const { return {high + (low == ~uint64_t{0}), low + 1}; }
    Ip Previous() const { return {high - (low == 0), low - 1}; }

    // The distance from another address, which must not come after this one.
    Ip Minus(const Ip& other) const {
      return {high - other.high - (low < other.low), low - other.low};
    }

    auto operator<=>(const Ip&) const = default;

    struct Hash {
      size_t operator()(const Ip& ip) const;
    };

    // The same order as operator<, without branches. The outcomes are hard to
    // predict in a search.
    struct Less {
      bool operator()(const Ip& a, const Ip& b) const {
        return (a.high < b.high) | ((a.high == b.high) & (a.low < b.low));
      }
    };
  };

  // Both ends are included.
  struct IpRange {
    Ip first;
    Ip last;

    // The addresses that have the same leading bits as the given one. The
    // number of bits is that of an IPv6 prefix.
    static IpRange FromPrefix(const Ip& ip, int bits);

    bool Contains(const IpRange& other) const {
      return first <= other.first && other.last <= last;
    }

    // Orders ranges by their first address, and then by their last.
    auto operator<=>(const IpRange&) const = default;
  };

  // The rules as they were added, for listing and removal. The family is the
  // one that the rule is listed with.
  struct AddressRule {
    Ip ip;
    int family;

    std::string ToString() const;
  };

  struct RangeRule {
    IpRange range;
    int family;

    IpRange ToRange() const { return range; }
    std::string ToString() const;
  };

  struct SubnetRule {
    Ip network;
    int prefix;
    int family;

    IpRange ToRange() const;
    std::string ToString() const;
  };

  using Rule = std::variant<AddressRule, RangeRule, SubnetRule>;

  static AddressRule MakeAddressRule(const SocketAddress& address);
  // Returns nothing if start comes after end.
  static std::optional<RangeRule> MakeRangeRule(const SocketAddress& start,
                                                const SocketAddress& end);
  static SubnetRule MakeSubnetRule(const SocketAddress& network, int prefix);

  SocketAddressBlockList() = default;
  ~SocketAddressBlockList() = default;

  // Adds all of the rules under a single lock.
  void AddRules(const std::vector<Rule>& rules);

  // Removes those of the rules that are in the list, under a single lock, and
  // returns how many there were.
  size_t RemoveRules(const std::vector<Rule>& rules);

  void AddSocketAddress(const SocketAddress& address);

  void AddSocketAddresses(const SocketAddress* addresses, size_t count);

  void RemoveSocketAddress(const SocketAddress& address);

  // Returns false, without adding a rule, if start comes after end.
  bool AddSocketAddressRange(const SocketAddress& start,
                             const SocketAddress& end);

  void RemoveSocketAddressRange(const SocketAddress& start,
                                const SocketAddress& end);

  void AddSocketAddressMask(const SocketAddress& network, int prefix);

  void RemoveSocketAddressMask(const SocketAddress& network, int prefix);

  bool Apply(const SocketAddress& address);

  // Replaces all of the rules with a copy of those of another list. Every
  // Apply() uses either the old rules or the new ones.
  void ReplaceRules(const SocketAddressBlockList& other);

  void Clear();

  size_t size() const;

  v8::MaybeLocal<v8::Array> ListRules(Environment* env);

  // Lists the rules that block an address, in the order of ListRules().
  std::vector<std::string> Match(const SocketAddress& address) const;

  // Returns about how many bytes the rules take up. It takes the same time for
  // any number of rules, so it can be called after each change.
  size_t EstimateMemory() const;

  // Encodes the rules as CBOR (RFC 8949). See the definition for the format.
  std::vector<uint8_t> Export() const;

  // Adds the rules in data that was returned by Export(). Returns false, and
  // adds none of them, if the data is not valid.
  bool Import(const uint8_t* data, size_t size);

  void MemoryInfo(node::MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(SocketAddressBlockList)
  SET_SELF_SIZE(SocketAddressBlockList)

 private:
  // A set of addresses, stored as the fewest possible ranges, which do not
  // overlap or touch. That leaves at most one range that can hold a given
  // address, so that a lookup is a single O(log n) search.
  class IpRangeSet {
   public:
    // Adds a range, combining it with the ranges that it overlaps or touches.
    void Add(IpRange range);

    bool Contains(const Ip& ip) const;

    // Returns the stored range that holds an address.
    std::optional<IpRange> Find(const Ip& ip) const;

    // Removes a range, all of which must be in the set. Returns the stored
    // range that held it.
    IpRange Remove(const IpRange& range);

    size_t size() const { return ranges_.size(); }

   private:
    // From the first address of each range to its last address.
    std::map<Ip, Ip, Ip::Less> ranges_;
  };

  // The rules of one type, by the addresses that they cover. Two rules of the
  // same type that cover the same addresses are the same rule.
  template <typename T>
  struct Entry {
    T rule;
    // Rules with a higher number were added later.
    uint64_t order;
  };
  template <typename T>
  using RuleMap = std::map<IpRange, Entry<T>>;

  // A range with the number of bits in the distance between its ends. Ordering
  // ranges by that first makes it possible to find the ones that hold an
  // address: one with n bits has to start less than 2^n addresses before it.
  struct SizedRange {
    int size_bits;
    IpRange range;

    static SizedRange From(const IpRange& range);

    auto operator<=>(const SizedRange&) const = default;
  };

  // The order of rules_.addresses is different in each process, so it must not
  // be visible to users. The caller must hold a lock.
  std::vector<AddressRule> SortedAddresses() const;
  template <typename T>
  static std::vector<T> OldestFirst(const RuleMap<T>& rules);

  // The caller must hold the write lock for these.
  void AddRule(const AddressRule& rule);
  void AddRule(const RangeRule& rule);
  void AddRule(const SubnetRule& rule);
  template <typename T>
  void AddRule(RuleMap<T>* rules, const T& rule);
  // These return false if the list does not have the rule.
  bool RemoveRule(const AddressRule& rule);
  bool RemoveRule(const RangeRule& rule);
  bool RemoveRule(const SubnetRule& rule);
  template <typename T>
  bool RemoveRule(RuleMap<T>* rules, const T& rule);

  // Calls fn with each range and subnet rule that covers an address. The
  // caller must hold a lock, and knows a range that all of those rules are in.
  template <typename Fn>
  void ForEachRuleAt(const Ip& ip, const IpRange& within, Fn&& fn) const;

  struct Rules {
    // Exact address rules, with the family that each is listed with. These are
    // not in blocked_ranges because a hash lookup is faster.
    std::unordered_map<Ip, int, Ip::Hash> addresses;

    RuleMap<RangeRule> ranges;
    // The keys of ranges, for ForEachRuleAt().
    std::set<SizedRange> ranges_by_size;
    RuleMap<SubnetRule> subnets;
    uint64_t next_order = 0;

    // Every address that is covered by ranges or subnets.
    IpRangeSet blocked_ranges;
  };
  Rules rules_;

  // Exchanges the rules under the lock. This is fast, and it leaves the old
  // rules to be freed after the lock is released.
  void SwapRules(Rules* rules);

  // RwLock allows concurrent Apply() calls (shared/read lock) while
  // mutations (Add*/Remove*/Clear) take an exclusive/write lock.
  mutable RwLock mutex_;
};

class SocketAddressBlockListWrap : public BaseObject {
 public:
  enum RuleType : uint32_t { kAddressRule, kRangeRule, kSubnetRule };

  static bool HasInstance(Environment* env, v8::Local<v8::Value> value);
  static v8::Local<v8::FunctionTemplate> GetConstructorTemplate(
      Environment* env);
  static void Initialize(v8::Local<v8::Object> target,
                         v8::Local<v8::Value> unused,
                         v8::Local<v8::Context> context,
                         void* priv);

  static BaseObjectPtr<SocketAddressBlockListWrap> New(Environment* env);
  static BaseObjectPtr<SocketAddressBlockListWrap> New(
      Environment* env, std::shared_ptr<SocketAddressBlockList> blocklist);

  static void New(const v8::FunctionCallbackInfo<v8::Value>& args);
  // These add or remove an array of rules, or none of them if any is not valid.
  // Each rule takes up four elements of the array:
  //   1. The RuleType.
  //   2. The family of the addresses that are strings, or AF_UNSPEC to detect
  //      it for each.
  //   3. The address, network, or start of the range.
  //   4. The end of the range, the prefix as an int32, or undefined for an
  //      address.
  // An address is a string or a SocketAddress. Strings are much faster to add
  // than to first create a SocketAddress for each.
  //
  // If the rule at index i is the first that is not valid, -1 - i is returned.
  // Otherwise, the number of rules that were added or removed is returned.
  static void AddRules(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void RemoveRules(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Check(const v8::FunctionCallbackInfo<v8::Value>& args);
  static bool FastCheck(v8::Local<v8::Object> receiver,
                        v8::Local<v8::Object> addr_obj);
  static void CheckString(const v8::FunctionCallbackInfo<v8::Value>& args);
  static bool FastCheckString(
      v8::Local<v8::Object> receiver,
      const v8::FastOneByteString& address,
      int32_t family,
      // NOLINTNEXTLINE(runtime/references) This is V8 api.
      v8::FastApiCallbackOptions& options);
  // Takes the same arguments as CheckString(), but the address can also be a
  // SocketAddress.
  static void Match(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetRules(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void GetSize(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void ReplaceRules(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Clear(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Export(const v8::FunctionCallbackInfo<v8::Value>& args);
  static void Import(const v8::FunctionCallbackInfo<v8::Value>& args);

  SocketAddressBlockListWrap(Environment* env,
                             v8::Local<v8::Object> wrap,
                             std::shared_ptr<SocketAddressBlockList> blocklist =
                                 std::make_shared<SocketAddressBlockList>());
  ~SocketAddressBlockListWrap() override;

  inline const std::shared_ptr<SocketAddressBlockList>& blocklist() const {
    return blocklist_;
  }

  void MemoryInfo(node::MemoryTracker* tracker) const override;
  SET_MEMORY_INFO_NAME(SocketAddressBlockListWrap)
  SET_SELF_SIZE(SocketAddressBlockListWrap)

  BaseObject::TransferMode GetTransferMode() const override {
    return TransferMode::kCloneable;
  }
  std::unique_ptr<worker::TransferData> CloneForMessaging() const override;

  class TransferData : public worker::TransferData {
   public:
    inline explicit TransferData(const SocketAddressBlockListWrap* wrap)
        : blocklist_(wrap->blocklist_) {}

    inline explicit TransferData(
        std::shared_ptr<SocketAddressBlockList> blocklist)
        : blocklist_(std::move(blocklist)) {}

    BaseObjectPtr<BaseObject> Deserialize(
        Environment* env,
        v8::Local<v8::Context> context,
        std::unique_ptr<worker::TransferData> self) override;

    void MemoryInfo(MemoryTracker* tracker) const override;
    SET_MEMORY_INFO_NAME(SocketAddressBlockListWrap::TransferData)
    SET_SELF_SIZE(TransferData)

   private:
    std::shared_ptr<SocketAddressBlockList> blocklist_;
  };

 private:
  // Reads the argument of AddRules() and RemoveRules(). Returns false if the
  // caller has to return, because there is an exception or because the return
  // value was set for a rule that is not valid.
  static bool ReadRules(const v8::FunctionCallbackInfo<v8::Value>& args,
                        std::vector<SocketAddressBlockList::Rule>* rules);

  // Tells V8 how much memory the rules take up, so that it knows that
  // collecting this object can free that much. Must be called after each
  // change. Each of the objects that share a list reports all of it, because
  // any of them can be the one that keeps it alive. They do not learn about the
  // changes that are made through another one until they make one of their own.
  void UpdateExternalMemory();

  std::shared_ptr<SocketAddressBlockList> blocklist_;
  size_t external_memory_ = 0;
  static v8::CFunction fast_check_;
  static v8::CFunction fast_check_string_;
};

}  // namespace node

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#endif  // SRC_NODE_SOCKADDR_H_
