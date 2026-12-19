// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/d8/mock-dom/css.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>

#include "absl/container/flat_hash_set.h"
#include "experimental/d8/mock-dom/isolate-data.h"
#include "include/v8-container.h"
#include "src/base/logging.h"
#include "src/base/small-vector.h"
#include "src/base/vector.h"

namespace v8 {
namespace mock_dom {

namespace {

// Global monotonic counter bumped on CSSOM stylesheet mutations and
// InvalidateAllStyles(). Kept global intentionally so cross-document
// constructed/adopted stylesheets also observe invalidation.
uint64_t g_style_epoch = 0;
uint64_t g_next_style_id = 0;

bool IsSpace(char c) { return IsHtmlSpace(c); }

std::string StripComments(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  size_t i = 0;
  while (i < text.size()) {
    if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '*') {
      size_t end = text.find("*/", i + 2);
      if (end == std::string_view::npos) break;
      i = end + 2;
      out.push_back(' ');
    } else {
      out.push_back(text[i++]);
    }
  }
  return out;
}

// Returns the index of the first character in |stops| at nesting depth 0 at
// or after |from|, skipping strings and bracketed groups; npos if none.
size_t FindTopLevel(std::string_view text, size_t from, std::string_view stops,
                    bool braces_nest = false) {
  int depth = 0;
  char quote = 0;
  for (size_t i = from; i < text.size(); ++i) {
    char c = text[i];
    if (quote) {
      if (c == '\\') {
        ++i;
      } else if (c == quote) {
        quote = 0;
      }
      continue;
    }
    if (depth == 0 && stops.find(c) != std::string_view::npos) return i;
    if (c == '"' || c == '\'') {
      quote = c;
    } else if (c == '(' || c == '[' || (braces_nest && c == '{')) {
      ++depth;
    } else if ((c == ')' || c == ']' || (braces_nest && c == '}')) &&
               depth > 0) {
      --depth;
    }
  }
  return std::string_view::npos;
}

// Given the index of a '{', returns the index of the matching '}' (or the
// end of the text).
size_t MatchingBrace(std::string_view text, size_t open) {
  int depth = 0;
  char quote = 0;
  for (size_t i = open; i < text.size(); ++i) {
    char c = text[i];
    if (quote) {
      if (c == '\\') {
        ++i;
      } else if (c == quote) {
        quote = 0;
      }
    } else if (c == '"' || c == '\'') {
      quote = c;
    } else if (c == '{') {
      ++depth;
    } else if (c == '}' && --depth == 0) {
      return i;
    }
  }
  return text.size();
}

// Splits a property value on whitespace, keeping functions and strings
// together.
std::vector<std::string> Tokens(std::string_view value) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < value.size()) {
    while (i < value.size() && IsSpace(value[i])) ++i;
    if (i >= value.size()) break;
    size_t end = FindTopLevel(value, i, " \t\n\r\f");
    if (end == std::string_view::npos) end = value.size();
    out.emplace_back(value.substr(i, end - i));
    i = end;
  }
  return out;
}

// --- Lengths -----------------------------------------------------------------

class LengthParser {
 public:
  LengthParser(std::string_view text, double percent_base, double font_size,
               Viewport viewport)
      : text_(text),
        percent_base_(percent_base),
        font_size_(font_size),
        viewport_(viewport) {}

  std::optional<double> Parse() {
    double value = Sum();
    Skip();
    if (!ok_ || pos_ != text_.size() || std::isnan(value)) return std::nullopt;
    return value;
  }

 private:
  void Skip() {
    while (pos_ < text_.size() && IsSpace(text_[pos_])) ++pos_;
  }
  bool Eat(char c) {
    Skip();
    if (pos_ < text_.size() && text_[pos_] == c) {
      ++pos_;
      return true;
    }
    return false;
  }

  double Sum() {
    double value = Product();
    while (ok_) {
      Skip();
      if (pos_ >= text_.size()) break;
      char op = text_[pos_];
      if (op != '+' && op != '-') break;
      ++pos_;
      double rhs = Product();
      value = op == '+' ? value + rhs : value - rhs;
    }
    return value;
  }

  double Product() {
    double value = Atom();
    while (ok_) {
      Skip();
      if (pos_ >= text_.size()) break;
      char op = text_[pos_];
      if (op != '*' && op != '/') break;
      ++pos_;
      double rhs = Atom();
      value = op == '*' ? value * rhs : value / rhs;
    }
    return value;
  }

  double Atom() {
    Skip();
    if (pos_ >= text_.size()) return Fail();
    if (Eat('(')) {
      double value = Sum();
      if (!Eat(')')) return Fail();
      return value;
    }
    char c = text_[pos_];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
      size_t start = pos_;
      while (pos_ < text_.size() && text_[pos_] != '(' &&
             !IsSpace(text_[pos_]) && text_[pos_] != ')' &&
             text_[pos_] != ',') {
        ++pos_;
      }
      std::string name = AsciiLower(text_.substr(start, pos_ - start));
      if (!Eat('(')) return Fail();  // a keyword such as auto
      std::vector<double> args;
      do {
        args.push_back(Sum());
      } while (ok_ && Eat(','));
      if (!Eat(')')) return Fail();
      if (name == "calc" && args.size() == 1) return args[0];
      if (name == "min") return *std::min_element(args.begin(), args.end());
      if (name == "max") return *std::max_element(args.begin(), args.end());
      if (name == "clamp" && args.size() == 3) {
        return std::max(args[0], std::min(args[1], args[2]));
      }
      return Fail();
    }
    const char* begin = text_.data() + pos_;
    std::string number_text(text_.substr(pos_));
    char* end = nullptr;
    double number = std::strtod(number_text.c_str(), &end);
    size_t consumed = end - number_text.c_str();
    if (consumed == 0) return Fail();
    // "1e" in "1em" must not be read as an exponent.
    if (consumed > 0 &&
        (begin[consumed - 1] == 'e' || begin[consumed - 1] == 'E')) {
      --consumed;
    }
    pos_ += consumed;
    size_t unit_start = pos_;
    while (pos_ < text_.size() &&
           ((text_[pos_] >= 'a' && text_[pos_] <= 'z') ||
            (text_[pos_] >= 'A' && text_[pos_] <= 'Z') || text_[pos_] == '%')) {
      ++pos_;
    }
    std::string unit = AsciiLower(text_.substr(unit_start, pos_ - unit_start));
    double vw = viewport_.width;
    double vh = viewport_.height;
    if (unit.empty() || unit == "px") return number;
    if (unit == "%") {
      if (std::isnan(percent_base_)) return Fail();
      return number * percent_base_ / 100;
    }
    if (unit == "em") return number * font_size_;
    if (unit == "rem") return number * 16;
    if (unit == "ch" || unit == "ex") return number * font_size_ * 0.5;
    if (unit == "vw" || unit == "dvw" || unit == "svw" || unit == "lvw") {
      return number * vw / 100;
    }
    if (unit == "vh" || unit == "dvh" || unit == "svh" || unit == "lvh") {
      return number * vh / 100;
    }
    if (unit == "vmin") return number * std::min(vw, vh) / 100;
    if (unit == "vmax") return number * std::max(vw, vh) / 100;
    if (unit == "pt") return number * 96 / 72;
    if (unit == "pc") return number * 16;
    if (unit == "in") return number * 96;
    if (unit == "cm") return number * 96 / 2.54;
    if (unit == "mm") return number * 96 / 25.4;
    return Fail();
  }

  double Fail() {
    ok_ = false;
    return 0;
  }

  std::string_view text_;
  double percent_base_;
  double font_size_;
  Viewport viewport_;
  size_t pos_ = 0;
  bool ok_ = true;
};

