#include "crypto/crypto_cipher.h"
#include "base_object-inl.h"
#include "crypto/crypto_util.h"
#include "env-inl.h"
#include "memory_tracker-inl.h"
#include "node_buffer.h"
#include "node_debug.h"
#include "node_internals.h"
#include "node_process-inl.h"
#include "v8.h"

#if !defined(OPENSSL_IS_BORINGSSL)
#include <openssl/core_names.h>
#include <openssl/params.h>
#include <openssl/provider.h>
#elif defined(OPENSSL_IS_BORINGSSL)
#else
#error "Unsupported crypto backend"
#endif

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace node {

using ncrypto::Cipher;
using ncrypto::CipherCtxPointer;
using ncrypto::ClearErrorOnReturn;
using ncrypto::Digest;
using ncrypto::EVPKeyCtxPointer;
using ncrypto::EVPKeyPointer;
using ncrypto::MarkPopErrorOnReturn;
using ncrypto::SSLCtxPointer;
using ncrypto::SSLPointer;
using v8::Array;
using v8::ArrayBuffer;
using v8::BackingStore;
using v8::BackingStoreInitializationMode;
using v8::CFunction;
using v8::ConstructorBehavior;
using v8::Context;
using v8::DictionaryTemplate;
using v8::FastApiCallbackOptions;
using v8::FunctionCallback;
using v8::FunctionCallbackInfo;
using v8::FunctionTemplate;
using v8::HandleScope;
using v8::Int32;
using v8::Isolate;
using v8::Local;
using v8::LocalVector;
using v8::MaybeLocal;
using v8::NewStringType;
using v8::Object;
using v8::SideEffectType;
using v8::Signature;
using v8::String;
using v8::Uint32;
using v8::Undefined;
using v8::Value;

namespace crypto {

static_assert(Environment::kCipherScratchSize == 64 + EVP_MAX_BLOCK_LENGTH);
static_assert(ncrypto::Cipher::MAX_AUTH_TAG_LENGTH <=
              Environment::kCipherScratchSize);

struct CachedCipherEntry {
  const EVP_CIPHER* cipher = nullptr;
#if !defined(OPENSSL_IS_BORINGSSL)
  ncrypto::DeleteFnPtr<EVP_CIPHER, EVP_CIPHER_free> owned_cipher;
  ncrypto::CipherCtxPointer unkeyed_template;
#elif defined(OPENSSL_IS_BORINGSSL)
#else
#error "Unsupported crypto backend"
#endif
  uint16_t mode_flags = 0;
  int block_size = 0;
  int default_key_len = 0;
  int default_iv_len = 0;
  int mode = 0;
  bool is_supported_auth_mode = false;
  bool is_builtin_provider = false;
  bool exact_block_sizing_safe = false;
};

struct CipherMetaCache {
  std::vector<CachedCipherEntry> entries;
  std::unordered_map<std::string,
                     int32_t,
                     ncrypto::CaseInsensitiveNameHash,
                     ncrypto::CaseInsensitiveNameEqual>
      aliases;
  std::vector<std::string> js_aliases;

  void Clear() {
    entries.clear();
    aliases.clear();
    js_aliases.clear();
  }
};

void FreeCipherMetaCache(CipherMetaCache* cache) {
  delete cache;
}

namespace {

inline bool RangesOverlap(const void* a,
                          size_t a_len,
                          const void* b,
                          size_t b_len) {
  if (a_len == 0 || b_len == 0) return false;
  const uintptr_t a_start = reinterpret_cast<uintptr_t>(a);
  const uintptr_t b_start = reinterpret_cast<uintptr_t>(b);
  return a_start < b_start ? (b_start - a_start < a_len)
                           : (a_start - b_start < b_len);
}

std::unique_ptr<BackingStore> AllocateCipherOutput(Environment* env,
                                                   size_t byte_length) {
  return ArrayBuffer::NewBackingStore(
      env->isolate(),
      byte_length,
      BackingStoreInitializationMode::kUninitialized);
}

void SetFastProtoMethod(Isolate* isolate,
                        Local<FunctionTemplate> that,
                        const std::string_view name,
                        FunctionCallback slow_callback,
                        const CFunction* c_function) {
  Local<FunctionTemplate> t = NewFunctionTemplate(
      isolate,
      slow_callback,
      Signature::New(isolate, that),
      ConstructorBehavior::kThrow,
      SideEffectType::kHasSideEffect,
      c_function);
  Local<String> name_string =
      String::NewFromUtf8(
          isolate, name.data(), NewStringType::kInternalized, name.size())
          .ToLocalChecked();
  that->PrototypeTemplate()->Set(name_string, t);
  t->SetClassName(name_string);
}

#if !defined(OPENSSL_IS_BORINGSSL)
bool IsSupportedFetchedCipher(const EVP_CIPHER* cipher) {
  if (cipher == nullptr || EVP_CIPHER_is_a(cipher, "NULL")) {
    return false;
  }
  constexpr auto kUnsupportedCipherFlags =
      EVP_CIPH_FLAG_CIPHER_WITH_MAC | EVP_CIPH_FLAG_TLS1_1_MULTIBLOCK;
  if ((EVP_CIPHER_get_flags(cipher) & kUnsupportedCipherFlags) != 0) {
    return false;
  }
#ifdef OSSL_CIPHER_PARAM_ENCRYPT_THEN_MAC
  int encrypt_then_mac = 0;
  OSSL_PARAM params[] = {
      OSSL_PARAM_construct_int(OSSL_CIPHER_PARAM_ENCRYPT_THEN_MAC,
                               &encrypt_then_mac),
      OSSL_PARAM_construct_end(),
  };
  if (EVP_CIPHER_get_params(const_cast<EVP_CIPHER*>(cipher), params) == 1 &&
      encrypt_then_mac != 0) {
    return false;
  }
#endif
  return true;
}

bool IsTemplateWhitelistedMode(int mode, uint16_t mode_flags) {
  if ((mode_flags & (CipherBase::kModeGcmSiv | CipherBase::kModeSiv |
                     CipherBase::kModeOcb | CipherBase::kModeXts)) != 0) {
    return false;
  }
  switch (mode) {
    case EVP_CIPH_GCM_MODE:
    case EVP_CIPH_CBC_MODE:
    case EVP_CIPH_CTR_MODE:
    case EVP_CIPH_ECB_MODE:
    case EVP_CIPH_CFB_MODE:
    case EVP_CIPH_OFB_MODE:
    case EVP_CIPH_CCM_MODE:
    case EVP_CIPH_WRAP_MODE:
    case EVP_CIPH_STREAM_CIPHER:
      return true;
    default:
      return false;
  }
}
#elif defined(OPENSSL_IS_BORINGSSL)
#else
#error "Unsupported crypto backend"
#endif

void PopulateCipherEntryMetadata(CachedCipherEntry* entry,
                                 const EVP_CIPHER* evp_cipher,
                                 bool create_template = true) {
  entry->cipher = evp_cipher;
  const Cipher cipher(evp_cipher);
  const int mode = cipher.getMode();
  entry->mode = mode;

  uint16_t mode_flags = CipherBase::kModeNone;
  switch (mode) {
    case EVP_CIPH_GCM_MODE:
      mode_flags |= CipherBase::kModeAuthenticated | CipherBase::kModeGcm;
      break;
    case EVP_CIPH_CCM_MODE:
      mode_flags |= CipherBase::kModeAuthenticated | CipherBase::kModeCcm;
      break;
    case EVP_CIPH_OCB_MODE:
      mode_flags |= CipherBase::kModeAuthenticated | CipherBase::kModeOcb;
      break;
#if !defined(OPENSSL_IS_BORINGSSL)
    case EVP_CIPH_SIV_MODE:
      mode_flags |= CipherBase::kModeAuthenticated | CipherBase::kModeSiv;
      break;
#elif defined(OPENSSL_IS_BORINGSSL)
#else
#error "Unsupported crypto backend"
#endif
#ifdef EVP_CIPH_GCM_SIV_MODE
    case EVP_CIPH_GCM_SIV_MODE:
      mode_flags |= CipherBase::kModeAuthenticated | CipherBase::kModeGcmSiv;
      break;
#endif
    case EVP_CIPH_XTS_MODE:
      mode_flags |= CipherBase::kModeXts;
      break;
    case EVP_CIPH_WRAP_MODE:
      mode_flags |= CipherBase::kModeWrap;
      break;
    case EVP_CIPH_STREAM_CIPHER:
      if (cipher.getNid() == NID_chacha20_poly1305) {
        mode_flags |=
            CipherBase::kModeAuthenticated | CipherBase::kModeChaCha20Poly1305;
      }
      break;
    default:
      break;
  }
  if (cipher.isCtsMode()) {
    mode_flags |= CipherBase::kModeCts;
  }

  entry->mode_flags = mode_flags;
  entry->block_size = cipher.getBlockSize();
  entry->default_key_len = cipher.getKeyLength();
  entry->default_iv_len = cipher.getIvLength();
  entry->is_supported_auth_mode =
      (mode_flags & CipherBase::kModeAuthenticated) != 0;

#if !defined(OPENSSL_IS_BORINGSSL)
  const OSSL_PROVIDER* prov = EVP_CIPHER_get0_provider(evp_cipher);
  const char* prov_name =
      prov != nullptr ? OSSL_PROVIDER_get0_name(prov) : nullptr;
  entry->is_builtin_provider =
      prov_name != nullptr &&
      (strcmp(prov_name, "default") == 0 || strcmp(prov_name, "fips") == 0);
  entry->exact_block_sizing_safe =
      entry->block_size > 1 && entry->is_builtin_provider &&
      ((mode == EVP_CIPH_CBC_MODE &&
        (mode_flags & CipherBase::kModeCts) == 0) ||
       mode == EVP_CIPH_ECB_MODE);

  if (create_template && entry->is_builtin_provider &&
      IsTemplateWhitelistedMode(mode, mode_flags)) {
    EVP_CIPHER_CTX* raw_tmpl = EVP_CIPHER_CTX_new();
    if (raw_tmpl != nullptr) {
      MarkPopErrorOnReturn mark;
      if ((mode_flags & CipherBase::kModeWrap) != 0) {
        EVP_CIPHER_CTX_set_flags(raw_tmpl, EVP_CIPHER_CTX_FLAG_WRAP_ALLOW);
      }
      // Prime cached key_len and iv_len once on the unkeyed template so
      // EVP_CIPHER_CTX_dup() copies them and avoids both get_ctx_params
      // provider round-trips on every init.
      if (EVP_CipherInit_ex2(
              raw_tmpl, evp_cipher, nullptr, nullptr, 1, nullptr) == 1 &&
          EVP_CIPHER_CTX_get_key_length(raw_tmpl) > 0 &&
          EVP_CIPHER_CTX_get_iv_length(raw_tmpl) >= 0) {
        entry->unkeyed_template.reset(raw_tmpl);
      } else {
        EVP_CIPHER_CTX_free(raw_tmpl);
      }
    }
  }
#elif defined(OPENSSL_IS_BORINGSSL)
  entry->is_builtin_provider = true;
  entry->exact_block_sizing_safe =
      entry->block_size > 1 &&
      ((mode == EVP_CIPH_CBC_MODE &&
        (mode_flags & CipherBase::kModeCts) == 0) ||
       mode == EVP_CIPH_ECB_MODE);
#else
#error "Unsupported crypto backend"
#endif
}

bool SynchronizeCipherCache(Environment* env,
                            Local<Object> js_cache = Local<Object>()) {
  const uint64_t generation = ncrypto::getFipsStateGeneration();
  if (!env->cipher_meta_cache) {
    env->cipher_meta_cache.reset(new CipherMetaCache());
    env->cipher_cache_generation = generation;
    return false;
  }
  if (env->cipher_cache_generation == generation) return false;

  CipherMetaCache* cache = env->cipher_meta_cache.get();
  if (!js_cache.IsEmpty() && !cache->js_aliases.empty()) {
    Isolate* isolate = env->isolate();
    Local<Context> context = isolate->GetCurrentContext();
    Local<Value> minus_one = Int32::New(isolate, -1);
    for (const std::string& alias : cache->js_aliases) {
      Local<String> key;
      if (!String::NewFromUtf8(isolate,
                               alias.data(),
                               NewStringType::kNormal,
                               static_cast<int>(alias.size()))
               .ToLocal(&key) ||
          js_cache->Set(context, key, minus_one).IsNothing()) {
        break;
      }
    }
  }
  cache->Clear();
  env->cipher_cache_generation = generation;
  return true;
}

constexpr size_t kMaxJsCipherCacheEntries = 512;

const CachedCipherEntry* ResolveCipherEntry(
    Environment* env,
    Local<Value> cipher_name_val,
    int32_t cipher_id,
    Local<Object> js_cache,
    CachedCipherEntry* uncached_out) {
  const bool reset = SynchronizeCipherCache(env, js_cache);
  if (env->isolate()->HasPendingException()) return nullptr;

  CipherMetaCache* cache = env->cipher_meta_cache.get();
  if (!reset && cipher_id >= 0 &&
      static_cast<size_t>(cipher_id) < cache->entries.size()) {
    return &cache->entries[static_cast<size_t>(cipher_id)];
  }

  Isolate* isolate = env->isolate();
  const Utf8Value cipher_name(isolate, cipher_name_val);
  const std::string_view name_view(*cipher_name, cipher_name.length());
  const bool has_embedded_nul = name_view.find('\0') != std::string_view::npos;

  if (!has_embedded_nul) {
    auto it = cache->aliases.find(name_view);
    if (it != cache->aliases.end()) {
      const int32_t id = it->second;
      if (!js_cache.IsEmpty() &&
          cache->js_aliases.size() < kMaxJsCipherCacheEntries) {
        cache->js_aliases.emplace_back(name_view);
        if (js_cache
                ->Set(isolate->GetCurrentContext(),
                      cipher_name_val,
                      Int32::New(isolate, id))
                .IsNothing()) {
          return nullptr;
        }
      }
      return &cache->entries[static_cast<size_t>(id)];
    }
  }

  const uint64_t generation = env->cipher_cache_generation;
  const EVP_CIPHER* resolved = nullptr;
#if !defined(OPENSSL_IS_BORINGSSL)
  ncrypto::DeleteFnPtr<EVP_CIPHER, EVP_CIPHER_free> owned;
  ncrypto::CipherCache* ncrypto_cache = env->provider_cipher_cache.get();
  if (ncrypto_cache != nullptr) {
    resolved = ncrypto_cache->lookup(*cipher_name, generation);
  }
  if (resolved == nullptr) {
    const Cipher cipher = Cipher::FromName(*cipher_name, ncrypto_cache);
    if (!cipher) return nullptr;
    resolved = cipher;
    if (EVP_CIPHER_get0_provider(resolved) == nullptr) {
      const int nid = cipher.getNid();
      const char* fetch_name =
          nid == NID_undef ? EVP_CIPHER_get0_name(resolved) : OBJ_nid2sn(nid);
      if (fetch_name != nullptr) {
        MarkPopErrorOnReturn mark_pop_error_on_return;
        ncrypto::DeleteFnPtr<EVP_CIPHER, EVP_CIPHER_free> fetched(
            EVP_CIPHER_fetch(nullptr, fetch_name, nullptr));
        if (fetched != nullptr && IsSupportedFetchedCipher(fetched.get())) {
          if (!has_embedded_nul && ncrypto_cache != nullptr &&
              generation == ncrypto::getFipsStateGeneration()) {
            if (const EVP_CIPHER* cached = ncrypto_cache->insert(
                    *cipher_name, std::move(fetched), generation)) {
              resolved = cached;
            }
          } else {
            resolved = fetched.get();
            owned = std::move(fetched);
          }
        }
      }
    }
  }
#elif defined(OPENSSL_IS_BORINGSSL)
  const Cipher cipher =
      Cipher::FromName(*cipher_name, env->provider_cipher_cache.get());
  if (!cipher) return nullptr;
  resolved = cipher;
#else
#error "Unsupported crypto backend"
#endif

  if (resolved == nullptr) return nullptr;

  if (has_embedded_nul || generation != ncrypto::getFipsStateGeneration()) {
#if !defined(OPENSSL_IS_BORINGSSL)
    uncached_out->owned_cipher = std::move(owned);
#elif defined(OPENSSL_IS_BORINGSSL)
#else
#error "Unsupported crypto backend"
#endif
    PopulateCipherEntryMetadata(
        uncached_out, resolved, /*create_template=*/false);
    return uncached_out;
  }

  // Deduplicate entries by underlying EVP_CIPHER* so cipher aliases (e.g.
  // aes-128-gcm vs id-aes128-gcm vs OID) share a single unkeyed template.
  int32_t entry_id = -1;
  for (size_t i = 0; i < cache->entries.size(); i++) {
    if (cache->entries[i].cipher == resolved) {
      entry_id = static_cast<int32_t>(i);
      break;
    }
  }

  if (entry_id < 0) {
    CachedCipherEntry entry;
#if !defined(OPENSSL_IS_BORINGSSL)
    entry.owned_cipher = std::move(owned);
#elif defined(OPENSSL_IS_BORINGSSL)
#else
#error "Unsupported crypto backend"
#endif
    PopulateCipherEntryMetadata(&entry, resolved);
    entry_id = static_cast<int32_t>(cache->entries.size());
    cache->entries.push_back(std::move(entry));
  }

  cache->aliases.emplace(std::string(name_view), entry_id);
  if (!js_cache.IsEmpty() &&
      cache->js_aliases.size() < kMaxJsCipherCacheEntries) {
    cache->js_aliases.emplace_back(name_view);
    if (js_cache
            ->Set(isolate->GetCurrentContext(),
                  cipher_name_val,
                  Int32::New(isolate, entry_id))
            .IsNothing()) {
      return nullptr;
    }
  }
  return &cache->entries[static_cast<size_t>(entry_id)];
}

// Collects and returns information on the given cipher
void GetCipherInfo(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);

  auto tmpl = env->cipherinfo_detail_template();
  if (tmpl.IsEmpty()) {
    static constexpr std::string_view names[] = {
        "mode",
        "name",
        "nid",
        "keyLength",
        "blockSize",
        "ivLength",
    };
    tmpl = DictionaryTemplate::New(env->isolate(), names);
    env->set_cipherinfo_detail_template(tmpl);
  }
  MaybeLocal<Value> values[] = {
      Undefined(env->isolate()),  // mode
      Undefined(env->isolate()),  // name
      Undefined(env->isolate()),  // nid
      Undefined(env->isolate()),  // keyLength
      Undefined(env->isolate()),  // blockSize
      Undefined(env->isolate()),  // ivLength
  };

  CHECK(args[0]->IsString() || args[0]->IsInt32());

  const auto cipher = ([&] {
    if (args[0]->IsString()) {
      Utf8Value name(env->isolate(), args[0]);
      return Cipher::FromName(*name, env->provider_cipher_cache.get());
    } else {
      int nid = args[0].As<Int32>()->Value();
      return Cipher::FromNid(nid, env->provider_cipher_cache.get());
    }
  })();

  if (!cipher) return;

  size_t iv_length = cipher.getIvLength();
  size_t key_length = cipher.getKeyLength();

  const bool has_key_opt = args[1]->IsUint32();
  const bool has_iv_opt = args[2]->IsUint32();

  // If the testKeyLen and testIvLen arguments are specified,
  // then we will make an attempt to see if they are usable for
  // the cipher in question, returning undefined if they are not.
  // If they are, the info object will be returned with the values
  // given.
  if (has_key_opt || has_iv_opt) {
    const size_t check_key_len =
        has_key_opt ? args[1].As<Uint32>()->Value() : key_length;
#if !defined(OPENSSL_IS_BORINGSSL)
    const bool is_unloaded_legacy = EVP_CIPHER_get0_provider(cipher) == nullptr;
#elif defined(OPENSSL_IS_BORINGSSL)
    const bool is_unloaded_legacy = false;
#else
#error "Unsupported crypto backend"
#endif
    const bool need_ctx =
        is_unloaded_legacy ||
        ncrypto::isFipsEnabled() ||
        (has_key_opt && check_key_len != key_length) ||
        (has_iv_opt && cipher.isOcbMode());

    CipherCtxPointer ctx;
    if (need_ctx) {
      MarkPopErrorOnReturn mark_pop_error_on_return;
      ctx.reset(EVP_CIPHER_CTX_new());
      if (!ctx) {
        return THROW_ERR_CRYPTO_OPERATION_FAILED(
            env, "Failed to allocate cipher context");
      }

      if (!ctx.init(cipher, true)) {
        return;
      }

      if (has_key_opt) {
        if (!ctx.setKeyLength(check_key_len)) {
          return;
        }
        key_length = check_key_len;
      }

      if (has_iv_opt) {
        size_t check_len = args[2].As<Uint32>()->Value();
        if (cipher.isCcmMode()) {
          if (check_len < 7 || check_len > 13) return;
        } else if (cipher.isGcmMode()) {
          // Nothing to do.
        } else if (cipher.isOcbMode()) {
          if (!ctx.setIvLength(check_len)) return;
        } else {
          if (check_len != iv_length) return;
        }
        iv_length = check_len;
      }
    } else if (has_iv_opt) {
      size_t check_len = args[2].As<Uint32>()->Value();
      if (cipher.isCcmMode()) {
        if (check_len < 7 || check_len > 13) return;
      } else if (cipher.isGcmMode()) {
        // Nothing to do.
      } else {
        if (check_len != iv_length) return;
      }
      iv_length = check_len;
    }
  }

  // Lowercase the name in place before we create the JS string from it.
  std::string name_str(cipher.getName());
  name_str = ToLower(name_str);

  const std::string_view mode_label = cipher.getModeLabel();
  values[0] = OneByteString(env->isolate(), mode_label);
  values[1] = OneByteString(env->isolate(), name_str);
  const int nid = cipher.getNid();
  if (nid != NID_undef) {
    values[2] = Uint32::NewFromUnsigned(env->isolate(), nid);
  }
  values[3] = Uint32::NewFromUnsigned(env->isolate(), key_length);

  // Stream ciphers do not have a meaningful block size
  if (!cipher.isStreamMode()) {
    values[4] = Uint32::NewFromUnsigned(env->isolate(), cipher.getBlockSize());
  }

  // Ciphers that do not use an IV shouldn't report a length
  if (iv_length != 0) {
    values[5] = Uint32::NewFromUnsigned(env->isolate(), iv_length);
  }

  Local<Object> info;
  if (NewDictionaryInstanceNullProto(env->context(), tmpl, values)
          .ToLocal(&info)) {
    args.GetReturnValue().Set(info);
  }
}
}  // namespace

void CipherBase::GetSSLCiphers(const FunctionCallbackInfo<Value>& args) {
  ClearErrorOnReturn clear_error_on_return;
  Environment* env = Environment::GetCurrent(args);

  auto ctx = SSLCtxPointer::New();
  if (!ctx) {
    return ThrowCryptoError(
        env, clear_error_on_return.peekError(), "SSL_CTX_new");
  }

  auto ssl = SSLPointer::New(ctx);
  if (!ssl) {
    return ThrowCryptoError(env, clear_error_on_return.peekError(), "SSL_new");
  }

  LocalVector<Value> arr(env->isolate());
  ssl.getCiphers([&](const std::string_view name) {
    arr.push_back(OneByteString(env->isolate(), name.data(), name.length()));
  });

  args.GetReturnValue().Set(Array::New(env->isolate(), arr.data(), arr.size()));
}

void CipherBase::GetSSLGroups(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
#ifdef SSL_CTRL_GET0_IMPLEMENTED_GROUPS
  ClearErrorOnReturn clear_error_on_return;

  auto ctx = SSLCtxPointer::New();
  if (!ctx) {
    return ThrowCryptoError(
        env, clear_error_on_return.peekError(), "SSL_CTX_new");
  }

  STACK_OF(OPENSSL_CSTRING)* names = sk_OPENSSL_CSTRING_new_null();
  if (names == nullptr) return THROW_ERR_MEMORY_ALLOCATION_FAILED(env);
  auto free_names = OnScopeLeave([&] { sk_OPENSSL_CSTRING_free(names); });

  if (!SSL_CTX_get0_implemented_groups(ctx.get(), 0, names)) {
    return ThrowCryptoError(env,
                            clear_error_on_return.peekError(),
                            "SSL_CTX_get0_implemented_groups");
  }

  LocalVector<Value> arr(env->isolate());
  for (int i = 0; i < sk_OPENSSL_CSTRING_num(names); i++) {
    arr.push_back(
        OneByteString(env->isolate(), sk_OPENSSL_CSTRING_value(names, i)));
  }

  args.GetReturnValue().Set(Array::New(env->isolate(), arr.data(), arr.size()));
#else
  THROW_ERR_CRYPTO_UNSUPPORTED_OPERATION(
      env, "Listing TLS groups requires OpenSSL 3.5 or later");
#endif
}

void CipherBase::GetCiphers(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  std::vector<std::string> cipher_names;
  Cipher::ForEach(
      [&](std::string_view name) { cipher_names.emplace_back(name); });
  std::sort(cipher_names.begin(), cipher_names.end());
  cipher_names.erase(std::unique(cipher_names.begin(), cipher_names.end()),
                     cipher_names.end());

  LocalVector<Value> ciphers(env->isolate());
  bool errored = false;
  for (const std::string& name : cipher_names) {
    if (errored) break;
    Local<Value> val;
    if (!ToV8Value(env->context(), name, env->isolate()).ToLocal(&val)) {
      errored = true;
      break;
    }
    ciphers.push_back(val);
  }

  // If errored is true here, then we encountered a JavaScript error
  // while trying to create the V8 String from the std::string_view
  // in the iteration callback. That means we need to throw.
  if (!errored) {
    args.GetReturnValue().Set(
        Array::New(env->isolate(), ciphers.data(), ciphers.size()));
  }
}

CipherBase::CipherBase(Environment* env, Local<Object> wrap, CipherKind kind)
    : BaseObject(env, wrap),
      ctx_(nullptr),
      kind_(kind),
      mode_flags_(kModeNone),
      block_size_(0),
      auth_tag_state_(kAuthTagUnknown),
      auth_tag_len_(kNoAuthTagLength),
      pending_auth_failed_(false),
      has_one_shot_update_(false),
      auto_padding_(true),
      exact_block_sizing_(false),
      pending_bytes_(0),
      siv_aad_components_(0),
      max_message_size_(0) {
  MakeWeak();
}

void CipherBase::MemoryInfo(MemoryTracker* tracker) const {
  tracker->TrackFieldWithSize("context", ctx_ ? kSizeOf_EVP_CIPHER_CTX : 0);
}

CFunction CipherBase::fast_update_small_(
    CFunction::Make(&CipherBase::FastUpdateSmall));
CFunction CipherBase::fast_final_(CFunction::Make(&CipherBase::FastFinal));
CFunction CipherBase::fast_set_auto_padding_(
    CFunction::Make(&CipherBase::FastSetAutoPadding));
CFunction CipherBase::fast_get_auth_tag_(
    CFunction::Make(&CipherBase::FastGetAuthTag));
CFunction CipherBase::fast_set_auth_tag_(
    CFunction::Make(&CipherBase::FastSetAuthTag));
CFunction CipherBase::fast_set_aad_(CFunction::Make(&CipherBase::FastSetAAD));

void CipherBase::Initialize(Environment* env, Local<Object> target) {
  Isolate* isolate = env->isolate();
  Local<Context> context = env->context();

  Local<FunctionTemplate> t = NewFunctionTemplate(isolate, New);

  t->InstanceTemplate()->SetInternalFieldCount(CipherBase::kInternalFieldCount);

  SetProtoMethod(isolate, t, "update", Update);
  SetFastProtoMethod(
      isolate, t, "updateSmall", UpdateSmall, &fast_update_small_);
  SetFastProtoMethod(isolate, t, "final", Final, &fast_final_);
  SetFastProtoMethod(
      isolate, t, "setAutoPadding", SetAutoPadding, &fast_set_auto_padding_);
  // getAuthTag mutates the per-Environment scratch AliasedUint8Array, so it
  // must NOT be registered with SideEffectType::kHasNoSideEffect.
  SetFastProtoMethod(
      isolate, t, "getAuthTag", GetAuthTag, &fast_get_auth_tag_);
  SetFastProtoMethod(
      isolate, t, "setAuthTag", SetAuthTag, &fast_set_auth_tag_);
  SetFastProtoMethod(isolate, t, "setAAD", SetAAD, &fast_set_aad_);
  SetConstructorFunction(context, target, "CipherBase", t);

  target
      ->Set(context,
            FIXED_ONE_BYTE_STRING(isolate, "cipherScratch"),
            env->cipher_scratch().GetJSArray())
      .Check();

  SetMethodNoSideEffect(context, target, "getSSLCiphers", GetSSLCiphers);
  SetMethodNoSideEffect(context, target, "getSSLGroups", GetSSLGroups);
  SetMethodNoSideEffect(context, target, "getCiphers", GetCiphers);

  SetMethod(context,
            target,
            "publicEncrypt",
            PublicKeyCipher::Cipher<PublicKeyCipher::kPublic,
                                    ncrypto::Cipher::encrypt>);
  SetMethod(context,
            target,
            "privateDecrypt",
            PublicKeyCipher::Cipher<PublicKeyCipher::kPrivate,
                                    ncrypto::Cipher::decrypt>);
  SetMethod(context,
            target,
            "privateEncrypt",
            PublicKeyCipher::Cipher<PublicKeyCipher::kPrivate,
                                    ncrypto::Cipher::sign>);
  SetMethod(context,
            target,
            "publicDecrypt",
            PublicKeyCipher::Cipher<PublicKeyCipher::kPublic,
                                    ncrypto::Cipher::recover>);

  SetMethodNoSideEffect(context, target, "getCipherInfo", GetCipherInfo);

  NODE_DEFINE_CONSTANT(target, kWebCryptoCipherEncrypt);
  NODE_DEFINE_CONSTANT(target, kWebCryptoCipherDecrypt);
}

void CipherBase::RegisterExternalReferences(
    ExternalReferenceRegistry* registry) {
  registry->Register(New);

  registry->Register(Update);
  registry->Register(UpdateSmall);
  registry->Register(fast_update_small_);
  registry->Register(Final);
  registry->Register(fast_final_);
  registry->Register(SetAutoPadding);
  registry->Register(fast_set_auto_padding_);
  registry->Register(GetAuthTag);
  registry->Register(fast_get_auth_tag_);
  registry->Register(SetAuthTag);
  registry->Register(fast_set_auth_tag_);
  registry->Register(SetAAD);
  registry->Register(fast_set_aad_);

  registry->Register(GetSSLCiphers);
  registry->Register(GetSSLGroups);
  registry->Register(GetCiphers);

  registry->Register(PublicKeyCipher::Cipher<PublicKeyCipher::kPublic,
                                             ncrypto::Cipher::encrypt>);
  registry->Register(PublicKeyCipher::Cipher<PublicKeyCipher::kPrivate,
                                             ncrypto::Cipher::decrypt>);
  registry->Register(PublicKeyCipher::Cipher<PublicKeyCipher::kPrivate,
                                             ncrypto::Cipher::sign>);
  registry->Register(PublicKeyCipher::Cipher<PublicKeyCipher::kPublic,
                                             ncrypto::Cipher::recover>);

  registry->Register(GetCipherInfo);
}

void CipherBase::New(const FunctionCallbackInfo<Value>& args) {
  CHECK(args.IsConstructCall());
  Environment* env = Environment::GetCurrent(args);
  CHECK(args.Length() == 7 || args.Length() == 9);
  CHECK(args[1]->IsString());
  CHECK(args[5]->IsInt32());
  CHECK(args[6]->IsObject());

  CipherBase* cipher =
      new CipherBase(env, args.This(), args[0]->IsTrue() ? kCipher : kDecipher);

  // The argument can either be a KeyObjectHandle or a byte source
  // (e.g. ArrayBuffer, TypedArray, etc). Prefer CopyContents into a cleansed
  // stack buffer for small on-heap views to avoid materializing backing stores
  // while ensuring secret key material never lingers on the stack.
  unsigned char key_stack[64];
  size_t key_stack_used = 0;
  auto cleanse_key_stack = OnScopeLeave([&] {
    if (key_stack_used > 0) {
      OPENSSL_cleanse(key_stack, key_stack_used);
    }
  });
  ByteSource key_source;
  const unsigned char* key_data = nullptr;
  size_t key_len = 0;
  if (args[2]->IsArrayBufferView()) {
    Local<v8::ArrayBufferView> view = args[2].As<v8::ArrayBufferView>();
    key_len = view->ByteLength();
    if (!view->HasBuffer() && key_len <= sizeof(key_stack)) {
      if (key_len > 0) {
        view->CopyContents(key_stack, key_len);
        key_stack_used = key_len;
      }
      key_data = key_stack;
    } else if (key_len > 0) {
      Local<v8::ArrayBufferBase> base = view->GetBuffer();
      key_data =
          static_cast<const unsigned char*>(base->Data()) + view->ByteOffset();
    }
  } else {
    key_source = ByteSource::FromSecretKeyBytes(env, args[2]);
    key_data = key_source.data<unsigned char>();
    key_len = key_source.size();
  }

  if (key_len > INT_MAX) [[unlikely]] {
    return THROW_ERR_OUT_OF_RANGE(env, "key is too big");
  }

  ArrayBufferViewContents<unsigned char> iv_view;
  const unsigned char* iv_data = nullptr;
  size_t iv_len = 0;
  unsigned char empty_byte = 0;
  if (!args[3]->IsNull()) {
    iv_view.ReadValue(args[3]);
    iv_len = iv_view.length();
    iv_data = iv_len > 0 ? iv_view.data() : &empty_byte;
  } else {
    iv_data = &empty_byte;
  }

  if (iv_len > INT_MAX) [[unlikely]] {
    return THROW_ERR_OUT_OF_RANGE(env, "iv is too big");
  }
  if (key_len == 0) {
    key_data = &empty_byte;
  }

  // Don't assign to cipher->auth_tag_len_ directly; the value might not
  // represent a valid length at this point.
  unsigned int auth_tag_len;
  if (args[4]->IsUint32()) {
    auth_tag_len = args[4].As<Uint32>()->Value();
  } else {
    CHECK(args[4]->IsInt32() && args[4].As<Int32>()->Value() == -1);
    auth_tag_len = kNoAuthTagLength;
  }

  const int32_t cipher_id = args[5].As<Int32>()->Value();
  Local<Object> cipher_cache = args[6].As<Object>();

  if (args.Length() == 7) {
    cipher->InitIv(args[1],
                   cipher_id,
                   cipher_cache,
                   key_data,
                   key_len,
                   iv_data,
                   iv_len,
                   auth_tag_len,
                   nullptr,
                   nullptr);
    return;
  }

  CHECK(args[7]->IsString() || args[7]->IsUndefined());
  CHECK(args[8]->IsString() || args[8]->IsUndefined());
  const Utf8Value cts_mode(env->isolate(),
                           args[7]->IsString() ? args[7] : Local<Value>());
  const Utf8Value xts_standard(env->isolate(),
                               args[8]->IsString() ? args[8] : Local<Value>());

  cipher->InitIv(args[1],
                 cipher_id,
                 cipher_cache,
                 key_data,
                 key_len,
                 iv_data,
                 iv_len,
                 auth_tag_len,
                 args[7]->IsString() ? *cts_mode : nullptr,
                 args[8]->IsString() ? *xts_standard : nullptr);
}

void CipherBase::CommonInit(Local<Value> cipher_name_val,
                            const CachedCipherEntry& entry,
                            const unsigned char* key,
                            int key_len,
                            const unsigned char* iv,
                            int iv_len,
                            unsigned int auth_tag_len,
                            const char* cts_mode,
                            const char* xts_standard) {
  CHECK(!ctx_);

  const uint16_t mode_flags = entry.mode_flags;
  mode_flags_ = mode_flags;
  block_size_ = entry.block_size;
  exact_block_sizing_ = entry.exact_block_sizing_safe;
  CHECK_GT(block_size_, 0);

  const bool encrypt = (kind_ == kCipher);
  const int default_key_len = entry.default_key_len;
  const int default_iv_len = entry.default_iv_len;
  const bool is_wrap = (mode_flags & kModeWrap) != 0;
  const bool is_authenticated = (mode_flags & kModeAuthenticated) != 0;
  const bool is_cts = (mode_flags & kModeCts) != 0;

  auto init_single_shot = [&](const void* raw_params) {
#if !defined(OPENSSL_IS_BORINGSSL)
    const OSSL_PARAM* params = static_cast<const OSSL_PARAM*>(raw_params);
    bool from_template = false;
    if (entry.unkeyed_template) {
      ctx_.reset(EVP_CIPHER_CTX_dup(entry.unkeyed_template.get()));
      from_template = (ctx_ != nullptr);
    }
    if (!ctx_) {
      ctx_.reset(EVP_CIPHER_CTX_new());
      if (!ctx_) {
        THROW_ERR_CRYPTO_OPERATION_FAILED(
            env(), "Failed to allocate cipher context");
        return;
      }
      if (is_wrap) {
        ctx_.setAllowWrap();
      }
    }
    const EVP_CIPHER* init_cipher = from_template ? nullptr : entry.cipher;
    if (EVP_CipherInit_ex2(
            ctx_.get(), init_cipher, key, iv, encrypt ? 1 : 0, params) != 1) {
      ctx_.reset();
      auto clear_err = OnScopeLeave([] { ERR_clear_error(); });
      ThrowCryptoError(env(), ERR_peek_error(), "Failed to initialize cipher");
    }
#elif defined(OPENSSL_IS_BORINGSSL)
    USE(raw_params);
    ctx_.reset(EVP_CIPHER_CTX_new());
    if (!ctx_) {
      THROW_ERR_CRYPTO_OPERATION_FAILED(
          env(), "Failed to allocate cipher context");
      return;
    }
    if (is_wrap) {
      ctx_.setAllowWrap();
    }
    if (!ctx_.init(Cipher(entry.cipher), encrypt, key, iv)) {
      ctx_.reset();
      auto clear_err = OnScopeLeave([] { ERR_clear_error(); });
      ThrowCryptoError(env(), ERR_peek_error(), "Failed to initialize cipher");
    }
#else
#error "Unsupported crypto backend"
#endif
  };

  // Single-shot fast paths: avoid two-step init and redundant get_ctx_params
  // round-trips whenever all parameters are valid for single-shot init.
  // Invalid options fall through to the slow path so FIPS error precedence
  // (ERR_OSSL_EVP_UNSUPPORTED before JS validation errors) is preserved.
  if (xts_standard == nullptr && key_len == default_key_len) {
    if (!is_authenticated) {
      if (cts_mode == nullptr) {
        return init_single_shot(nullptr);
      }
#if !defined(OPENSSL_IS_BORINGSSL)
      if (is_cts) {
        OSSL_PARAM params[2] = {
            OSSL_PARAM_construct_utf8_string(
                OSSL_CIPHER_PARAM_CTS_MODE,
                const_cast<char*>(cts_mode),
                0),
            OSSL_PARAM_construct_end(),
        };
        return init_single_shot(params);
      }
#elif defined(OPENSSL_IS_BORINGSSL)
#else
#error "Unsupported crypto backend"
#endif
    } else if (cts_mode == nullptr) {
      if ((mode_flags & (kModeSiv | kModeGcmSiv)) != 0) {
        unsigned int resolved_tag_len = auth_tag_len == kNoAuthTagLength
                                            ? EVP_GCM_TLS_TAG_LEN
                                            : auth_tag_len;
        if (resolved_tag_len == EVP_GCM_TLS_TAG_LEN) {
          auth_tag_len_ = resolved_tag_len;
          return init_single_shot(nullptr);
        }
      } else if ((mode_flags & kModeGcm) != 0) {
        unsigned int resolved_tag_len = auth_tag_len == kNoAuthTagLength
                                            ? EVP_GCM_TLS_TAG_LEN
                                            : auth_tag_len;
        if (Cipher::IsValidGCMTagLength(resolved_tag_len)) {
          if (iv_len == default_iv_len) {
            auth_tag_len_ = resolved_tag_len;
            return init_single_shot(nullptr);
          }
#if !defined(OPENSSL_IS_BORINGSSL)
          if (iv_len >= 1 && iv_len <= 128) {
            auth_tag_len_ = resolved_tag_len;
            size_t ivlen_sz = static_cast<size_t>(iv_len);
            OSSL_PARAM params[2] = {
                OSSL_PARAM_construct_size_t(OSSL_CIPHER_PARAM_IVLEN, &ivlen_sz),
                OSSL_PARAM_construct_end(),
            };
            return init_single_shot(params);
          }
#elif defined(OPENSSL_IS_BORINGSSL)
#else
#error "Unsupported crypto backend"
#endif
        }
      } else if ((mode_flags & kModeChaCha20Poly1305) != 0) {
#ifdef EVP_CHACHAPOLY_TLS_TAG_LEN
        if (iv_len == default_iv_len) {
          if (auth_tag_len == kNoAuthTagLength) {
            auth_tag_len_ = EVP_CHACHAPOLY_TLS_TAG_LEN;
            return init_single_shot(nullptr);
          }
#if !defined(OPENSSL_IS_BORINGSSL)
          if (auth_tag_len >= 1 && auth_tag_len <= EVP_CHACHAPOLY_TLS_TAG_LEN) {
            auth_tag_len_ = auth_tag_len;
            if (encrypt) {
              return init_single_shot(nullptr);
            }
            // For decryption with explicit authTagLength, pass the tag length
            // so OpenSSL 4.1+ preserves ERR_OSSL_BAD_DECRYPT parity if final()
            // is called without setAuthTag().
            OSSL_PARAM params[2] = {
                OSSL_PARAM_construct_octet_string(
                    OSSL_CIPHER_PARAM_AEAD_TAG, nullptr, auth_tag_len),
                OSSL_PARAM_construct_end(),
            };
            return init_single_shot(params);
          }
#elif defined(OPENSSL_IS_BORINGSSL)
#else
#error "Unsupported crypto backend"
#endif
        }
#endif
      }
#if !defined(OPENSSL_IS_BORINGSSL)
      else if ((mode_flags & kModeCcm) != 0) {
        if (entry.unkeyed_template &&
            !(kind_ == kDecipher && ncrypto::isFipsEnabled()) &&
            iv_len >= 7 && iv_len <= 13 &&
            auth_tag_len != kNoAuthTagLength &&
            (auth_tag_len & 1) == 0 && auth_tag_len >= 4 &&
            auth_tag_len <= 16) {
          // CCM requires M (tag length) and L (15 - ivlen) to be set before
          // setkey() runs CRYPTO_ccm128_init(), so set both params on the
          // duplicated template before calling EVP_CipherInit_ex2 with key/iv.
          ctx_.reset(EVP_CIPHER_CTX_dup(entry.unkeyed_template.get()));
          if (ctx_) {
            max_message_size_ = INT_MAX;
            if (iv_len == 12) max_message_size_ = 16777215;
            if (iv_len == 13) max_message_size_ = 65535;
            auth_tag_len_ = auth_tag_len;
            size_t ivlen_sz = static_cast<size_t>(iv_len);
            OSSL_PARAM params[3] = {
                OSSL_PARAM_construct_size_t(OSSL_CIPHER_PARAM_IVLEN, &ivlen_sz),
                OSSL_PARAM_construct_octet_string(
                    OSSL_CIPHER_PARAM_AEAD_TAG, nullptr, auth_tag_len),
                OSSL_PARAM_construct_end(),
            };
            if (EVP_CIPHER_CTX_set_params(ctx_.get(), params) != 1 ||
                EVP_CipherInit_ex2(ctx_.get(), nullptr, key, iv,
                                   encrypt ? 1 : 0, nullptr) != 1) {
              ctx_.reset();
              auto clear_err = OnScopeLeave([] { ERR_clear_error(); });
              ThrowCryptoError(
                  env(), ERR_peek_error(), "Failed to initialize cipher");
            }
            return;
          }
        }
      } else if ((mode_flags & kModeOcb) != 0) {
        if (iv_len >= 1 && iv_len <= 15 &&
            auth_tag_len != kNoAuthTagLength &&
            auth_tag_len >= 1 && auth_tag_len <= 16) {
          auth_tag_len_ = auth_tag_len;
          size_t ivlen_sz = static_cast<size_t>(iv_len);
          OSSL_PARAM params[3] = {
              OSSL_PARAM_construct_size_t(OSSL_CIPHER_PARAM_IVLEN, &ivlen_sz),
              OSSL_PARAM_construct_octet_string(
                  OSSL_CIPHER_PARAM_AEAD_TAG, nullptr, auth_tag_len),
              OSSL_PARAM_construct_end(),
          };
          return init_single_shot(params);
        }
      }
#elif defined(OPENSSL_IS_BORINGSSL)
#else
#error "Unsupported crypto backend"
#endif
    }
  }

  // Slow path: two-step init for variable key lengths, XTS standard, invalid
  // options (preserving FIPS error precedence), or BoringSSL extended modes.
  ctx_.reset(EVP_CIPHER_CTX_new());
  if (!ctx_) {
    return THROW_ERR_CRYPTO_OPERATION_FAILED(
        env(), "Failed to allocate cipher context");
  }

  if (is_wrap) {
    ctx_.setAllowWrap();
  }

  if (!ctx_.init(Cipher(entry.cipher), encrypt)) {
    ctx_.reset();
    auto clear_err = OnScopeLeave([] { ERR_clear_error(); });
    return ThrowCryptoError(
        env(), ERR_peek_error(), "Failed to initialize cipher");
  }

  if (cts_mode != nullptr && !ctx_.setCtsMode(cts_mode)) {
    ctx_.reset();
    ERR_clear_error();
    const Utf8Value cipher_type(env()->isolate(), cipher_name_val);
    return THROW_ERR_CRYPTO_UNSUPPORTED_OPERATION(
        env(), "%s does not support the ctsMode option", *cipher_type);
  }

  if (xts_standard != nullptr && !ctx_.setXtsStandard(xts_standard)) {
    ctx_.reset();
    ERR_clear_error();
    const Utf8Value cipher_type(env()->isolate(), cipher_name_val);
    return THROW_ERR_CRYPTO_UNSUPPORTED_OPERATION(
        env(), "%s does not support the xtsStandard option", *cipher_type);
  }

  if (is_authenticated) {
    CHECK_GE(iv_len, 0);
    if (!InitAuthenticated(cipher_name_val, iv_len, auth_tag_len)) {
      ctx_.reset();
      return;
    }
  }

  if (key_len != default_key_len && !ctx_.setKeyLength(key_len)) {
    ctx_.reset();
    ERR_clear_error();
    return THROW_ERR_CRYPTO_INVALID_KEYLEN(env());
  }

  if (!ctx_.init(Cipher(), encrypt, key, iv)) {
    ctx_.reset();
    auto clear_err = OnScopeLeave([] { ERR_clear_error(); });
    return ThrowCryptoError(
        env(), ERR_peek_error(), "Failed to initialize cipher");
  }
}

void CipherBase::InitIv(Local<Value> cipher_name_val,
                        int32_t cipher_id,
                        Local<Object> cipher_cache,
                        const unsigned char* key,
                        size_t key_len,
                        const unsigned char* iv,
                        size_t iv_len,
                        unsigned int auth_tag_len,
                        const char* cts_mode,
                        const char* xts_standard) {
  HandleScope scope(env()->isolate());

  CachedCipherEntry uncached_entry;
  const CachedCipherEntry* entry = ResolveCipherEntry(
      env(), cipher_name_val, cipher_id, cipher_cache, &uncached_entry);
  if (env()->isolate()->HasPendingException()) return;
  if (entry == nullptr) return THROW_ERR_CRYPTO_UNKNOWN_CIPHER(env());

  const int expected_iv_len = entry->default_iv_len;
  const bool has_iv = iv_len > 0;

  // Throw if no IV was passed and the cipher requires an IV
  if (!has_iv && expected_iv_len != 0) {
    return THROW_ERR_CRYPTO_INVALID_IV(env());
  }

  // Throw if an IV was passed which does not match the cipher's fixed IV length
  // static_cast<int> for iv_len is safe because we've verified
  // prior that the value is not larger than INT_MAX.
  if (!entry->is_supported_auth_mode && has_iv &&
      static_cast<int>(iv_len) != expected_iv_len) {
    return THROW_ERR_CRYPTO_INVALID_IV(env());
  }

  if ((entry->mode_flags & kModeChaCha20Poly1305) != 0) {
    CHECK(has_iv);
    // Check for invalid IV lengths, since OpenSSL does not under some
    // conditions:
    //   https://www.openssl.org/news/secadv/20190306.txt.
    if (iv_len > 12) {
      return THROW_ERR_CRYPTO_INVALID_IV(env());
    }
  }

  if ((entry->mode_flags & kModeSiv) != 0 && has_iv) {
    return THROW_ERR_CRYPTO_INVALID_IV(env());
  }

  if ((entry->mode_flags & kModeGcmSiv) != 0 &&
      (!has_iv || static_cast<int>(iv_len) != expected_iv_len)) {
    return THROW_ERR_CRYPTO_INVALID_IV(env());
  }

  CommonInit(cipher_name_val,
             *entry,
             key,
             static_cast<int>(key_len),
             iv,
             static_cast<int>(iv_len),
             auth_tag_len,
             cts_mode,
             xts_standard);
}

bool CipherBase::InitAuthenticated(Local<Value> cipher_name_val,
                                   int iv_len,
                                   unsigned int auth_tag_len) {
  CHECK(IsAuthenticatedMode());

  const bool is_siv = (mode_flags_ & (kModeSiv | kModeGcmSiv)) != 0;

  if (!is_siv && !ctx_.setIvLength(iv_len)) {
    ERR_clear_error();
    THROW_ERR_CRYPTO_INVALID_IV(env());
    return false;
  }

  if ((mode_flags_ & kModeCcm) != 0) {
    // TODO(tniessen) Support CCM decryption in FIPS mode
    if (kind_ == kDecipher && ncrypto::isFipsEnabled()) {
      THROW_ERR_CRYPTO_UNSUPPORTED_OPERATION(
          env(), "CCM decryption not supported in FIPS mode");
      return false;
    }

    // Restrict the message length to min(INT_MAX, 2^(8*(15-iv_len))-1) bytes.
    CHECK(iv_len >= 7 && iv_len <= 13);
    max_message_size_ = INT_MAX;
    if (iv_len == 12) max_message_size_ = 16777215;
    if (iv_len == 13) max_message_size_ = 65535;
  }

  if (auth_tag_len == kNoAuthTagLength) {
    // GCM, SIV, and ChaCha20-Poly1305 have a default tag length of 16 bytes.
    // Other modes (CCM, OCB) require an explicit tag length.
    if ((mode_flags_ & kModeGcm) != 0 || is_siv) {
      auth_tag_len = EVP_GCM_TLS_TAG_LEN;
#ifdef EVP_CHACHAPOLY_TLS_TAG_LEN
    } else if ((mode_flags_ & kModeChaCha20Poly1305) != 0) {
      auth_tag_len = EVP_CHACHAPOLY_TLS_TAG_LEN;
#endif
    } else {
      const Utf8Value cipher_type(env()->isolate(), cipher_name_val);
      THROW_ERR_CRYPTO_INVALID_AUTH_TAG(
          env(), "authTagLength required for %s", *cipher_type);
      return false;
    }
  } else {
    // GCM authentication tag lengths are restricted according to NIST 800-38d,
    // page 9. SIV modes only support 16-byte tags. For other modes, we rely on
    // OpenSSL to validate the length.
    bool is_invalid_auth_tag_length;
    if (is_siv) {
      is_invalid_auth_tag_length = auth_tag_len != EVP_GCM_TLS_TAG_LEN;
    } else if ((mode_flags_ & kModeGcm) != 0) {
      is_invalid_auth_tag_length = !Cipher::IsValidGCMTagLength(auth_tag_len);
    } else {
      is_invalid_auth_tag_length = !ctx_.setAeadTagLength(auth_tag_len);
      if (is_invalid_auth_tag_length) {
        ERR_clear_error();
      }
    }

    if (is_invalid_auth_tag_length) {
      THROW_ERR_CRYPTO_INVALID_AUTH_TAG(
          env(), "Invalid authentication tag length: %u", auth_tag_len);
      return false;
    }
  }

  // Remember the given authentication tag length for later.
  auth_tag_len_ = auth_tag_len;
  return true;
}

bool CipherBase::CheckCCMMessageLength(int message_len) {
  CHECK(ctx_);
  CHECK_NE(mode_flags_ & kModeCcm, 0);

  if (message_len > max_message_size_) {
    THROW_ERR_CRYPTO_INVALID_MESSAGELEN(env());
    return false;
  }

  return true;
}

int32_t CipherBase::GetAuthTagToScratch() {
  // Only callable after Final and if encrypting.
  if (ctx_ || kind_ != kCipher || auth_tag_state_ != kAuthTagComputed) {
    return -1;
  }
  CHECK_NE(auth_tag_len_, kNoAuthTagLength);
  CHECK_LE(auth_tag_len_, Environment::kCipherScratchSize);
  uint8_t* scratch =
      const_cast<uint8_t*>(env()->cipher_scratch().GetNativeBuffer());
  memcpy(scratch, auth_tag_, auth_tag_len_);
  return static_cast<int32_t>(auth_tag_len_);
}

void CipherBase::GetAuthTag(const FunctionCallbackInfo<Value>& args) {
  CipherBase* cipher;
  ASSIGN_OR_RETURN_UNWRAP(&cipher, args.This());
  args.GetReturnValue().Set(cipher->GetAuthTagToScratch());
}

int32_t CipherBase::FastGetAuthTag(Local<Object> receiver,
                                   FastApiCallbackOptions& options) {
  USE(options);
  TRACK_V8_FAST_API_CALL("crypto.cipher.getAuthTag");
  CipherBase* cipher;
  ASSIGN_OR_RETURN_UNWRAP(&cipher, receiver, -1);
  return cipher->GetAuthTagToScratch();
}

bool CipherBase::SetAuthTagValue(Local<Value> tag_val) {
  if (!ctx_ ||
      !IsAuthenticatedMode() ||
      kind_ != kDecipher ||
      auth_tag_state_ != kAuthTagUnknown) {
    return false;
  }

  if ((mode_flags_ & (kModeSiv | kModeGcmSiv)) != 0 && has_one_shot_update_) {
    return false;
  }

  if (!IsAnyBufferSource(tag_val)) {
    return false;
  }

  ArrayBufferViewContents<char> tag_view(tag_val);
  const size_t tag_size = tag_view.length();
  if (tag_size > INT_MAX) [[unlikely]] {
    THROW_ERR_OUT_OF_RANGE(env(), "buffer is too big");
    return false;
  }
  unsigned int tag_len = static_cast<unsigned int>(tag_size);

  // Older versions of Node.js did allow setting the auth tag length implicitly
  // for GCM mode (see DEP0182). We now require knowledge of the expected tag
  // length up front, so it must have been set during initialization.
  // The configured tag length must match the length of the given auth tag.
  CHECK_NE(auth_tag_len_, kNoAuthTagLength);
  if (auth_tag_len_ != tag_len) {
    THROW_ERR_CRYPTO_INVALID_AUTH_TAG(
        env(), "Invalid authentication tag length: %u", tag_len);
    return false;
  }

  char empty_byte = 0;
  const char* tag_data = tag_size > 0 ? tag_view.data() : &empty_byte;

  CHECK_LE(auth_tag_len_, ncrypto::Cipher::MAX_AUTH_TAG_LENGTH);
  if (!ctx_.setAeadTag({tag_data, auth_tag_len_})) {
    ERR_clear_error();
    return false;
  }
  auth_tag_state_ = kAuthTagSetByUser;
  return true;
}

void CipherBase::SetAuthTag(const FunctionCallbackInfo<Value>& args) {
  CipherBase* cipher;
  ASSIGN_OR_RETURN_UNWRAP(&cipher, args.This());
  args.GetReturnValue().Set(cipher->SetAuthTagValue(args[0]));
}

bool CipherBase::FastSetAuthTag(Local<Object> receiver,
                                Local<Value> tag_val,
                                FastApiCallbackOptions& options) {
  TRACK_V8_FAST_API_CALL("crypto.cipher.setAuthTag");
  CipherBase* cipher;
  ASSIGN_OR_RETURN_UNWRAP(&cipher, receiver, false);
  HandleScope scope(options.isolate);
  return cipher->SetAuthTagValue(tag_val);
}

bool CipherBase::SetAAD(const unsigned char* data,
                        size_t len,
                        int plaintext_len) {
  if (!ctx_ || !IsAuthenticatedMode()) return false;
  const bool is_siv = (mode_flags_ & kModeSiv) != 0;
  if ((mode_flags_ & (kModeSiv | kModeGcmSiv)) != 0 && has_one_shot_update_) {
    return false;
  }
  if (is_siv && siv_aad_components_ >= kMaxSivAADComponents) return false;

  int outlen;

  // When in CCM mode, we need to set the authentication tag and the plaintext
  // length in advance.
  if ((mode_flags_ & kModeCcm) != 0) {
    if (plaintext_len < 0) {
      THROW_ERR_MISSING_ARGS(
          env(), "options.plaintextLength required for CCM mode with AAD");
      return false;
    }

    if (!CheckCCMMessageLength(plaintext_len)) {
      return false;
    }

    // Specify the plaintext length.
    const int len_res =
        kind_ == kCipher
            ? EVP_EncryptUpdate(ctx_.get(), nullptr, &outlen, nullptr,
                                plaintext_len)
            : EVP_DecryptUpdate(ctx_.get(), nullptr, &outlen, nullptr,
                                plaintext_len);
    if (len_res != 1) {
      ERR_clear_error();
      return false;
    }
  }

  unsigned char empty_byte = 0;
  const unsigned char* in_ptr = len > 0 ? data : &empty_byte;
  const int res =
      kind_ == kCipher
          ? EVP_EncryptUpdate(ctx_.get(), nullptr, &outlen, in_ptr,
                              static_cast<int>(len))
          : EVP_DecryptUpdate(ctx_.get(), nullptr, &outlen, in_ptr,
                              static_cast<int>(len));
  if (res != 1) {
    ERR_clear_error();
    return false;
  }
  if (is_siv) siv_aad_components_++;
  return true;
}

bool CipherBase::SetAADValue(Local<Value> aad_val, int32_t plaintext_len) {
  if (!IsAnyBufferSource(aad_val)) return false;
  ArrayBufferViewContents<unsigned char> view(aad_val);
  if (view.length() > INT_MAX) [[unlikely]] {
    THROW_ERR_OUT_OF_RANGE(env(), "buffer is too big");
    return false;
  }
  return SetAAD(view.data(), view.length(), plaintext_len);
}

void CipherBase::SetAAD(const FunctionCallbackInfo<Value>& args) {
  CipherBase* cipher;
  ASSIGN_OR_RETURN_UNWRAP(&cipher, args.This());

  CHECK_EQ(args.Length(), 2);
  CHECK(args[1]->IsInt32());
  int plaintext_len = args[1].As<Int32>()->Value();

  args.GetReturnValue().Set(cipher->SetAADValue(args[0], plaintext_len));
}

bool CipherBase::FastSetAAD(Local<Object> receiver,
                            Local<Value> aad_val,
                            int32_t plaintext_len,
                            FastApiCallbackOptions& options) {
  TRACK_V8_FAST_API_CALL("crypto.cipher.setAAD");
  CipherBase* cipher;
  ASSIGN_OR_RETURN_UNWRAP(&cipher, receiver, false);
  HandleScope scope(options.isolate);
  return cipher->SetAADValue(aad_val, plaintext_len);
}

CipherBase::UpdateResult CipherBase::Update(
    const char* data,
    size_t len,
    unsigned char* scratch,
    size_t scratch_len,
    std::unique_ptr<BackingStore>* out,
    int* out_len,
    bool scratch_only) {
  *out_len = 0;
  if (!ctx_ || len > INT_MAX) return kErrorState;

  const bool is_ccm_mode = (mode_flags_ & kModeCcm) != 0;
  const bool is_ccm_decipher = kind_ == kDecipher && is_ccm_mode;

  if (is_ccm_mode && !CheckCCMMessageLength(static_cast<int>(len))) {
    return kErrorMessageSize;
  }

  const bool is_siv = (mode_flags_ & (kModeSiv | kModeGcmSiv)) != 0;
  const bool is_wrap = (mode_flags_ & kModeWrap) != 0;
  const bool is_one_shot =
      is_ccm_decipher || (mode_flags_ & kModeOneShot) != 0;
  if (is_one_shot && has_one_shot_update_) {
    return kErrorState;
  }

  const int block_size = block_size_;
  CHECK_GT(block_size, 0);
  if (len > static_cast<size_t>(INT_MAX - block_size)) return kErrorState;

  if (scratch_only && kind_ == kCipher && is_wrap) {
    return kNeedsSlowPath;
  }

  int buf_len;
  if (block_size == 1) {
    // For stream and AEAD ciphers with block_size == 1, EVP_EncryptUpdate /
    // EVP_DecryptUpdate write at most `len` bytes.
    buf_len = static_cast<int>(len);
  } else if (exact_block_sizing_) {
    // Whitelisted built-in CBC (non-CTS) and ECB modes: compute exact output
    // byte count to eliminate over-allocation and copy on every update().
    const size_t total = pending_bytes_ + len;
    const size_t b = static_cast<size_t>(block_size);
    size_t exact;
    if (kind_ == kCipher || !auto_padding_) {
      exact = (total / b) * b;
    } else {
      exact = total == 0 ? 0 : ((total - 1) / b) * b;
    }
    CHECK_LE(exact, static_cast<size_t>(INT_MAX));
    buf_len = static_cast<int>(exact);
  } else {
    buf_len = static_cast<int>(len) + block_size;
  }

  const unsigned char* in_ptr = reinterpret_cast<const unsigned char*>(data);
  if (kind_ == kCipher && is_wrap) {
    if (EVP_EncryptUpdate(ctx_.get(), nullptr, &buf_len, in_ptr,
                          static_cast<int>(len)) != 1 ||
        buf_len < 0) {
      ERR_clear_error();
      return kErrorState;
    }
  }

  const size_t capacity = static_cast<size_t>(buf_len);
  const bool overlaps_scratch =
      scratch != nullptr && RangesOverlap(data, len, scratch, scratch_len);
  const bool use_scratch =
      scratch != nullptr && capacity <= scratch_len && !overlaps_scratch;
  if (scratch_only && !use_scratch) {
    return kNeedsSlowPath;
  }

  unsigned char dummy = 0;
  unsigned char* out_ptr;
  if (use_scratch) {
    // Ensure a non-null output pointer even when buf_len == 0, because OpenSSL
    // treats a null output pointer in EVP_EncryptUpdate/EVP_DecryptUpdate as
    // AAD or a length query.
    out_ptr = buf_len > 0 ? scratch : &dummy;
  } else {
    *out = AllocateCipherOutput(env(), capacity);
    out_ptr =
        buf_len > 0 ? static_cast<unsigned char*>((*out)->Data()) : &dummy;
  }

  const bool r =
      (kind_ == kCipher
           ? EVP_EncryptUpdate(ctx_.get(), out_ptr, &buf_len, in_ptr,
                               static_cast<int>(len))
           : EVP_DecryptUpdate(ctx_.get(), out_ptr, &buf_len, in_ptr,
                               static_cast<int>(len))) == 1;
  if (is_ccm_decipher || is_siv ||
      (((mode_flags_ & (kModeCts | kModeXts | kModeWrap)) != 0) && r)) {
    has_one_shot_update_ = true;
  }

  // When in CCM mode, EVP_DecryptUpdate will fail if the authentication tag is
  // invalid. AES-SIV reports the same authentication failure at update time,
  // but the AEAD contract expects the failure to surface from final().
  const bool pending_auth_failed =
      !r && kind_ == kDecipher && (is_ccm_mode || is_siv);
  if (pending_auth_failed) {
    if (use_scratch && capacity > 0) {
      OPENSSL_cleanse(scratch, capacity);
    }
    if (out != nullptr) out->reset();
    ERR_clear_error();
    pending_auth_failed_ = true;
    return kSuccess;
  }

  if (!r) {
    if (use_scratch && capacity > 0) {
      OPENSSL_cleanse(scratch, capacity);
    }
    if (out != nullptr) out->reset();
    ERR_clear_error();
    return kErrorState;
  }

  CHECK_GE(buf_len, 0);
  CHECK_LE(static_cast<size_t>(buf_len), capacity);
  if (exact_block_sizing_) {
    pending_bytes_ = pending_bytes_ + len - static_cast<size_t>(buf_len);
  }
  if (!use_scratch) {
    if (buf_len == 0) {
      out->reset();
    } else if (static_cast<size_t>(buf_len) != (*out)->ByteLength()) {
      std::unique_ptr<BackingStore> old_out = std::move(*out);
      *out = AllocateCipherOutput(env(), static_cast<size_t>(buf_len));
      memcpy((*out)->Data(), old_out->Data(), buf_len);
    }
  }

  *out_len = buf_len;
  return kSuccess;
}

void CipherBase::Update(const FunctionCallbackInfo<Value>& args) {
  Decode<CipherBase>(
      args,
      [](CipherBase* cipher,
         const FunctionCallbackInfo<Value>& args,
         const char* data,
         size_t size) {
        Environment* env = cipher->env();

        if (size > INT_MAX) [[unlikely]] {
          return THROW_ERR_OUT_OF_RANGE(env, "data is too long");
        }

        uint8_t* scratch =
            const_cast<uint8_t*>(env->cipher_scratch().GetNativeBuffer());
        std::unique_ptr<BackingStore> out;
        int out_len = 0;
        UpdateResult r = cipher->Update(
            data, size, scratch, Environment::kCipherScratchSize, &out,
            &out_len);

        if (r != kSuccess) {
          if (r == kErrorState) {
            auto clear_err = OnScopeLeave([] { ERR_clear_error(); });
            ThrowCryptoError(env,
                             ERR_peek_error(),
                             "Trying to add data in unsupported state");
          }
          return;
        }

        if (out_len == 0) return;
        if (!out) {
          args.GetReturnValue().Set(Int32::New(env->isolate(), out_len));
          return;
        }
        args.GetReturnValue().Set(
            ArrayBuffer::New(env->isolate(), std::move(out)));
      });
}

void CipherBase::UpdateSmall(const FunctionCallbackInfo<Value>& args) {
  CipherBase* cipher;
  ASSIGN_OR_RETURN_UNWRAP(&cipher, args.This());
  Environment* env = cipher->env();

  if (args.Length() < 1 || !args[0]->IsArrayBufferView()) {
    args.GetReturnValue().Set(-1);
    return;
  }
  ArrayBufferViewContents<char> view(args[0].As<v8::ArrayBufferView>());
  if (view.length() > INT_MAX) [[unlikely]] {
    return THROW_ERR_OUT_OF_RANGE(env, "data is too long");
  }

  uint8_t* scratch =
      const_cast<uint8_t*>(env->cipher_scratch().GetNativeBuffer());
  int out_len = 0;
  UpdateResult r = cipher->Update(view.data(),
                                  view.length(),
                                  scratch,
                                  Environment::kCipherScratchSize,
                                  nullptr,
                                  &out_len,
                                  true);
  if (r == kNeedsSlowPath) {
    args.GetReturnValue().Set(-1);
    return;
  }
  if (r != kSuccess) {
    if (r == kErrorState) {
      auto clear_err = OnScopeLeave([] { ERR_clear_error(); });
      ThrowCryptoError(env,
                       ERR_peek_error(),
                       "Trying to add data in unsupported state");
    }
    return;
  }
  args.GetReturnValue().Set(out_len);
}

int32_t CipherBase::FastUpdateSmall(Local<Object> receiver,
                                    Local<Value> data_val,
                                    FastApiCallbackOptions& options) {
  TRACK_V8_FAST_API_CALL("crypto.cipher.updateSmall");
  CipherBase* cipher;
  ASSIGN_OR_RETURN_UNWRAP(&cipher, receiver, 0);
  Environment* env = cipher->env();
  HandleScope scope(options.isolate);

  if (!data_val->IsArrayBufferView()) return -1;
  ArrayBufferViewContents<char> view(data_val.As<v8::ArrayBufferView>());
  if (view.length() > INT_MAX) [[unlikely]] {
    THROW_ERR_OUT_OF_RANGE(env, "data is too long");
    return 0;
  }

  uint8_t* scratch =
      const_cast<uint8_t*>(env->cipher_scratch().GetNativeBuffer());
  int out_len = 0;
  UpdateResult r = cipher->Update(view.data(),
                                  view.length(),
                                  scratch,
                                  Environment::kCipherScratchSize,
                                  nullptr,
                                  &out_len,
                                  true);
  if (r == kNeedsSlowPath) return -1;
  if (r != kSuccess) {
    if (r == kErrorState) {
      auto clear_err = OnScopeLeave([] { ERR_clear_error(); });
      ThrowCryptoError(env,
                       ERR_peek_error(),
                       "Trying to add data in unsupported state");
    }
    return 0;
  }
  return out_len;
}

bool CipherBase::SetAutoPadding(bool auto_padding) {
  if (!ctx_) return false;
  if (!ctx_.setPadding(auto_padding)) {
    ERR_clear_error();
    return false;
  }
  auto_padding_ = auto_padding;
  return true;
}

void CipherBase::SetAutoPadding(const FunctionCallbackInfo<Value>& args) {
  CipherBase* cipher;
  ASSIGN_OR_RETURN_UNWRAP(&cipher, args.This());

  bool b = cipher->SetAutoPadding(args.Length() < 1 || args[0]->IsTrue());
  args.GetReturnValue().Set(b);  // Possibly report invalid state failure
}

bool CipherBase::FastSetAutoPadding(Local<Object> receiver,
                                    bool auto_padding,
                                    FastApiCallbackOptions& options) {
  USE(options);
  TRACK_V8_FAST_API_CALL("crypto.cipher.setAutoPadding");
  CipherBase* cipher;
  ASSIGN_OR_RETURN_UNWRAP(&cipher, receiver, false);
  return cipher->SetAutoPadding(auto_padding);
}

bool CipherBase::Final(unsigned char* scratch,
                       size_t scratch_len,
                       int* out_len) {
  *out_len = 0;
  if (!ctx_) return false;
  const bool is_one_shot = (mode_flags_ & kModeOneShot) != 0;
  if (is_one_shot && !has_one_shot_update_) {
    ctx_.reset();
    return false;
  }

#ifdef OPENSSL_IS_BORINGSSL
  // BoringSSL doesn't verify the presence of the auth tag so do
  // it ourselves, see https://github.com/nodejs/node/issues/45874.
  if (kind_ == kDecipher && (mode_flags_ & kModeChaCha20Poly1305) != 0 &&
      auth_tag_state_ != kAuthTagSetByUser) {
    return false;
  }
#endif

  auto fetch_aead_tag = [&]() -> bool {
    CHECK_NE(auth_tag_len_, kNoAuthTagLength);
#if !defined(OPENSSL_IS_BORINGSSL)
    OSSL_PARAM params[2] = {
        OSSL_PARAM_octet_string(
            OSSL_CIPHER_PARAM_AEAD_TAG, auth_tag_, auth_tag_len_),
        OSSL_PARAM_END,
    };
    return EVP_CIPHER_CTX_get_params(ctx_.get(), params) == 1;
#elif defined(OPENSSL_IS_BORINGSSL)
    return ctx_.getAeadTag(auth_tag_len_,
                           reinterpret_cast<unsigned char*>(auth_tag_));
#else
#error "Unsupported crypto backend"
#endif
  };

  // In CCM mode, final() only checks whether authentication failed in update().
  // EVP_DecryptFinal_ex must not be called and will fail.
  bool ok;
  if (kind_ == kDecipher && (mode_flags_ & kModeCcm) != 0) {
    ok = auth_tag_state_ == kAuthTagSetByUser && has_one_shot_update_ &&
         !pending_auth_failed_;
  } else {
    const int block_size = block_size_;
    CHECK_GT(block_size, 0);
    if (block_size == 1) {
      // EVP_EncryptFinal_ex / EVP_DecryptFinal_ex pass outsize = 0 when
      // blocksize == 1 and never write to out_buf.
      unsigned char dummy = 0;
      int final_len = 0;
      ok = (kind_ == kCipher
                ? EVP_EncryptFinal_ex(ctx_.get(), &dummy, &final_len)
                : EVP_DecryptFinal_ex(ctx_.get(), &dummy, &final_len)) == 1;
      if (ok) {
        CHECK_EQ(final_len, 0);
        if (kind_ == kCipher && IsAuthenticatedMode()) {
          ok = fetch_aead_tag();
          if (ok) {
            auth_tag_state_ = kAuthTagComputed;
          }
        }
      }
    } else {
      MaybeStackBuffer<unsigned char, EVP_MAX_BLOCK_LENGTH> out_buf(block_size);
      auto cleanse_out_buf = OnScopeLeave([&] {
        OPENSSL_cleanse(out_buf.out(), out_buf.length());
      });
      int final_len = block_size;
      ok = (kind_ == kCipher
                ? EVP_EncryptFinal_ex(ctx_.get(), out_buf.out(), &final_len)
                : EVP_DecryptFinal_ex(
                      ctx_.get(), out_buf.out(), &final_len)) == 1;

      if (ok) {
        CHECK_GE(final_len, 0);
        CHECK_LE(static_cast<size_t>(final_len), out_buf.length());
        if (final_len > 0) {
          CHECK_LE(static_cast<size_t>(final_len), scratch_len);
          memcpy(scratch, out_buf.out(), final_len);
          *out_len = final_len;
        }

        if (kind_ == kCipher && IsAuthenticatedMode()) {
          ok = fetch_aead_tag();
          if (ok) {
            auth_tag_state_ = kAuthTagComputed;
          }
        }
      }
    }
  }

  ctx_.reset();
  return ok;
}

int32_t CipherBase::FinalToScratch() {
  Environment* env = this->env();
  if (ctx_ == nullptr) {
    HandleScope scope(env->isolate());
    THROW_ERR_CRYPTO_INVALID_STATE(env);
    return -1;
  }

  uint8_t* scratch =
      const_cast<uint8_t*>(env->cipher_scratch().GetNativeBuffer());
  int out_len = 0;

  // Check IsAuthenticatedMode() first, Final() destroys the EVP_CIPHER_CTX.
  const bool is_auth_mode = IsAuthenticatedMode();
  bool r = Final(scratch, Environment::kCipherScratchSize, &out_len);

  if (!r) {
    if (out_len > 0) {
      OPENSSL_cleanse(scratch, out_len);
    }
    auto clear_err = OnScopeLeave([] { ERR_clear_error(); });
    HandleScope scope(env->isolate());
    const char* msg = is_auth_mode
                          ? "Unsupported state or unable to authenticate data"
                          : "Unsupported state";
    ThrowCryptoError(env, ERR_peek_error(), msg);
    return -1;
  }

  return out_len;
}

void CipherBase::Final(const FunctionCallbackInfo<Value>& args) {
  CipherBase* cipher;
  ASSIGN_OR_RETURN_UNWRAP(&cipher, args.This());
  const int32_t out_len = cipher->FinalToScratch();
  if (out_len >= 0) {
    args.GetReturnValue().Set(out_len);
  }
}

int32_t CipherBase::FastFinal(Local<Object> receiver,
                              FastApiCallbackOptions& options) {
  USE(options);
  TRACK_V8_FAST_API_CALL("crypto.cipher.final");
  CipherBase* cipher;
  ASSIGN_OR_RETURN_UNWRAP(&cipher, receiver, -1);
  return cipher->FinalToScratch();
}

template <PublicKeyCipher::Cipher_t cipher>
bool PublicKeyCipher::Cipher(
    Environment* env,
    const EVPKeyPointer& pkey,
    int padding,
    const Digest& digest,
    const Digest& mgf1_digest,
    const ArrayBufferOrViewContents<unsigned char>& oaep_label,
    const ArrayBufferOrViewContents<unsigned char>& data,
    std::unique_ptr<BackingStore>* out) {
  auto label = oaep_label.ToByteSource();
  auto in = data.ToByteSource();

  const ncrypto::Cipher::CipherParams params{
      .padding = padding,
      .digest = digest,
      .mgf1_digest = mgf1_digest,
      .label = label,
  };

  auto buf = cipher(pkey, params, in);

  if (!buf) return false;

  if (buf.size() == 0) {
    *out = ArrayBuffer::NewBackingStore(env->isolate(), 0);
  } else {
    *out = ArrayBuffer::NewBackingStore(
        env->isolate(),
        buf.size(),
        BackingStoreInitializationMode::kUninitialized);
    memcpy((*out)->Data(), buf.get(), buf.size());
  }

  return true;
}

template <PublicKeyCipher::Operation operation,
          PublicKeyCipher::Cipher_t cipher>
void PublicKeyCipher::Cipher(const FunctionCallbackInfo<Value>& args) {
  MarkPopErrorOnReturn mark_pop_error_on_return;
  Environment* env = Environment::GetCurrent(args);

  unsigned int offset = 0;
  // TODO(panva): Use GetPrivateKeyFromJs() for private operations, then
  // remove allow_private_key_store and URL handling from
  // GetPublicOrPrivateKeyFromJs().
  auto data = KeyObjectData::GetPublicOrPrivateKeyFromJs(
      args, &offset, operation == PublicKeyCipher::kPrivate);
  if (!data) return;
  const auto& pkey = data.GetAsymmetricKey();
  if (!pkey) return;

  ArrayBufferOrViewContents<unsigned char> buf(args[offset]);
  if (!buf.CheckSizeInt32()) [[unlikely]] {
    return THROW_ERR_OUT_OF_RANGE(env, "buffer is too long");
  }
  uint32_t padding;
  if (!args[offset + 1]->Uint32Value(env->context()).To(&padding)) return;

  if (cipher == ncrypto::Cipher::decrypt &&
      operation == PublicKeyCipher::kPrivate && padding == RSA_PKCS1_PADDING) {
    EVPKeyCtxPointer ctx = pkey.newCtx();
    CHECK(ctx);

    if (!ctx.initForDecrypt()) {
      return ThrowCryptoError(env, ERR_get_error());
    }

    // RSA implicit rejection here is not supported by BoringSSL.
    if (!ctx.supportsRsaImplicitRejection()) [[unlikely]] {
      return THROW_ERR_INVALID_ARG_VALUE(
          env,
          "RSA_PKCS1_PADDING is no longer supported for private decryption");
    }
  }

  Digest digest;
  if (args[offset + 2]->IsString()) {
    Utf8Value oaep_str(env->isolate(), args[offset + 2]);
    digest = Digest::FromName(*oaep_str);
    if (!digest) return THROW_ERR_OSSL_EVP_INVALID_DIGEST(env);
  }

  ArrayBufferOrViewContents<unsigned char> oaep_label(
      !args[offset + 3]->IsUndefined() ? args[offset + 3] : Local<Value>());
  if (!oaep_label.CheckSizeInt32()) [[unlikely]] {
    return THROW_ERR_OUT_OF_RANGE(env, "oaepLabel is too big");
  }

  Digest mgf1_digest;
  if (args[offset + 4]->IsString()) {
    Utf8Value mgf1_str(env->isolate(), args[offset + 4]);
    mgf1_digest = Digest::FromName(*mgf1_str);
    if (!mgf1_digest) return THROW_ERR_OSSL_EVP_INVALID_DIGEST(env);
  }

  std::unique_ptr<BackingStore> out;
  if (!Cipher<cipher>(
          env, pkey, padding, digest, mgf1_digest, oaep_label, buf, &out)) {
    return ThrowCryptoError(env, ERR_get_error());
  }

  Local<ArrayBuffer> ab = ArrayBuffer::New(env->isolate(), std::move(out));
  args.GetReturnValue().Set(
      Buffer::New(env, ab, 0, ab->ByteLength()).FromMaybe(Local<Value>()));
}

}  // namespace crypto
}  // namespace node
