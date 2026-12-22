#ifndef SRC_GLOB_GLOB_AST_H_
#define SRC_GLOB_GLOB_AST_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "glob/glob_ascii.h"

namespace node::glob {

// UTF-16, because that is how patterns arrive from V8
using PatternString = std::u16string;
using PatternView = std::u16string_view;

struct CompileFlags {
  bool windows = false;
  bool nocase = false;
  // With nocase, fold case in magic segments only; literal segments keep
  // matching exactly (minimatch's nocaseMagicOnly, which fs.glob and
  // path.matchesGlob enable). Cleared for exclude patterns, see
  // ReadWalkArguments().
  bool nocase_magic_only = true;
  bool dot = false;
  bool match_base = false;
};

constexpr bool IsLineTerminator(uint32_t c) {
  return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029;
}

template <typename A, typename B>
bool UnitsEqual(std::basic_string_view<A> a, std::basic_string_view<B> b) {
  return std::ranges::equal(a, b, [](A x, B y) {
    return static_cast<uint32_t>(x) == static_cast<uint32_t>(y);
  });
}

template <typename Char>
bool StartsWithWindowsDrive(std::basic_string_view<Char> s) {
  return s.size() >= 2 && s[1] == ':' && IsAsciiLetter(s[0]);
}
template <typename Char>
bool IsWindowsDrive(std::basic_string_view<Char> s) {
  return s.size() == 2 && StartsWithWindowsDrive(s);
}

// The `UNC` portion of a long UNC root `//?/UNC/host/share` (/^unc$/i).
template <typename Char>
bool IsLongUnc(std::basic_string_view<Char> s) {
  return s.size() == 3 && AsciiLower(static_cast<uint32_t>(s[0])) == 'u' &&
         AsciiLower(static_cast<uint32_t>(s[1])) == 'n' &&
         AsciiLower(static_cast<uint32_t>(s[2])) == 'c';
}

// The index of the host in a row or split path that starts with a
// Windows UNC root: 2 for `//host/share`, and 4 for `//?/UNC/host/share`.
// Otherwise -1. `//?/c:` is not one. Host and share must be present and
// non-empty (GLOBSTAR is rejected by the PartMatcher overload).
template <typename Char>
ptrdiff_t UncHostIndex(const std::vector<std::basic_string<Char>>& p) {
  if (p.size() < 2 || !p[0].empty() || !p[1].empty()) return -1;
  const ptrdiff_t h =
      p.size() > 2 && !(p[2].size() == 1 && p[2][0] == static_cast<Char>('?'))
          ? 2
          : (p.size() > 3 && IsLongUnc(std::basic_string_view<Char>(p[3]))
                 ? 4
                 : -1);
  if (h == -1) return -1;
  if (static_cast<size_t>(h + 1) >= p.size()) return -1;
  if (p[h].empty() || p[h + 1].empty()) return -1;
  return h;
}

// On Windows, the index of the last root portion of a row, as MatchOne
// finds it: 0 for `c:/...`, 3 for `//?/c:/...` and `//host/share/...`,
// and 5 for `//?/UNC/host/share/...`. Otherwise -1.
template <typename Char>
ptrdiff_t RootIndex(const std::vector<std::basic_string<Char>>& row,
                    bool windows) {
  if (!windows) return -1;
  if (!row.empty() && IsWindowsDrive(std::basic_string_view<Char>(row[0]))) {
    return 0;
  }
  const bool unc_drive = row.size() > 3 && row[0].empty() && row[1].empty() &&
                         row[2].size() == 1 &&
                         row[2][0] == static_cast<Char>('?') &&
                         IsWindowsDrive(std::basic_string_view<Char>(row[3]));
  if (unc_drive) return 3;
  const ptrdiff_t h = UncHostIndex(row);
  return h == -1 ? -1 : h + 1;
}

// Caps on what one pattern may cost, inherited from minimatch
inline constexpr size_t kMaxPatternLength = 64 * 1024;
// Nesting depth for extglobs like `*(a|@(b|c))`
inline constexpr int kMaxExtglobRecursion = 2;
// Non-adjacent `**` parts one match may recurse through
inline constexpr int kMaxGlobstarRecursion = 200;
// How far, in number of braces, braces may expand
inline constexpr size_t kBraceExpansionMax = 100'000;
// How far, in length, braces may expand
inline constexpr size_t kBraceExpansionMaxLength = 4'000'000;
// At optimization level 2, bound the path portions that **/.. splits
// may add (independent of the pattern count).
inline constexpr size_t kMaxSplitCells = 1'000'000;
// Skip pairwise level-2 dedupe above this many rows (superseded later
// by linear dedupe, but matches minimatch 11.0.1).
inline constexpr size_t kMaxDedupeRows = 1000;
// Braces and extglobs are parsed by recursing once per level of nesting, so
// nesting deep enough to exhaust the C stack has to be refused up front:
// `@(` and `{,` cost two or three code units per level, which leaves room for
// thousands of levels under kMaxPatternLength. Minimatch has no such cap and
// simply throws RangeError once V8's stack runs out. Real patterns nest a
// handful of levels, and 256 keeps the parser under ~150 KB of stack even on
// the smallest worker thread stacks.
inline constexpr int kMaxNestingDepth = 256;

enum class CompileError {
  kNone,
  kPatternTooLong,
  kPatternTooDeep,
  kInvalidRegExp,
  kOptimizationTooLarge,
};

// One node of the per-segment extglob AST, ported from minimatch's AST
// class (ast.js)
struct SegmentNode {
  struct Part {
    // Exactly one of these is meaningful: `child` when non-null, else `text`.
    PatternString text;
    SegmentNode* child = nullptr;

    Part() = default;
    explicit Part(PatternString t) : text(std::move(t)) {}
    explicit Part(SegmentNode* c) : child(c) {}
    bool is_child() const { return child != nullptr; }
  };
  using Parts = std::vector<Part>;

  char type = 0;

  std::shared_ptr<Parts> parts = std::make_shared<Parts>();
  // Set when an extglob closed with no contents: `!()`, `@()`, ...
  bool empty_ext = false;

  // Tree links used by flatten and fill-negs
  SegmentNode* parent = nullptr;
  size_t parent_index = 0;

  bool is_extglob() const { return type != 0; }

  // isStart() / isEnd() from Minimatch's ast.js
  bool IsStart() const;
  bool IsEnd() const;

  // AST.toString()
  PatternString ToString() const;
};

struct SegmentTree {
  SegmentNode* root = nullptr;
  std::vector<std::unique_ptr<SegmentNode>> arena;
};

struct PathPart {
  enum class Kind : uint8_t { kGlobstar, kSegment };
  Kind kind = Kind::kSegment;
  PatternString source;
  SegmentTree segment;
};

struct ParsedPattern {
  struct Row {
    std::vector<PathPart> parts;
  };
  std::vector<Row> rows;
  bool empty = false;
};

}  // namespace node::glob

#endif  // SRC_GLOB_GLOB_AST_H_