bool LooksLikeLength(std::string_view token) {
  if (token.empty()) return false;
  char c = token[0];
  return (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '+' ||
         token.substr(0, 5) == "calc(" || token.substr(0, 4) == "var(";
}

// --- Declarations ------------------------------------------------------------

bool IsInheritedName(std::string_view name) {
  if (name.substr(0, 2) == "--") return true;
  if (name.substr(0, 5) == "font-" || name == "font") return true;
  if (name.substr(0, 5) == "text-") {
    return name != "text-decoration" && name != "text-overflow";
  }
  if (name.substr(0, 10) == "list-style") return true;
  if (name.substr(0, 6) == "stroke" || name.substr(0, 4) == "fill") return true;
  static const char* const kInherited[] = {
      "color",          "line-height",  "letter-spacing",  "word-spacing",
      "white-space",    "visibility",   "cursor",          "direction",
      "pointer-events", "tab-size",     "word-break",      "overflow-wrap",
      "word-wrap",      "writing-mode", "border-collapse", "quotes",
      "hyphens",        "caret-color"};
  for (const char* inherited : kInherited) {
    if (name == inherited) return true;
  }
  return false;
}

bool IsCustomProperty(const AtomicString& name) {
  return name.length() >= 2 && name.impl()->at(0) == '-' &&
         name.impl()->at(1) == '-';
}

// Pre-interned CSS property atoms used during cascade and layout so hot paths
// avoid repeated global atom-table lookups.
struct PropertyAtoms {
  AtomicString font_size{"font-size"};
  AtomicString line_height{"line-height"};
  AtomicString font_family{"font-family"};
  AtomicString white_space{"white-space"};
  AtomicString position{"position"};
  AtomicString overflow_x{"overflow-x"};
  AtomicString overflow_y{"overflow-y"};
  AtomicString box_sizing{"box-sizing"};
  AtomicString flex_direction{"flex-direction"};
  AtomicString flex_wrap{"flex-wrap"};
  AtomicString align_items{"align-items"};
  AtomicString flex_grow{"flex-grow"};
  AtomicString flex_shrink{"flex-shrink"};
  AtomicString display{"display"};
  AtomicString css_float{"float"};
  AtomicString style{"style"};
  AtomicString media{"media"};
  AtomicString rel{"rel"};
  AtomicString length_names[static_cast<int>(LengthId::kCount)] = {
#define V(Name, css) AtomicString(css),
      MOCK_DOM_LENGTH_PROPERTIES(V)
#undef V
  };
  absl::flat_hash_map<AtomicString, LengthId, AtomicString::Hash> length_map;

  PropertyAtoms() {
    for (int i = 0; i < static_cast<int>(LengthId::kCount); ++i) {
      length_map.emplace(length_names[i], static_cast<LengthId>(i));
    }
  }
};

const PropertyAtoms& Atoms() {
  static const PropertyAtoms* atoms = new PropertyAtoms();
  return *atoms;
}

LengthId LengthIdFor(const AtomicString& name) {
  const auto& map = Atoms().length_map;
  auto it = map.find(name);
  return it == map.end() ? LengthId::kCount : it->second;
}

bool IsCssWideKeyword(std::string_view value) {
  return value == "inherit" || value == "initial" || value == "unset" ||
         value == "revert";
}

void PushAtom(std::vector<CSSDeclaration>* out, AtomicString atom,
              std::string_view name, std::string_view value, bool important) {
  bool is_custom = name.size() >= 2 && name[0] == '-' && name[1] == '-';
  // Exclude custom properties (tracked separately via is_custom) and font-size
  // (inherited as a computed number in ComputeDerived, not via inherited_).
  bool is_inherited =
      !is_custom && name != "font-size" && IsInheritedName(name);
  bool has_var = value.find("var(") != std::string_view::npos;
  bool is_css_wide = IsCssWideKeyword(value);
  LengthId length_id = is_custom ? LengthId::kCount : LengthIdFor(atom);
  out->push_back({std::move(atom), std::string(value), important, is_inherited,
                  is_custom, has_var, is_css_wide, length_id});
}

void Push(std::vector<CSSDeclaration>* out, std::string_view name,
          std::string_view value, bool important) {
  PushAtom(out, AtomicString(name), name, value, important);
}

void ExpandSides(std::vector<CSSDeclaration>* out, const char* const names[4],
                 const std::vector<std::string>& t, bool important) {
  if (t.empty() || t.size() > 4) return;
  const std::string& top = t[0];
  const std::string& right = t.size() > 1 ? t[1] : top;
  const std::string& bottom = t.size() > 2 ? t[2] : top;
  const std::string& left = t.size() > 3 ? t[3] : right;
  Push(out, names[0], top, important);
  Push(out, names[1], right, important);
  Push(out, names[2], bottom, important);
  Push(out, names[3], left, important);
}

std::string BorderWidthOf(const std::vector<std::string>& tokens) {
  bool has_style = false;
  for (const std::string& token : tokens) {
    if (token == "none" || token == "hidden") return "0px";
    if (token == "thin") return "1px";
    if (token == "medium") return "3px";
    if (token == "thick") return "5px";
    if (LooksLikeLength(token)) return token;
    if (token == "solid" || token == "dashed" || token == "dotted" ||
        token == "double" || token == "groove" || token == "ridge" ||
        token == "inset" || token == "outset") {
      has_style = true;
    }
  }
  return has_style ? "3px" : "";
}

void Expand(std::vector<CSSDeclaration>* out, const std::string& name,
            const std::string& value, bool important) {
  static const char* const kMargin[] = {"margin-top", "margin-right",
                                        "margin-bottom", "margin-left"};
  static const char* const kPadding[] = {"padding-top", "padding-right",
                                         "padding-bottom", "padding-left"};
  static const char* const kInset[] = {"top", "right", "bottom", "left"};
  static const char* const kBorderWidth[] = {
      "border-top-width", "border-right-width", "border-bottom-width",
      "border-left-width"};
  Push(out, name, value, important);
  if (value.empty()) return;
  if (name == "margin") {
    ExpandSides(out, kMargin, Tokens(value), important);
  } else if (name == "padding") {
    ExpandSides(out, kPadding, Tokens(value), important);
  } else if (name == "inset") {
    ExpandSides(out, kInset, Tokens(value), important);
  } else if (name == "border-width") {
    ExpandSides(out, kBorderWidth, Tokens(value), important);
  } else if (name == "border" || name == "border-style") {
    std::string width = BorderWidthOf(Tokens(value));
    if (!width.empty()) {
      for (const char* side : kBorderWidth) Push(out, side, width, important);
    }
  } else if (name == "border-top" || name == "border-right" ||
             name == "border-bottom" || name == "border-left") {
    std::string width = BorderWidthOf(Tokens(value));
    if (!width.empty()) Push(out, name + "-width", width, important);
  } else if (name == "margin-inline" || name == "padding-inline") {
    std::vector<std::string> t = Tokens(value);
    if (t.empty()) return;
    std::string base = name.substr(0, name.find('-'));
    Push(out, base + "-left", t[0], important);
    Push(out, base + "-right", t.size() > 1 ? t[1] : t[0], important);
  } else if (name == "margin-block" || name == "padding-block") {
    std::vector<std::string> t = Tokens(value);
    if (t.empty()) return;
    std::string base = name.substr(0, name.find('-'));
    Push(out, base + "-top", t[0], important);
    Push(out, base + "-bottom", t.size() > 1 ? t[1] : t[0], important);
  } else if (name == "margin-inline-start" || name == "padding-inline-start") {
    Push(out, name.substr(0, name.find('-')) + "-left", value, important);
  } else if (name == "margin-inline-end" || name == "padding-inline-end") {
    Push(out, name.substr(0, name.find('-')) + "-right", value, important);
  } else if (name == "margin-block-start" || name == "padding-block-start") {
    Push(out, name.substr(0, name.find('-')) + "-top", value, important);
  } else if (name == "margin-block-end" || name == "padding-block-end") {
    Push(out, name.substr(0, name.find('-')) + "-bottom", value, important);
  } else if (name == "inline-size") {
    Push(out, "width", value, important);
  } else if (name == "block-size") {
    Push(out, "height", value, important);
  } else if (name == "overflow") {
    std::vector<std::string> t = Tokens(value);
    if (t.empty()) return;
    Push(out, "overflow-x", t[0], important);
    Push(out, "overflow-y", t.size() > 1 ? t[1] : t[0], important);
  } else if (name == "gap") {
    std::vector<std::string> t = Tokens(value);
    if (t.empty()) return;
    Push(out, "row-gap", t[0], important);
    Push(out, "column-gap", t.size() > 1 ? t[1] : t[0], important);
  } else if (name == "flex-flow") {
    for (const std::string& token : Tokens(value)) {
      bool is_wrap = token.find("wrap") != std::string::npos;
      Push(out, is_wrap ? "flex-wrap" : "flex-direction", token, important);
    }
  } else if (name == "flex") {
    std::string grow = "1", shrink = "1", basis = "0px";
    if (value == "none") {
      grow = "0";
      shrink = "0";
      basis = "auto";
    } else if (value == "auto") {
      basis = "auto";
    } else if (value == "initial") {
      grow = "0";
      basis = "auto";
    } else {
      int numbers = 0;
      for (const std::string& token : Tokens(value)) {
        char* end = nullptr;
        std::strtod(token.c_str(), &end);
        bool unitless = end != token.c_str() && *end == '\0';
        if (unitless && numbers == 0) {
          grow = token;
          ++numbers;
        } else if (unitless && numbers == 1) {
          shrink = token;
          ++numbers;
        } else {
          basis = token;
        }
      }
    }
    Push(out, "flex-grow", grow, important);
    Push(out, "flex-shrink", shrink, important);
    Push(out, "flex-basis", basis, important);
  } else if (name == "font") {
    std::vector<std::string> t = Tokens(value);
    for (size_t i = 0; i < t.size(); ++i) {
      if (!LooksLikeLength(t[i])) continue;
      // The first numeric token that is not a weight is "size[/line-height]".
      char* end = nullptr;
      std::strtod(t[i].c_str(), &end);
      if (*end == '\0') continue;  // font-weight such as 400
      size_t slash = t[i].find('/');
      Push(out, "font-size", t[i].substr(0, slash), important);
      if (slash != std::string::npos) {
        Push(out, "line-height", t[i].substr(slash + 1), important);
      }
      std::string family;
      for (size_t k = i + 1; k < t.size(); ++k) {
        if (!family.empty()) family.push_back(' ');
        family += t[k];
      }
      if (!family.empty()) Push(out, "font-family", family, important);
      break;
    }
  }
}

}  // namespace

