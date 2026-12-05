#ifndef SRC_COMPILE_CACHE_H_
#define SRC_COMPILE_CACHE_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include <cinttypes>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "v8.h"

namespace node {
class Environment;

#define CACHED_CODE_TYPES(V)                                                   \
  V(kCommonJS, 0)                                                              \
  V(kESM, 1)                                                                   \
  V(kStrippedTypeScript, 2)                                                    \
  V(kWasm, 3)

enum class CachedCodeType : uint8_t {
#define V(type, value) type = value,
  CACHED_CODE_TYPES(V)
#undef V
};

struct CompileCacheEntry {
  std::unique_ptr<v8::ScriptCompiler::CachedData> cache{nullptr};
  uint32_t cache_key;
  uint32_t code_hash;
  uint32_t code_size;

  std::string cache_filename;
  std::string source_filename;
  CachedCodeType type;
  bool refreshed = false;
  bool persisted = false;

  // Copy the cache into a new store for V8 to consume. Caller takes
  // ownership.
  v8::ScriptCompiler::CachedData* CopyCache() const;
  const char* type_name() const;
};

#define COMPILE_CACHE_STATUS(V)                                                \
  V(FAILED)          /* Failed to enable the cache */                          \
  V(ENABLED)         /* Was not enabled before, and now enabled. */            \
  V(ALREADY_ENABLED) /* Was already enabled. */                                \
  V(DISABLED)        /* Disabled by the environment or by V8 coverage. */

enum class CompileCacheEnableStatus : uint8_t {
#define V(status) status,
  COMPILE_CACHE_STATUS(V)
#undef V
};

struct CompileCacheEnableResult {
  CompileCacheEnableStatus status;
  std::string cache_directory;
  std::string message;  // Set in case of failure.
};

enum class EnableOption : uint8_t {
  DEFAULT = 0,
  PORTABLE = 1 << 0,
  // Only read existing cache entries: nothing is compiled into the in-memory
  // store for persisting, nothing is written to disk, and the cache directory
  // is not created if it does not exist.
  READ_ONLY = 1 << 1,
  // Keep the entries a program compiles in one pack file per entry point
  // instead of one file per module.
  PACKED = 1 << 2,
};

inline constexpr EnableOption operator|(EnableOption a, EnableOption b) {
  return static_cast<EnableOption>(static_cast<uint8_t>(a) |
                                   static_cast<uint8_t>(b));
}
inline constexpr bool HasOption(EnableOption value, EnableOption flag) {
  return (static_cast<uint8_t>(value) & static_cast<uint8_t>(flag)) != 0;
}

class CompileCacheHandler {
 public:
  explicit CompileCacheHandler(Environment* env);
  // With PORTABLE, the cache keys are computed from paths relative to
  // key_root, or to the cache directory when key_root is empty.
  CompileCacheEnableResult Enable(Environment* env,
                                  const std::string& dir,
                                  EnableOption option = EnableOption::DEFAULT,
                                  const std::string& key_root = std::string());

  void Persist();
  // Every entry holding a cache in the layout of a cache file, paired with
  // the name of the file Persist() would write it to.
  std::vector<std::pair<std::string, std::vector<char>>> SerializeEntries()
      const;

  CompileCacheEntry* GetOrInsert(v8::Local<v8::String> code,
                                 v8::Local<v8::String> filename,
                                 CachedCodeType type);
  CompileCacheEntry* GetOrInsert(const uint8_t* code,
                                 size_t code_size,
                                 v8::Local<v8::String> filename,
                                 CachedCodeType type);
  void MaybeSave(CompileCacheEntry* entry,
                 v8::Local<v8::Function> func,
                 bool rejected);
  void MaybeSave(CompileCacheEntry* entry,
                 v8::Local<v8::Module> mod,
                 bool rejected);
  void MaybeSave(CompileCacheEntry* entry,
                 v8::Local<v8::WasmModuleObject> mod,
                 bool rejected);
  void MaybeSave(CompileCacheEntry* entry, std::string_view transpiled);
  std::string_view cache_dir() { return compile_cache_dir_; }
  bool read_only() const { return read_only_; }

 private:
  void ReadCacheFile(CompileCacheEntry* entry);
  static std::vector<char> SerializeEntry(const CompileCacheEntry* entry);

  // Packed layout (NODE_COMPILE_CACHE_PACKED=1): the entries a program
  // compiled live in one pack per entry point (see SetPackPath()), read once
  // at the first lookup and rewritten on persist when many entries changed,
  // instead of one file opened per module. A few changed entries are written
  // as loose per-file entries, which lookups fall back to (see PersistPack()).
  struct PackedEntry {
    uint32_t code_size;
    uint32_t code_hash;
    uint32_t cache_size;
    uint32_t cache_hash;
    size_t offset;  // into pack_buf_
  };
  void LoadPack();
  bool ReadPackFile(const std::string& path,
                    std::unique_ptr<uint8_t[]>* out_buf,
                    std::unordered_map<uint32_t, PackedEntry>* out_index) const;
  bool ReadFromPack(CompileCacheEntry* entry);
  void ReleasePack();
  bool PersistPack();
  void SetPackPath(Environment* env);
  const std::string& pack_filename() const { return pack_path_; }
  bool packed_ = false;
  std::string pack_path_;
  bool pack_loaded_ = false;
  std::unique_ptr<uint8_t[]> pack_buf_;
  std::unordered_map<uint32_t, PackedEntry> pack_index_;
  std::unordered_set<uint32_t> loose_hits_;  // keys read from loose files

  template <typename T>
  void MaybeSaveImpl(CompileCacheEntry* entry,
                     v8::Local<T> func_or_mod,
                     bool rejected);

  template <typename... Args>
  inline void Debug(const char* format, Args&&... args) const;

  static constexpr size_t kMagicNumberOffset = 0;
  static constexpr size_t kCodeSizeOffset = 1;
  static constexpr size_t kCacheSizeOffset = 2;
  static constexpr size_t kCodeHashOffset = 3;
  static constexpr size_t kCacheHashOffset = 4;
  static constexpr size_t kHeaderCount = 5;

  v8::Isolate* isolate_ = nullptr;
  bool is_debug_ = false;

  std::string compile_cache_dir_;
  std::string normalized_key_root_;
  EnableOption portable_ = EnableOption::DEFAULT;
  bool read_only_ = false;
  std::unordered_map<uint32_t, std::unique_ptr<CompileCacheEntry>>
      compiler_cache_store_;
};
}  // namespace node

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#endif  // SRC_COMPILE_CACHE_H_