void ParseDeclarations(std::string_view text,
                       std::vector<CSSDeclaration>* out) {
  size_t i = 0;
  while (i < text.size()) {
    size_t end = FindTopLevel(text, i, ";", true);
    if (end == std::string_view::npos) end = text.size();
    std::string_view declaration = text.substr(i, end - i);
    i = end + 1;
    size_t colon = declaration.find(':');
    if (colon == std::string_view::npos) continue;
    std::string_view name = StripHtmlSpace(declaration.substr(0, colon));
    std::string_view value = StripHtmlSpace(declaration.substr(colon + 1));
    // Nested rules and other things that are not declarations.
    if (name.empty() || value.empty() ||
        name.find_first_of("{}&. \n") != std::string_view::npos) {
      continue;
    }
    bool important = false;
    size_t bang = value.rfind('!');
    if (bang != std::string_view::npos &&
        EqualsIgnoringAsciiCase(StripHtmlSpace(value.substr(bang + 1)),
                                "important")) {
      important = true;
      value = StripHtmlSpace(value.substr(0, bang));
    }
    if (name.substr(0, 2) == "--") {
      PushAtom(out, AtomicString::FromUtf8(name), name, value, important);
    } else {
      Expand(out, AsciiLower(name), std::string(value), important);
    }
  }
}

std::optional<double> ParseCSSLength(std::string_view text, double percent_base,
                                     double font_size, Viewport viewport) {
  std::string_view trimmed = StripHtmlSpace(text);
  if (trimmed.empty()) return std::nullopt;
  return LengthParser(trimmed, percent_base, font_size, viewport).Parse();
}

// --- Media queries -----------------------------------------------------------

// Evaluates the width/height range and preference features that pages
// commonly query; anything else does not match.
bool EvaluateMediaQuery(std::string query, const Window* window) {
  query = AsciiLower(query);
  double width = window ? window->inner_width : 800;
  double height = window ? window->inner_height : 600;
  auto evaluate_feature = [&](std::string_view feature) -> bool {
    feature = StripHtmlSpace(feature);
    if (feature.empty() || feature == "all" || feature == "screen") return true;
    if (feature == "print" || feature == "speech") return false;
    if (feature.front() == '(' && feature.back() == ')') {
      feature = feature.substr(1, feature.size() - 2);
    }
    size_t colon = feature.find(':');
    std::string_view name = StripHtmlSpace(feature.substr(0, colon));
    std::string value(colon == std::string_view::npos
                          ? std::string_view()
                          : StripHtmlSpace(feature.substr(colon + 1)));
    double number =
        ParseCSSLength(value, 0, 16, Viewport::Of(window)).value_or(0);
    if (name == "min-width") return width >= number;
    if (name == "max-width") return width <= number;
    if (name == "min-height") return height >= number;
    if (name == "max-height") return height <= number;
    if (name == "orientation") {
      return value == (width >= height ? "landscape" : "portrait");
    }
    if (name == "prefers-color-scheme") return value == "light";
    if (name == "prefers-reduced-motion") return value == "no-preference";
    if (name == "hover" || name == "any-hover") return value == "hover";
    if (name == "pointer" || name == "any-pointer") return value == "fine";
    return false;
  };
  // "a and b, c": any comma-separated alternative with all parts true.
  size_t start = 0;
  while (start <= query.size()) {
    size_t comma = query.find(',', start);
    if (comma == std::string::npos) comma = query.size();
    std::string alternative = query.substr(start, comma - start);
    bool all = true;
    size_t i = 0;
    while (i <= alternative.size()) {
      size_t next = alternative.find(" and ", i);
      if (next == std::string::npos) next = alternative.size();
      std::string_view part(alternative.data() + i, next - i);
      part = StripHtmlSpace(part);
      if (part.substr(0, 5) == "only ") part = part.substr(5);
      bool negate = part.substr(0, 4) == "not ";
      if (negate) part = part.substr(4);
      if (evaluate_feature(part) == negate) all = false;
      i = next + 5;
    }
    if (all) return true;
    start = comma + 1;
  }
  return false;
}

// --- Stylesheets -------------------------------------------------------------

namespace {

using Simple = SelectorList::Simple;

uint32_t Specificity(const SelectorList::Complex& complex);

uint32_t MaxSpecificity(const SelectorList& list) {
  uint32_t best = 0;
  for (const SelectorList::Complex& complex : list.selectors()) {
    best = std::max(best, Specificity(complex));
  }
  return best;
}

uint32_t Specificity(const SelectorList::Complex& complex) {
  uint32_t total = 0;
  for (const SelectorList::Compound& compound : complex.compounds) {
    for (const Simple& simple : compound.simples) {
      switch (simple.kind) {
        case Simple::kId:
          total += 1 << 16;
          break;
        case Simple::kClass:
        case Simple::kAttribute:
          total += 1 << 8;
          break;
        case Simple::kTag:
          total += 1;
          break;
        case Simple::kUniversal:
          break;
        case Simple::kPseudo:
          if (simple.list &&
              simple.pseudo != SelectorList::PseudoClass::kHost) {
            total += MaxSpecificity(*simple.list);
          } else {
            total += 1 << 8;
            if (simple.list) total += MaxSpecificity(*simple.list);
          }
          break;
      }
    }
  }
  return total;
}

}  // namespace

std::shared_ptr<StyleSheetContents> StyleSheetContents::Parse(
    std::string_view text, const Window* window) {
  auto contents = std::make_shared<StyleSheetContents>();
  contents->AddRules(StripComments(text), window);
  return contents;
}

void StyleSheetContents::AddRules(std::string_view text, const Window* window) {
  size_t i = 0;
  const size_t n = text.size();
  uint32_t order = static_cast<uint32_t>(rules.size());
  while (i < n) {
    while (i < n && IsSpace(text[i])) ++i;
    if (i >= n) break;
    size_t brace = FindTopLevel(text, i, "{;");
    if (brace == std::string_view::npos) break;
    if (text[brace] == ';') {
      // @charset, @import and friends. Imported sheets are not loaded.
      i = brace + 1;
      continue;
    }
    size_t close = MatchingBrace(text, brace);
    std::string_view prelude = StripHtmlSpace(text.substr(i, brace - i));
    std::string_view body = text.substr(brace + 1, close - brace - 1);
    i = close + 1;
    if (!prelude.empty() && prelude[0] == '@') {
      size_t name_end = prelude.find_first_of(" \t\n\r\f(");
      std::string name = AsciiLower(prelude.substr(1, name_end - 1));
      std::string_view condition = name_end == std::string_view::npos
                                       ? std::string_view()
                                       : prelude.substr(name_end);
      if (name == "media") {
        if (EvaluateMediaQuery(std::string(condition), window)) {
          AddRules(body, window);
        }
      } else if (name == "layer" || name == "supports") {
        AddRules(body, window);
      }
      order = static_cast<uint32_t>(rules.size());
      continue;
    }
    std::string error;
    std::shared_ptr<SelectorList> selectors =
        SelectorList::Parse(prelude, &error);
    // As in CSS, a rule with a selector that does not parse is dropped.
    if (!selectors) continue;
    auto rule = std::make_unique<StyleRule>();
    rule->selectors = selectors;
    ParseDeclarations(body, &rule->declarations);
    if (rule->declarations.empty()) continue;
    const StyleRule* rule_ptr = rule.get();
    rules.push_back(std::move(rule));
    ++order;
    const auto& complexes = selectors->selectors();
    for (uint32_t c = 0; c < complexes.size(); ++c) {
      Entry entry{rule_ptr, c, Specificity(complexes[c]), order};
      const SelectorList::Compound& last = complexes[c].compounds.back();
      const Simple* id = nullptr;
      const Simple* cls = nullptr;
      const Simple* tag = nullptr;
      bool is_host = false;
      for (const Simple& simple : last.simples) {
        if (simple.kind == Simple::kId) id = &simple;
        if (simple.kind == Simple::kClass && !cls) cls = &simple;
        if (simple.kind == Simple::kTag) tag = &simple;
        if (simple.kind == Simple::kPseudo &&
            simple.pseudo == SelectorList::PseudoClass::kHost) {
          is_host = true;
        }
      }
      if (is_host) {
        host.push_back(entry);
      } else if (id) {
        by_id[id->name].push_back(entry);
      } else if (cls) {
        by_class[cls->name].push_back(entry);
      } else if (tag) {
        by_tag[tag->lower_name].push_back(entry);
        if (tag->name != tag->lower_name) by_tag[tag->name].push_back(entry);
      } else {
        universal.push_back(entry);
      }
    }
  }
}

void CSSStyleSheet::DidChange() {
  contents_.reset();
  ++g_style_epoch;
}

void CSSStyleSheet::SetText(std::string_view raw) {
  rule_texts_.clear();
  std::string text = StripComments(raw);
  size_t i = 0;
  while (i < text.size()) {
    while (i < text.size() && IsSpace(text[i])) ++i;
    if (i >= text.size()) break;
    size_t brace = FindTopLevel(text, i, "{;");
    if (brace == std::string::npos) break;
    size_t end = text[brace] == ';' ? brace : MatchingBrace(text, brace);
    end = std::min(end + 1, text.size());
    rule_texts_.emplace_back(text.substr(i, end - i));
    i = end;
  }
  DidChange();
}

bool CSSStyleSheet::InsertRule(const std::string& rule, size_t index) {
  if (index > rule_texts_.size()) return false;
  rule_texts_.insert(rule_texts_.begin() + index, rule);
  DidChange();
  return true;
}

bool CSSStyleSheet::DeleteRule(size_t index) {
  if (index >= rule_texts_.size()) return false;
  rule_texts_.erase(rule_texts_.begin() + index);
  DidChange();
  return true;
}

std::shared_ptr<StyleSheetContents> CSSStyleSheet::Contents(
    const Window* window) {
  if (!contents_) {
    std::string text;
    for (const std::string& rule : rule_texts_) {
      text += rule;
      text.push_back('\n');
    }
    contents_ = StyleSheetContents::Parse(text, window);
  }
  return contents_;
}

namespace {

enum class SheetEpochPolicy {
  // Outside the cascade (e.g. JS `style.sheet`), let replacing an existing
  // sheet bump g_style_epoch so cached styles/scopes observe the change.
  kBumpOnReplace,
  // Inside RuleSetFor()/ComputedStyleFor(), never mutate g_style_epoch mid-pass
  // (which would cause a subsequent ComputedStyleFor() in the same LayoutPass
  // to clear data->styles and free live ancestor ComputedStyle pointers).
  // InvalidateAllStyles() already bumped g_style_epoch at mutation time, and
  // ScopeRuleSet::sheets retains prior StyleSheetContents via shared_ptr.
  kPreserve,
};

CSSStyleSheet* SheetOfInternal(Isolate* isolate, Element* element,
                               SheetEpochPolicy epoch_policy) {
  bool is_style = element->HasTag("style");
  if (!is_style) {
    if (!element->HasTag("link")) return nullptr;
    const AtomicString& rel_value = element->GetAttribute(Atoms().rel);
    ElementRareData* rare = element->rare_data();
    if (rel_value.is_null() || !rare || rare->link_sheet_text.is_null() ||
        AsciiLower(rel_value.ToUtf8()).find("stylesheet") ==
            std::string::npos) {
      return nullptr;
    }
  }
  ElementRareData* rare = element->EnsureRareData(isolate);
  CSSStyleSheet* sheet = static_cast<CSSStyleSheet*>(rare->sheet.Get());
  bool is_new = false;
  if (!sheet) {
    sheet = MakeGarbageCollected<CSSStyleSheet>(isolate, element);
    rare->sheet = sheet;
    rare->sheet_source_dirty = true;
    is_new = true;
  } else if (!rare->sheet_source_dirty) {
    // Only reparse when DOM mutations marked the source dirty; this avoids
    // reallocating/comparing TextContent() for multi-text-node <style> elements
    // and still lets resetting textContent/data overwrite CSSOM insertRule().
    return sheet;
  }
  String source = is_style ? element->TextContent() : rare->link_sheet_text;
  if (is_new || epoch_policy == SheetEpochPolicy::kPreserve) {
    uint64_t epoch = g_style_epoch;
    sheet->SetText(source.ToUtf8());
    g_style_epoch = epoch;
  } else {
    sheet->SetText(source.ToUtf8());
  }
  rare->sheet_source_dirty = false;
  return sheet;
}

}  // namespace

CSSStyleSheet* SheetOf(Isolate* isolate, Element* element) {
  return SheetOfInternal(isolate, element, SheetEpochPolicy::kBumpOnReplace);
}

uint64_t StyleKey(const Document* document) {
  return document->layout_key() + g_style_epoch;
}

uint64_t StyleEpoch() { return g_style_epoch; }

// --- The cascade -------------------------------------------------------------

namespace {

const char kUserAgentSheet[] = R"css(
html, body, div, p, h1, h2, h3, h4, h5, h6, ul, ol, menu, dl, dt, dd, pre,
address, article, aside, footer, header, hgroup, main, nav, section, form,
fieldset, figcaption, figure, details, summary, center, search, optgroup,
legend, blockquote, hr, caption, dialog, option, li { display: block }
table { display: table }
thead, tbody, tfoot { display: table-row-group }
tr { display: table-row }
td, th { display: table-cell; padding: 1px }
head, script, style, template, title, meta, link, noscript, datalist, base,
[hidden], input[type=hidden], dialog:not([open]) { display: none }
slot { display: contents }
button, input, select, textarea, img, canvas, iframe, video, meter, progress
  { display: inline-block }
body { margin: 8px }
p, dl { margin-top: 1em; margin-bottom: 1em }
h1 { font-size: 2em; margin-top: 0.67em; margin-bottom: 0.67em }
h2 { font-size: 1.5em; margin-top: 0.83em; margin-bottom: 0.83em }
h3 { font-size: 1.17em; margin-top: 1em; margin-bottom: 1em }
h4 { margin-top: 1.33em; margin-bottom: 1.33em }
h5 { font-size: 0.83em; margin-top: 1.67em; margin-bottom: 1.67em }
h6 { font-size: 0.67em; margin-top: 2.33em; margin-bottom: 2.33em }
ul, ol, menu { margin-top: 1em; margin-bottom: 1em; padding-left: 40px }
blockquote, figure { margin: 1em 40px }
dd { margin-left: 40px }
pre { white-space: pre; margin: 1em 0; font-family: monospace; font-size: 13px }
code, kbd, samp, tt { font-family: monospace; font-size: 13px }
hr { border-width: 1px; margin-top: 0.5em; margin-bottom: 0.5em }
fieldset { margin: 0 2px; padding: 0.35em 0.75em 0.625em; border-width: 2px }
input, textarea, select, button { font-size: 13.3333px }
input { width: 147px; height: 15px; padding: 1px 2px; border-width: 2px }
input[type=checkbox], input[type=radio] { width: 13px; height: 13px;
  margin: 3px 3px 3px 4px; padding: 0; border-width: 0 }
input[type=button], input[type=submit], input[type=reset] { width: auto;
  height: auto; padding: 1px 6px }
button { padding: 1px 6px; border-width: 2px }
textarea { width: 157px; height: 30px; padding: 2px; border-width: 1px;
  font-family: monospace; white-space: pre-wrap }
select { height: 19px; border-width: 1px }
iframe { border-width: 2px }
)css";

const StyleSheetContents& UserAgentSheet() {
  static std::shared_ptr<StyleSheetContents>* sheet =
      new std::shared_ptr<StyleSheetContents>(
          StyleSheetContents::Parse(kUserAgentSheet, nullptr));
  return **sheet;
}

// Packs cascade sort order below the 4-bit tier at bits 60..63:
//   bits 36..59 (24 bits): specificity
//   bits 20..35 (16 bits): sheet_index (up to 65,535 sheets per scope)
//   bits  0..19 (20 bits): rule order (up to 1,048,575 rules per sheet)
uint64_t MakeRuleSortKey(uint32_t specificity, uint64_t sheet_index,
                         uint32_t order) {
  DCHECK_LT(sheet_index, uint64_t{1} << 16);
  DCHECK_LT(order, uint32_t{1} << 20);
  return (static_cast<uint64_t>(specificity & 0xFFFFFF) << 36) |
         ((sheet_index & 0xFFFF) << 20) | (order & 0xFFFFF);
}

// Merged rule index for all stylesheets in one tree scope (a document or a
// shadow root). Merging avoids looping over hundreds of individual <style>
// elements per element during style resolution.
struct ScopeRuleSet {
  struct Entry {
    const StyleRule* rule;
    uint32_t complex;
    uint64_t sort_key;  // MakeRuleSortKey(specificity, sheet_index, order)
  };
  using Bucket = std::vector<Entry>;
  using BucketMap =
      absl::flat_hash_map<AtomicString, Bucket, AtomicString::Hash>;

  // Keeps all StyleSheetContents (and their StyleRule/declaration strings)
  // alive for as long as this rule set exists.
  std::vector<std::shared_ptr<StyleSheetContents>> sheets;
  // Fast path when a scope has only one sheet: query sheets[0] directly
  // without copying its buckets.
  const StyleSheetContents* single_sheet = nullptr;
  BucketMap by_id;
  BucketMap by_class;
  BucketMap by_tag;
  Bucket universal;
  Bucket host;

  static std::shared_ptr<ScopeRuleSet> Build(
      std::vector<std::shared_ptr<StyleSheetContents>> sheets) {
    auto set = std::make_shared<ScopeRuleSet>();
    set->sheets = std::move(sheets);
    if (set->sheets.size() == 1) {
      set->single_sheet = set->sheets[0].get();
      return set;
    }
    auto append_bucket = [](const StyleSheetContents::Bucket& src,
                            uint64_t sheet_index, Bucket* dst) {
      for (const StyleSheetContents::Entry& e : src) {
        dst->push_back({e.rule, e.complex,
                        MakeRuleSortKey(e.specificity, sheet_index, e.order)});
      }
    };
    auto append_map = [&](const StyleSheetContents::BucketMap& src,
                          uint64_t sheet_index, BucketMap* dst) {
      for (const auto& [name, bucket] : src) {
        append_bucket(bucket, sheet_index, &(*dst)[name]);
      }
    };
    for (size_t i = 0; i < set->sheets.size(); ++i) {
      const StyleSheetContents& sheet = *set->sheets[i];
      append_map(sheet.by_id, i, &set->by_id);
      append_map(sheet.by_class, i, &set->by_class);
      append_map(sheet.by_tag, i, &set->by_tag);
      append_bucket(sheet.universal, i, &set->universal);
      append_bucket(sheet.host, i, &set->host);
    }
    return set;
  }
};

struct Match {
  uint64_t key;
  const std::vector<CSSDeclaration>* declarations;
};

using MatchList = base::SmallVector<Match, 16>;

// Non-owning lookup view for DocumentStyleData::matched_cache so cache hits
// avoid allocating a MatchedStyleKey::decls vector.
struct MatchedStyleLookup {
  const ComputedStyle* parent;
  bool is_svg_child;
  base::Vector<const Match> matches;
};

struct MatchedStyleKey {
  const ComputedStyle* parent;
  bool is_svg_child;
  std::vector<const std::vector<CSSDeclaration>*> decls;
};

struct MatchedStyleKeyHash {
  using is_transparent = void;

  static size_t Mix(size_t h, size_t v) {
    return h ^ (v + 0x9e3779b9 + (h << 6) + (h >> 2));
  }

  size_t operator()(const MatchedStyleKey& k) const {
    size_t h = std::hash<const void*>{}(k.parent);
    h = Mix(h, static_cast<size_t>(k.is_svg_child));
    for (const auto* d : k.decls) {
      h = Mix(h, std::hash<const void*>{}(d));
    }
    return h;
  }

  size_t operator()(const MatchedStyleLookup& k) const {
    size_t h = std::hash<const void*>{}(k.parent);
    h = Mix(h, static_cast<size_t>(k.is_svg_child));
    for (const Match& m : k.matches) {
      h = Mix(h, std::hash<const void*>{}(m.declarations));
    }
    return h;
  }
};

struct MatchedStyleKeyEq {
  using is_transparent = void;

  bool operator()(const MatchedStyleKey& a, const MatchedStyleKey& b) const {
    return a.parent == b.parent && a.is_svg_child == b.is_svg_child &&
           a.decls == b.decls;
  }

  bool operator()(const MatchedStyleKey& a, const MatchedStyleLookup& b) const {
    if (a.parent != b.parent || a.is_svg_child != b.is_svg_child ||
        a.decls.size() != b.matches.size()) {
      return false;
    }
    for (size_t i = 0; i < a.decls.size(); ++i) {
      if (a.decls[i] != b.matches[i].declarations) return false;
    }
    return true;
  }

  bool operator()(const MatchedStyleLookup& a, const MatchedStyleKey& b) const {
    return (*this)(b, a);
  }
};

// Bounds memory and stale parent-style chains retained in matched_cache; when
// full, the cache is cleared (live styles remain owned by DocumentStyleData::
// styles and active stack frames).
constexpr size_t kMaxMatchedStyleCacheEntries = 4096;

// Caps the linear deduplication scan and retained ScopeRuleSets across shadow
// root creations/removals.
constexpr size_t kMaxSharedRuleSets = 64;

struct DocumentStyleData {
  uint64_t epoch = ~uint64_t{0};
  bool styles_dirty = false;
  bool scopes_dirty = false;
  // Roots of subtrees whose styles must be dropped before the next lookup.
  // Held strongly via Persistent so a root removed before the next flush
  // stays alive until dirty_roots is drained.
  std::vector<cppgc::Persistent<Node>> dirty_roots;
  absl::flat_hash_set<const void*> dirty_set;
  // Keys are connected elements (styles) and connected scopes (scopes);
  // evicted immediately via DropCachedStyle() on disconnect or adoption before
  // GC can collect and reuse their addresses.
  absl::flat_hash_map<const void*, std::shared_ptr<const ComputedStyle>> styles;
  absl::flat_hash_map<const void*, std::shared_ptr<const ScopeRuleSet>> scopes;
  // Shares merged ScopeRuleSets across shadow roots adopting identical sheets.
  std::vector<std::shared_ptr<ScopeRuleSet>> shared_rule_sets;
  // Shares ComputedStyle objects across elements with the same parent style
  // and identical matched rule declarations (and no inline style). Cleared
  // whenever any scope is removed so declaration pointers never dangle; each
  // mapped shared_ptr<const ComputedStyle> strongly owns its parent_, keeping
  // MatchedStyleKey::parent alive and preventing ABA address reuse while
  // cached.
  absl::flat_hash_map<MatchedStyleKey, std::shared_ptr<const ComputedStyle>,
                      MatchedStyleKeyHash, MatchedStyleKeyEq>
      matched_cache;
};

template <typename Index, typename CollectFn>
void CollectFromIndex(const Index& index, Element* element, bool host_rules,
                      CollectFn&& collect) {
  if (host_rules) {
    if (!index.host.empty()) collect(index.host);
    return;
  }
  if (!element->id().is_null() && !index.by_id.empty()) {
    auto it = index.by_id.find(element->id());
    if (it != index.by_id.end()) collect(it->second);
  }
  if (!index.by_class.empty()) {
    for (const AtomicString& name : element->class_names()) {
      auto it = index.by_class.find(name);
      if (it != index.by_class.end()) collect(it->second);
    }
  }
  if (!index.by_tag.empty()) {
    auto it = index.by_tag.find(element->local_name());
    if (it != index.by_tag.end()) collect(it->second);
  }
  if (!index.universal.empty()) collect(index.universal);
}

void CollectFromSheetBucket(const StyleSheetContents::Bucket& bucket,
                            Element* element, const Node* scope, uint64_t tier,
                            uint64_t sheet_index, MatchList* out) {
  const uint64_t tier_bits = tier << 60;
  for (const StyleSheetContents::Entry& entry : bucket) {
    if (!entry.rule->selectors->MatchesComplex(entry.complex, element, scope)) {
      continue;
    }
    uint64_t key = tier_bits |
                   MakeRuleSortKey(entry.specificity, sheet_index, entry.order);
    out->push_back({key, &entry.rule->declarations});
  }
}

void CollectFromSheet(const StyleSheetContents& sheet, Element* element,
                      const Node* scope, uint64_t tier, uint64_t sheet_index,
                      bool host_rules, MatchList* out) {
  CollectFromIndex(sheet, element, host_rules,
                   [&](const StyleSheetContents::Bucket& bucket) {
                     CollectFromSheetBucket(bucket, element, scope, tier,
                                            sheet_index, out);
                   });
}

void CollectFromMergedBucket(const ScopeRuleSet::Bucket& bucket,
                             Element* element, const Node* scope, uint64_t tier,
                             MatchList* out) {
  const uint64_t tier_bits = tier << 60;
  for (const ScopeRuleSet::Entry& entry : bucket) {
    if (!entry.rule->selectors->MatchesComplex(entry.complex, element, scope)) {
      continue;
    }
    out->push_back({tier_bits | entry.sort_key, &entry.rule->declarations});
  }
}

void CollectFromRuleSet(const ScopeRuleSet& ruleset, Element* element,
                        const Node* scope, uint64_t tier, bool host_rules,
                        MatchList* out) {
  if (ruleset.single_sheet) {
    CollectFromSheet(*ruleset.single_sheet, element, scope, tier, 0, host_rules,
                     out);
    return;
  }
  CollectFromIndex(ruleset, element, host_rules,
                   [&](const ScopeRuleSet::Bucket& bucket) {
                     CollectFromMergedBucket(bucket, element, scope, tier, out);
                   });
}

// The merged rule set of one tree scope (a document or a shadow root): its
// <style> and <link> elements in tree order, then its adopted sheets.
const ScopeRuleSet& RuleSetFor(DocumentStyleData* data, Node* scope,
                               Window* window) {
  auto it = data->scopes.find(scope);
  if (it != data->scopes.end()) return *it->second;
  const AtomicString& media = Atoms().media;
  Isolate* isolate = IsolateData::Get()->isolate;
  std::vector<std::shared_ptr<StyleSheetContents>> sheets;
  for (Node* n = scope->first_child(); n; n = n->NextInPreOrder(scope)) {
    if (!n->IsElement()) continue;
    Element* element = static_cast<Element*>(n);
    if (!element->HasTag("style") && !element->HasTag("link")) continue;
    CSSStyleSheet* sheet =
        SheetOfInternal(isolate, element, SheetEpochPolicy::kPreserve);
    if (!sheet) continue;
    const AtomicString& query = element->GetAttribute(media);
    if (!query.is_null() && !query.empty() &&
        !EvaluateMediaQuery(query.ToUtf8(), window)) {
      continue;
    }
    sheets.push_back(sheet->Contents(window));
  }
  AdoptedStyleSheets* adopted =
      scope->IsShadowRoot()
          ? static_cast<ShadowRoot*>(scope)->adopted_style_sheets.Get()
          : static_cast<Document*>(scope)->adopted_style_sheets.Get();
  if (adopted) {
    for (const Member<CSSStyleSheet>& sheet : adopted->sheets()) {
      if (sheet) sheets.push_back(sheet->Contents(window));
    }
  }
  // Reuse an already-built merged ScopeRuleSet when shadow roots adopt the
  // exact same sheet sequence (e.g. WebComponents / Lit custom elements).
  if (sheets.size() > 1 && scope->IsShadowRoot()) {
    for (const auto& existing : data->shared_rule_sets) {
      if (existing->sheets == sheets) {
        return *data->scopes.emplace(scope, existing).first->second;
      }
    }
  }
  std::shared_ptr<ScopeRuleSet> built = ScopeRuleSet::Build(std::move(sheets));
  if (built->sheets.size() > 1 && scope->IsShadowRoot() &&
      data->shared_rule_sets.size() < kMaxSharedRuleSets) {
    data->shared_rule_sets.push_back(built);
  }
  return *data->scopes.emplace(scope, std::move(built)).first->second;
}

// Substitutes var() references.
std::string ResolveVars(const ComputedStyle& style, const std::string& value,
                        int depth) {
  size_t start = value.find("var(");
  if (start == std::string::npos || depth > 8) return value;
  size_t close = FindTopLevel(value, start + 4, ")");
  if (close == std::string::npos) return value;
  std::string_view inside(value.data() + start + 4, close - start - 4);
  size_t comma = FindTopLevel(inside, 0, ",");
  std::string_view name = StripHtmlSpace(inside.substr(0, comma));
  std::string replacement;
  if (const std::string* found = style.Get(name)) {
    replacement = ResolveVars(style, *found, depth + 1);
  } else if (comma != std::string_view::npos) {
    replacement = ResolveVars(
        style, std::string(StripHtmlSpace(inside.substr(comma + 1))),
        depth + 1);
  }
  return ResolveVars(
      style, value.substr(0, start) + replacement + value.substr(close + 1),
      depth + 1);
}

double FontSizeKeyword(const std::string& value, double parent) {
  static const struct {
    const char* name;
    double size;
  } kSizes[] = {{"xx-small", 9},  {"x-small", 10},  {"small", 13},
                {"medium", 16},   {"large", 18},    {"x-large", 24},
                {"xx-large", 32}, {"xxx-large", 48}};
  for (const auto& size : kSizes) {
    if (value == size.name) return size.size;
  }
  if (value == "smaller") return parent / 1.2;
  if (value == "larger") return parent * 1.2;
  return parent;
}

}  // namespace

class StyleEngine {
 public:
  static std::shared_ptr<const ComputedStyle> Compute(Element* element,
                                                      DocumentStyleData* data) {
    auto it = data->styles.find(element);
    if (it != data->styles.end()) return it->second;

    Document* document = element->document();
    Window* window = document->window();
    Element* parent = element->parent_element();
    if (!parent && element->parent() && element->parent()->IsShadowRoot()) {
      parent = static_cast<ShadowRoot*>(element->parent())->host();
    }
    std::shared_ptr<const ComputedStyle> parent_style =
        parent ? Compute(parent, data) : nullptr;

    // Tiers, lowest priority first: user agent, :host rules from the
    // element's own shadow tree, rules of the element's tree scope, inline.
    MatchList matches;
    CollectFromSheet(UserAgentSheet(), element, nullptr, 0, 0, false, &matches);
    if (ShadowRoot* shadow = element->shadow_root()) {
      const ScopeRuleSet& ruleset = RuleSetFor(data, shadow, window);
      CollectFromRuleSet(ruleset, element, shadow, 1, true, &matches);
    }
    ShadowRoot* containing = element->ContainingShadowRoot();
    Node* scope = containing ? static_cast<Node*>(containing) : document;
    const ScopeRuleSet& ruleset = RuleSetFor(data, scope, window);
    CollectFromRuleSet(ruleset, element, containing, 2, false, &matches);

    const AtomicString& inline_style = element->GetAttribute(Atoms().style);
    const bool has_inline = !inline_style.is_null() && !inline_style.empty();
    const bool is_svg_child = element->ns() == Namespace::kSVG &&
                              !element->local_name().EqualsAscii("svg");

    if (matches.size() > 1) {
      std::stable_sort(
          matches.begin(), matches.end(),
          [](const Match& a, const Match& b) { return a.key < b.key; });
    }

    if (!has_inline) {
      MatchedStyleLookup lookup{parent_style.get(), is_svg_child,
                                base::VectorOf(matches)};
      auto cached = data->matched_cache.find(lookup);
      if (cached != data->matched_cache.end()) {
        return data->styles.emplace(element, cached->second).first->second;
      }
    }

    auto owned = std::make_shared<ComputedStyle>();
    ComputedStyle* style = owned.get();
    style->style_id = ++g_next_style_id;
    style->parent_ = parent_style;
    style->viewport_ = Viewport::Of(window);

    if (has_inline) {
      ParseDeclarations(inline_style.ToUtf8(), &style->inline_declarations_);
      matches.push_back({uint64_t{3} << 60, &style->inline_declarations_});
    }

    bool has_css_wide = false;
    bool has_var = false;
    bool has_inherited = false;
    bool has_custom = false;
    bool has_important = false;
    static_assert(static_cast<int>(LengthId::kCount) <= 32);
    uint32_t length_mask = 0;

    auto apply_decl = [&](const CSSDeclaration& declaration) {
      style->values_[declaration.name] = &declaration.value;
      has_css_wide |= declaration.is_css_wide;
      has_var |= declaration.has_var;
      has_inherited |= declaration.is_inherited;
      has_custom |= declaration.is_custom;
      if (declaration.length_id != LengthId::kCount) {
        length_mask |= uint32_t{1} << static_cast<int>(declaration.length_id);
      }
    };

    for (const Match& match : matches) {
      for (const CSSDeclaration& declaration : *match.declarations) {
        if (declaration.important) {
          has_important = true;
        } else {
          apply_decl(declaration);
        }
      }
    }
    if (has_important) {
      for (const Match& match : matches) {
        for (const CSSDeclaration& declaration : *match.declarations) {
          if (declaration.important) apply_decl(declaration);
        }
      }
    }

    if (parent_style) {
      style->inherited_ = parent_style->inherited_;
      style->custom_parent_ = parent_style->custom_.empty()
                                  ? parent_style->custom_parent_
                                  : parent_style.get();
    }

    // Explicit defaulting keywords, then var().
    if (has_css_wide) {
      for (auto entry = style->values_.begin();
           entry != style->values_.end();) {
        const std::string& value = *entry->second;
        if (IsCssWideKeyword(value)) {
          AtomicString name = entry->first;
          const std::string* inherited = value == "inherit" && parent_style
                                             ? parent_style->Get(name)
                                             : nullptr;
          if (inherited && !IsInherited(name)) {
            entry->second = inherited;
            ++entry;
          } else {
            style->values_.erase(entry++);
          }
          continue;
        }
        ++entry;
      }
    }
    if (has_var) {
      for (auto& entry : style->values_) {
        if (entry.second->find("var(") != std::string::npos) {
          style->owned_values_.push_back(std::make_unique<std::string>(
              ResolveVars(*style, *entry.second, 0)));
          entry.second = style->owned_values_.back().get();
        }
      }
    }

    // Move inherited properties into the map shared down the tree.
    if (has_inherited || has_custom) {
      const AtomicString& font_size = Atoms().font_size;
      std::shared_ptr<ComputedStyle::ValueMap> own_inherited;
      for (auto entry = style->values_.begin();
           entry != style->values_.end();) {
        // font-size stays behind: it inherits as a computed number, not as
        // the declared text (which may be relative to the parent).
        if (entry->first == font_size) {
          ++entry;
          continue;
        }
        if (IsCustomProperty(entry->first)) {
          style->custom_[entry->first] = entry->second;
          style->values_.erase(entry++);
          continue;
        }
        if (!has_inherited || !IsInherited(entry->first)) {
          ++entry;
          continue;
        }
        if (!own_inherited) {
          own_inherited = style->inherited_
                              ? std::make_shared<ComputedStyle::ValueMap>(
                                    *style->inherited_)
                              : std::make_shared<ComputedStyle::ValueMap>();
        }
        (*own_inherited)[entry->first] = entry->second;
        style->values_.erase(entry++);
      }
      if (own_inherited) style->inherited_ = own_inherited;
    }

    ComputeDerived(style, is_svg_child, length_mask);
    if (!has_inline) {
      if (data->matched_cache.size() >= kMaxMatchedStyleCacheEntries) {
        data->matched_cache.clear();
      }
      MatchedStyleKey cache_key{parent_style.get(), is_svg_child, {}};
      cache_key.decls.reserve(matches.size());
      for (const Match& match : matches) {
        cache_key.decls.push_back(match.declarations);
      }
      data->matched_cache.emplace(std::move(cache_key), owned);
    }
    return data->styles.emplace(element, std::move(owned)).first->second;
  }

 private:
  static bool IsInherited(const AtomicString& name) {
    // Avoid pinning arbitrary custom property atoms in the process-wide cache.
    if (IsCustomProperty(name)) return true;
    static auto* cache =
        new absl::flat_hash_map<AtomicString, bool, AtomicString::Hash>();
    auto it = cache->find(name);
    if (it != cache->end()) return it->second;
    bool inherited = name.is_8bit() ? IsInheritedName(name.view8())
                                    : IsInheritedName(name.ToUtf8());
    cache->emplace(name, inherited);
    return inherited;
  }

  static const std::string* Own(const ComputedStyle* style,
                                const AtomicString& name) {
    auto it = style->values_.find(name);
    return it == style->values_.end() ? nullptr : it->second;
  }

  static void ParseLengths(ComputedStyle* style, uint32_t length_mask) {
    const PropertyAtoms& atoms = Atoms();
    while (length_mask) {
      int i = std::countr_zero(length_mask);
      length_mask &= length_mask - 1;
      auto it = style->values_.find(atoms.length_names[i]);
      if (it == style->values_.end()) continue;
      const std::string& value = *it->second;
      LengthId id = static_cast<LengthId>(i);
      if (id == LengthId::kMarginLeft) {
        style->margin_left_auto = value == "auto";
      } else if (id == LengthId::kMarginRight) {
        style->margin_right_auto = value == "auto";
      } else if (id == LengthId::kMinHeight) {
        style->has_min_height = true;
      }
      ComputedStyle::ParsedLength& parsed = style->lengths_[i];
      if (value.find('%') != std::string::npos) {
        char* end = nullptr;
        double number = std::strtod(value.c_str(), &end);
        if (end != value.c_str() && end[0] == '%' && end[1] == '\0') {
          parsed.kind = ComputedStyle::ParsedLength::kPercent;
          parsed.value = number;
        } else {
          parsed.kind = ComputedStyle::ParsedLength::kUnparsed;
        }
      } else if (auto length = ParseCSSLength(value, 0, style->font_size,
                                              style->viewport_)) {
        parsed.kind = ComputedStyle::ParsedLength::kPixels;
        parsed.value = *length;
      }
    }
  }

  static void ComputeDerived(ComputedStyle* style, bool is_svg_child,
                             uint32_t length_mask) {
    const PropertyAtoms& atoms = Atoms();
    const ComputedStyle* parent = style->parent_.get();
    double parent_font_size = parent ? parent->font_size : 16;
    style->font_size = parent_font_size;
    if (const std::string* value = Own(style, atoms.font_size)) {
      std::optional<double> size = ParseCSSLength(
          *value, parent_font_size, parent_font_size, style->viewport_);
      style->font_size =
          size ? *size : FontSizeKeyword(*value, parent_font_size);
    }
    style->line_height = style->font_size * 1.15;
    if (const std::string* value = style->Get(atoms.line_height)) {
      if (*value != "normal") {
        char* end = nullptr;
        double number = std::strtod(value->c_str(), &end);
        if (end != value->c_str() && *end == '\0') {
          style->line_height = number * style->font_size;
        } else if (std::optional<double> length =
                       ParseCSSLength(*value, style->font_size,
                                      style->font_size, style->viewport_)) {
          style->line_height = *length;
        }
      }
    }
    const std::string* family = style->Get(atoms.font_family);
    bool monospace = family && (family->find("mono") != std::string::npos ||
                                family->find("Mono") != std::string::npos ||
                                family->find("Courier") != std::string::npos ||
                                family->find("Menlo") != std::string::npos ||
                                family->find("Consolas") != std::string::npos);
    style->char_width = style->font_size * (monospace ? 0.6 : 0.5);
    if (length_mask) ParseLengths(style, length_mask);

    if (const std::string* value = style->Get(atoms.white_space)) {
      style->pre = value->substr(0, 3) == "pre" && *value != "pre-line";
      style->nowrap = *value == "nowrap" || *value == "pre";
    }
    const std::string* position = Own(style, atoms.position);
    if (position && *position != "static") {
      style->positioned = true;
      style->fixed = *position == "fixed";
      style->out_of_flow = style->fixed || *position == "absolute";
    }
    for (const AtomicString* axis : {&atoms.overflow_x, &atoms.overflow_y}) {
      const std::string* overflow = Own(style, *axis);
      if (overflow && *overflow != "visible") style->scroll_container = true;
    }
    const std::string* sizing = Own(style, atoms.box_sizing);
    style->border_box = sizing && *sizing == "border-box";
    const std::string* direction = Own(style, atoms.flex_direction);
    style->flex_column = direction && direction->substr(0, 6) == "column";
    if (const std::string* wrap = Own(style, atoms.flex_wrap)) {
      style->flex_wrap = wrap->substr(0, 4) == "wrap";
    }
    if (const std::string* align = Own(style, atoms.align_items)) {
      style->align_items_stretch = *align == "normal" || *align == "stretch";
    }
    if (const std::string* grow = Own(style, atoms.flex_grow)) {
      char* end = nullptr;
      double n = std::strtod(grow->c_str(), &end);
      if (end != grow->c_str()) style->flex_grow = n;
    }
    if (const std::string* shrink = Own(style, atoms.flex_shrink)) {
      char* end = nullptr;
      double n = std::strtod(shrink->c_str(), &end);
      if (end != shrink->c_str()) style->flex_shrink = n;
    }

    std::string display = "inline";
    if (const std::string* value = Own(style, atoms.display)) display = *value;
    if (is_svg_child && display != "none") {
      display = "inline";
    }
    bool inline_level = display.substr(0, 6) == "inline";
    using Display = ComputedStyle::Display;
    if (display == "none") {
      style->display = Display::kNone;
    } else if (display == "contents") {
      style->display = Display::kContents;
    } else if (display == "inline") {
      style->display = Display::kInline;
    } else if (display == "flex" || display == "inline-flex") {
      style->display = Display::kFlex;
    } else if (display == "table-row") {
      style->display = Display::kTableRow;
    } else {
      style->display = Display::kBlock;
    }
    const std::string* floating = Own(style, atoms.css_float);
    bool floated = floating && *floating != "none";
    if ((floated || style->out_of_flow) && style->display != Display::kNone) {
      // Floats and absolutely positioned boxes are blockified. A float then
      // sits in the line like an inline-block, which is as close as this
      // layout gets to floating.
      if (style->display == Display::kInline ||
          style->display == Display::kContents) {
        style->display = Display::kBlock;
        display = "block";
      } else if (inline_level) {
        display = display.substr(7);
      }
      inline_level = floated && !style->out_of_flow;
    }
    style->is_inline_level = inline_level;
    style->display_keyword = display;
  }
};

const std::string* ComputedStyle::Get(const AtomicString& property) const {
  auto it = values_.find(property);
  if (it != values_.end()) return it->second;
  if (IsCustomProperty(property)) {
    for (const ComputedStyle* style = this; style;
         style = style->custom_parent_) {
      auto custom = style->custom_.find(property);
      if (custom != style->custom_.end()) return custom->second;
    }
    return nullptr;
  }
  if (inherited_) {
    auto inherited = inherited_->find(property);
    if (inherited != inherited_->end()) return inherited->second;
  }
  return nullptr;
}

const std::string* ComputedStyle::Get(std::string_view property) const {
  return Get(AtomicString::FromUtf8(property));
}

std::optional<double> ComputedStyle::Length(std::string_view property,
                                            double percent_base) const {
  const std::string* value = Get(property);
  if (!value) return std::nullopt;
  return ParseCSSLength(*value, percent_base, font_size, viewport_);
}

std::optional<double> ComputedStyle::Length(LengthId id,
                                            double percent_base) const {
  const ParsedLength& parsed = lengths_[static_cast<int>(id)];
  switch (parsed.kind) {
    case ParsedLength::kNone:
      return std::nullopt;
    case ParsedLength::kPixels:
      return parsed.value;
    case ParsedLength::kPercent:
      if (std::isnan(percent_base)) return std::nullopt;
      return parsed.value * percent_base / 100;
    case ParsedLength::kUnparsed: {
      const std::string* value =
          Get(Atoms().length_names[static_cast<int>(id)]);
      return ParseCSSLength(*value, percent_base, font_size, viewport_);
    }
  }
  return std::nullopt;
}

namespace {

void DropStyles(DocumentStyleData* data, Node* root) {
  root->MarkSubtreeLayoutDirty();
  for (Node* node = root; node; node = node->NextInPreOrder(root)) {
    if (!node->IsElement()) continue;
    node->set_flag(Node::kSubtreeLayoutDirty, true);
    data->styles.erase(node);
    if (ShadowRoot* shadow = static_cast<Element*>(node)->shadow_root()) {
      DropStyles(data, shadow);
    }
  }
}

DocumentStyleData* StyleDataOf(Node* node) {
  Document* document =
      node->IsDocument() ? static_cast<Document*>(node) : node->document();
  return static_cast<DocumentStyleData*>(document->style_data.get());
}

}  // namespace

void InvalidateStyle(Node* root) {
  DocumentStyleData* data = StyleDataOf(root);
  if (!data || data->styles_dirty) return;
  if (root->IsDocument() || data->dirty_roots.size() >= 1024) {
    // Only mark element styles dirty; stylesheet scopes only change via
    // InvalidateAllStyles() or g_style_epoch.
    data->styles_dirty = true;
    data->dirty_roots.clear();
    data->dirty_set.clear();
    Document* document =
        root->IsDocument() ? static_cast<Document*>(root) : root->document();
    document->InvalidateFullLayout();
    return;
  }
  if (data->dirty_set.insert(root).second) data->dirty_roots.emplace_back(root);
}

void DropCachedStyle(Node* node) {
  DocumentStyleData* data = StyleDataOf(node);
  if (!data) return;
  if (node->IsElement()) {
    data->styles.erase(node);
  } else if (node->IsShadowRoot()) {
    auto it = data->scopes.find(node);
    if (it != data->scopes.end()) {
      bool had_sheets = !it->second->sheets.empty();
      data->scopes.erase(it);
      if (had_sheets) data->matched_cache.clear();
    }
  }
}

void InvalidateAllStyles(Document* document) {
  // Advance the global style epoch at mutation time so cross-document adopted
  // sheets also observe the invalidation and RuleSetFor() never bumps the
  // epoch mid-cascade.
  ++g_style_epoch;
  document->InvalidateFullLayout();
  DocumentStyleData* data = StyleDataOf(document);
  if (!data) return;
  data->styles_dirty = true;
  data->scopes_dirty = true;
  data->dirty_roots.clear();
  data->dirty_set.clear();
}

const ComputedStyle* ComputedStyleFor(Element* element) {
  if (!element->is_connected()) return nullptr;
  Document* document = element->document();
  if (!document->default_view()) return nullptr;
  if (!document->style_data) {
    document->style_data = std::make_shared<DocumentStyleData>();
  }
  DocumentStyleData* data =
      static_cast<DocumentStyleData*>(document->style_data.get());
  if (data->scopes_dirty || data->epoch != g_style_epoch) {
    data->styles.clear();
    data->scopes.clear();
    data->shared_rule_sets.clear();
    data->matched_cache.clear();
    data->styles_dirty = false;
    data->scopes_dirty = false;
    data->epoch = g_style_epoch;
  } else if (data->styles_dirty) {
    data->styles.clear();
    // Preserve connected scopes and shared_rule_sets; disconnected shadow
    // roots are already evicted immediately via DropCachedStyle().
    data->matched_cache.clear();
    data->styles_dirty = false;
  } else {
    for (const auto& root : data->dirty_roots) {
      DropStyles(data, root.Get());
    }
  }
  data->dirty_roots.clear();
  data->dirty_set.clear();
  const ComputedStyle* result = StyleEngine::Compute(element, data).get();
  DCHECK_EQ(data->epoch, g_style_epoch);
  return result;
}

}  // namespace mock_dom
}  // namespace v8
