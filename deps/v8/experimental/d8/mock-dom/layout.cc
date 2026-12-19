// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/d8/mock-dom/layout.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <optional>

#include "absl/container/flat_hash_set.h"
#include "experimental/d8/mock-dom/css.h"
#include "experimental/d8/mock-dom/objects.h"
#include "src/base/small-vector.h"

namespace v8 {
namespace mock_dom {

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
// "Unbounded" available width, used when measuring max-content sizes.
constexpr double kUnbounded = 1e9;

bool Definite(double value) { return !std::isnan(value); }

bool SameDouble(double a, double b) {
  return a == b || (std::isnan(a) && std::isnan(b));
}

struct LayoutAtoms {
  AtomicString name{"name"};
  AtomicString slot{"slot"};
  AtomicString width{"width"};
  AtomicString height{"height"};
  AtomicString x{"x"};
  AtomicString y{"y"};
  AtomicString r{"r"};
  AtomicString cx{"cx"};
  AtomicString cy{"cy"};
  AtomicString rx{"rx"};
  AtomicString ry{"ry"};
  AtomicString x1{"x1"};
  AtomicString x2{"x2"};
  AtomicString y1{"y1"};
  AtomicString y2{"y2"};
  AtomicString transform{"transform"};
};

const LayoutAtoms& LAtoms() {
  static const LayoutAtoms* atoms = new LayoutAtoms();
  return *atoms;
}

// Margin box size of a laid out box.
struct BoxResult {
  double width = 0;
  double height = 0;
  double margin_bottom = 0;
};

struct CachedSubtree {
  uint64_t style_id = 0;
  double x = 0;
  double y = 0;
  double available_width = 0;
  double available_height = 0;
  double forced_width = 0;
  double forced_height = 0;
  BoxResult result;
};

struct CachedMaxContent {
  uint64_t style_id = 0;
  double width = 0;
};

struct LayoutData {
  uint64_t key = ~uint64_t{0};
  uint64_t full_layout_version = ~uint64_t{0};
  uint64_t style_epoch = ~uint64_t{0};
  bool done = false;
  // Keys are connected elements; evicted via DropCachedLayout() on removal
  // or adoption before GC can collect and reuse their addresses.
  absl::flat_hash_map<const void*, LayoutBox> boxes;
  absl::flat_hash_map<const void*, CachedSubtree> subtrees;
  // Freshness invariant: any entry for a clean (!kSubtreeLayoutDirty) element
  // must reflect its current subtree contents. FinishSubtreeCache() evicts
  // unrefreshed entries whenever a dirty element is laid out in non-measuring
  // mode before clearing its dirty bit.
  absl::flat_hash_map<const void*, CachedMaxContent> max_content;
};

double CodePoints16(std::u16string_view text) {
  double count = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    char16_t c = text[i];
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < text.size() &&
        text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
      ++i;
    }
    ++count;
  }
  return count;
}

// Elements whose content is not laid out as children.
bool IsReplaced(const Element* element) {
  if (!element->IsHTML()) return false;
  return element->HasTag("canvas") || element->HasTag("img") ||
         element->HasTag("iframe") || element->HasTag("video") ||
         element->HasTag("input") || element->HasTag("textarea") ||
         element->HasTag("select");
}

bool MatchesSlot(const AtomicString& slot_name, const Node* node) {
  const AtomicString* assigned = nullptr;
  if (node->IsElement()) {
    assigned = &static_cast<const Element*>(node)->GetAttribute(LAtoms().slot);
  }
  bool wants_default = !assigned || assigned->empty();
  return slot_name.empty() ? wants_default
                           : (assigned && *assigned == slot_name);
}

struct Edges {
  double margin_left = 0, margin_right = 0, margin_top = 0, margin_bottom = 0;
  double border_left = 0, border_right = 0, border_top = 0, border_bottom = 0;
  double padding_left = 0, padding_right = 0, padding_top = 0,
         padding_bottom = 0;
  double horizontal_margins() const { return margin_left + margin_right; }
  double vertical_margins() const { return margin_top + margin_bottom; }
  double horizontal_inner() const {
    return border_left + border_right + padding_left + padding_right;
  }
  double vertical_inner() const {
    return border_top + border_bottom + padding_top + padding_bottom;
  }
};

Edges EdgesOf(const ComputedStyle* style, double percent_base) {
  Edges e;
  e.margin_left = style->LengthOr(LengthId::kMarginLeft, percent_base, 0);
  e.margin_right = style->LengthOr(LengthId::kMarginRight, percent_base, 0);
  e.margin_top = style->LengthOr(LengthId::kMarginTop, percent_base, 0);
  e.margin_bottom = style->LengthOr(LengthId::kMarginBottom, percent_base, 0);
  e.border_left = style->LengthOr(LengthId::kBorderLeftWidth, kNaN, 0);
  e.border_right = style->LengthOr(LengthId::kBorderRightWidth, kNaN, 0);
  e.border_top = style->LengthOr(LengthId::kBorderTopWidth, kNaN, 0);
  e.border_bottom = style->LengthOr(LengthId::kBorderBottomWidth, kNaN, 0);
  e.padding_left = style->LengthOr(LengthId::kPaddingLeft, percent_base, 0);
  e.padding_right = style->LengthOr(LengthId::kPaddingRight, percent_base, 0);
  e.padding_top = style->LengthOr(LengthId::kPaddingTop, percent_base, 0);
  e.padding_bottom = style->LengthOr(LengthId::kPaddingBottom, percent_base, 0);
  return e;
}

// Size of laid out content.
struct Extent {
  double width = 0;
  double height = 0;
};

// Tracks whether a laid-out subtree can be cached in LayoutData::subtrees.
// A subtree is cacheable iff !has_slot and min_escape_depth > outer_depth,
// meaning it contains no active <slot> and no out-of-flow descendant escaped
// to an outer containing block or the viewport.
struct Cacheability {
  static constexpr size_t kNoEscape = std::numeric_limits<size_t>::max();
  // Minimum pending_ stack index to which any out-of-flow descendant escaped.
  size_t min_escape_depth = kNoEscape;
  bool has_slot = false;

  void Merge(const Cacheability& child) {
    if (child.min_escape_depth < min_escape_depth) {
      min_escape_depth = child.min_escape_depth;
    }
    has_slot = has_slot || child.has_slot;
  }
};

class LayoutPass {
  CPPGC_STACK_ALLOCATED();

 public:
  LayoutPass(Document* document, LayoutData* data)
      : window_(document->window()), data_(data) {}

  void Run(Element* root) {
    pending_.emplace_back();
    Cacheability root_cacheability;
    LayoutElement(root, 0, 0, window_->inner_width, window_->inner_height, kNaN,
                  kNaN, false, &root_cacheability);
    // Boxes whose containing block is the viewport. Laying one out can add
    // more of them, so iterate by index.
    for (size_t i = 0; i < pending_[0].size(); ++i) {
      Pending pending = pending_[0][i];
      Cacheability ignored;
      LayoutPositioned(pending, 0, 0, window_->inner_width,
                       window_->inner_height, &ignored);
    }
  }

 private:
  // An absolutely positioned box waiting for its containing block.
  struct Pending {
    CPPGC_STACK_ALLOCATED();

   public:
    Element* element;
    double static_x;
    double static_y;
  };

  bool IntrinsicSize(const Element* element, double* width, double* height) {
    bool sized_by_default = element->HasTag("canvas") ||
                            element->HasTag("iframe") ||
                            element->HasTag("video");
    if (!sized_by_default && !element->HasTag("img")) return false;
    const LayoutAtoms& atoms = LAtoms();
    *width = SVGNumber(element, atoms.width, kNaN, sized_by_default ? 300 : 0);
    *height =
        SVGNumber(element, atoms.height, kNaN, sized_by_default ? 150 : 0);
    return true;
  }

  // Visits the children of |parent| in the flat tree without allocating: a
  // shadow host's children are those of its shadow root, and a slot's children
  // are the host's children assigned to it. Sets |*has_slot| if |parent| is an
  // active <slot> inside a shadow root.
  template <typename Fn>
  void ForEachFlatChild(Node* parent, bool measuring, bool* has_slot, Fn&& fn) {
    const LayoutAtoms& atoms = LAtoms();
    if (parent->IsElement()) {
      Element* element = static_cast<Element*>(parent);
      if (ShadowRoot* shadow = element->shadow_root()) {
        if (!measuring) shadow->set_flag(Node::kSubtreeLayoutDirty, false);
        for (Node* n = shadow->first(); n; n = n->next_sibling()) {
          fn(n);
        }
        return;
      }
      if (element->HasTag("slot")) {
        if (ShadowRoot* root = element->ContainingShadowRoot()) {
          *has_slot = true;
          const AtomicString& name = element->GetAttribute(atoms.name);
          bool any = false;
          for (Node* n = root->host()->first(); n; n = n->next_sibling()) {
            if (MatchesSlot(name, n)) {
              any = true;
              if (!measuring && n->IsElement()) slotted_in_pass_.insert(n);
              fn(n);
            }
          }
          if (any) {
            if (!measuring) ClearSlotFallbackBoxes(element);
            return;
          }
        }
      }
    }
    for (Node* n = parent->first_child(); n; n = n->next_sibling()) {
      fn(n);
    }
  }

  void ClearSlotFallbackBoxes(Element* slot) {
    for (Node* n = slot->first(); n; n = n->next_sibling()) {
      if (n->IsElement()) {
        ClearSubtreeBoxes(static_cast<Element*>(n));
      } else {
        n->set_flag(Node::kSubtreeLayoutDirty, false);
      }
    }
  }

  void ClearChildrenBoxes(Element* root) {
    if (ShadowRoot* shadow = root->shadow_root()) {
      shadow->set_flag(Node::kSubtreeLayoutDirty, false);
      for (Node* n = shadow->first(); n; n = n->next_sibling()) {
        if (n->IsElement()) {
          ClearSubtreeBoxes(static_cast<Element*>(n));
        } else {
          n->set_flag(Node::kSubtreeLayoutDirty, false);
        }
      }
    }
    if (root->HasTag("slot")) {
      if (ShadowRoot* shadow = root->ContainingShadowRoot()) {
        const AtomicString& name = root->GetAttribute(LAtoms().name);
        for (Node* n = shadow->host()->first(); n; n = n->next_sibling()) {
          // Do not wipe boxes just laid out by an earlier visible <slot> of
          // the same name in this pass.
          if (n->IsElement() && MatchesSlot(name, n) &&
              !slotted_in_pass_.contains(n)) {
            ClearSubtreeBoxes(static_cast<Element*>(n));
          }
        }
      }
    }
    for (Node* n = root->first(); n; n = n->next_sibling()) {
      if (n->IsElement()) {
        ClearSubtreeBoxes(static_cast<Element*>(n));
      } else {
        n->set_flag(Node::kSubtreeLayoutDirty, false);
      }
    }
  }

  void ClearSubtreeBoxes(Element* root) {
    const bool was_dirty = root->has_flag(Node::kSubtreeLayoutDirty);
    root->set_flag(Node::kSubtreeLayoutDirty, false);
    bool erased = data_->boxes.erase(root) > 0;
    erased = (data_->subtrees.erase(root) > 0) || erased;
    erased = (data_->max_content.erase(root) > 0) || erased;
    // Keep walking while either cached boxes existed or dirty bits still need
    // clearing, so no dirty descendant can remain under a clean display:none
    // ancestor (which would block MarkSubtreeLayoutDirty() propagation).
    if (!erased && !was_dirty) return;
    ClearChildrenBoxes(root);
  }

  void FinishSubtreeCache(Element* element, const CachedSubtree& entry,
                          bool measuring, size_t outer_depth,
                          Cacheability* local, Cacheability* out) {
    if (!measuring) {
      if (element->has_flag(Node::kSubtreeLayoutDirty) &&
          pass_max_content_.find(element) == pass_max_content_.end()) {
        data_->max_content.erase(element);
      }
      element->set_flag(Node::kSubtreeLayoutDirty, false);
      if (!local->has_slot && local->min_escape_depth > outer_depth) {
        data_->subtrees[element] = entry;
      } else {
        data_->subtrees.erase(element);
      }
    }
    if (local->min_escape_depth > outer_depth) {
      local->min_escape_depth = Cacheability::kNoEscape;
    }
    out->Merge(*local);
  }

  void ShiftSubtree(Element* root, double dx, double dy) {
    // A cached subtree never contains a <slot> or an escaping out-of-flow box,
    // so every visible flat-tree descendant translates by (dx, dy).
    auto box_it = data_->boxes.find(root);
    if (box_it == data_->boxes.end()) return;
    box_it->second.x += dx;
    box_it->second.y += dy;
    auto sub_it = data_->subtrees.find(root);
    if (sub_it != data_->subtrees.end()) {
      sub_it->second.x += dx;
      sub_it->second.y += dy;
    }
    if (IsReplaced(root)) {
      // LayoutElement() handles display: contents before IsReplaced(), so a
      // replaced element with display: contents still has laid-out children.
      const ComputedStyle* style = ComputedStyleFor(root);
      if (!style || style->display != ComputedStyle::Display::kContents) return;
    }
    // LayoutSVG() walks light-DOM children rather than shadow_root().
    ContainerNode* container =
        (root->ns() != Namespace::kSVG && root->shadow_root())
            ? static_cast<ContainerNode*>(root->shadow_root())
            : static_cast<ContainerNode*>(root);
    for (Node* child = container->first(); child;
         child = child->next_sibling()) {
      if (child->IsElement()) {
        ShiftSubtree(static_cast<Element*>(child), dx, dy);
      }
    }
  }

  // The margin-box width the element would take with unlimited room.
  double MaxContentWidth(Element* element) {
    auto pass_it = pass_max_content_.find(element);
    if (pass_it != pass_max_content_.end()) return pass_it->second;
    const ComputedStyle* style = ComputedStyleFor(element);
    if (!style || style->display == ComputedStyle::Display::kNone) return 0;
    if (!element->has_flag(Node::kSubtreeLayoutDirty)) {
      auto it = data_->max_content.find(element);
      if (it != data_->max_content.end() &&
          it->second.style_id == style->style_id) {
        pass_max_content_.emplace(element, it->second.width);
        return it->second.width;
      }
    }
    Cacheability local;
    BoxResult result = LayoutElement(element, 0, 0, kUnbounded, kNaN, kNaN,
                                     kNaN, true, &local);
    pass_max_content_.emplace(element, result.width);
    if (!local.has_slot) {
      data_->max_content[element] = {style->style_id, result.width};
    } else {
      data_->max_content.erase(element);
    }
    return result.width;
  }

  // Lays out |element| with its margin box at (x, y). |forced_width| and
  // |forced_height| are margin-box sizes imposed by the parent (flex items,
  // positioned boxes) or NaN. In |measuring| mode boxes with automatic width
  // shrink to their content and nothing wraps.
  BoxResult LayoutElement(Element* element, double x, double y,
                          double available_width, double available_height,
                          double forced_width, double forced_height,
                          bool measuring, Cacheability* out) {
    const ComputedStyle* style = ComputedStyleFor(element);
    if (!style || style->display == ComputedStyle::Display::kNone) {
      if (!measuring) ClearSubtreeBoxes(element);
      return {};
    }
    if (!measuring && !element->has_flag(Node::kSubtreeLayoutDirty)) {
      auto it = data_->subtrees.find(element);
      if (it != data_->subtrees.end()) {
        CachedSubtree& cached = it->second;
        if (cached.style_id == style->style_id &&
            SameDouble(cached.available_width, available_width) &&
            SameDouble(cached.available_height, available_height) &&
            SameDouble(cached.forced_width, forced_width) &&
            SameDouble(cached.forced_height, forced_height)) {
          if (x == cached.x && y == cached.y) return cached.result;
          // Only shift finite origins so non-finite coordinates (e.g. from
          // calc(1px / 0)) cannot compute Inf - Inf = NaN and poison children.
          if (std::isfinite(x) && std::isfinite(y) && std::isfinite(cached.x) &&
              std::isfinite(cached.y)) {
            ShiftSubtree(element, x - cached.x, y - cached.y);
            return cached.result;
          }
        }
      }
    }
    const size_t outer_depth = pending_.size() - 1;
    Cacheability local;
    if (element->ns() == Namespace::kSVG) {
      BoxResult result = LayoutSVGRoot(element, style, x, y, available_width,
                                       available_height, measuring, &local);
      FinishSubtreeCache(element,
                         {.style_id = style->style_id,
                          .x = x,
                          .y = y,
                          .available_width = available_width,
                          .available_height = available_height,
                          .forced_width = forced_width,
                          .forced_height = forced_height,
                          .result = result},
                         measuring, outer_depth, &local, out);
      return result;
    }
    if (style->display == ComputedStyle::Display::kContents) {
      // The element has no box of its own; its children take its place.
      Extent content = LayoutFlow(element, style, x, y, available_width,
                                  available_height, measuring, &local);
      BoxResult result{content.width, content.height, 0};
      if (!measuring) {
        LayoutBox& box = data_->boxes[element];
        box = LayoutBox();
        box.x = x;
        box.y = y;
      }
      FinishSubtreeCache(element,
                         {.style_id = style->style_id,
                          .x = x,
                          .y = y,
                          .available_width = available_width,
                          .available_height = available_height,
                          .forced_width = forced_width,
                          .forced_height = forced_height,
                          .result = result},
                         measuring, outer_depth, &local, out);
      return result;
    }

    double percent_base =
        available_width >= kUnbounded ? kNaN : available_width;
    Edges edges = EdgesOf(style, percent_base);
    std::optional<double> css_width =
        style->Length(LengthId::kWidth, percent_base);
    std::optional<double> css_height =
        style->Length(LengthId::kHeight, available_height);
    double intrinsic_width = 0, intrinsic_height = 0;
    bool has_intrinsic =
        IntrinsicSize(element, &intrinsic_width, &intrinsic_height);
    if (has_intrinsic && intrinsic_width > 0 && intrinsic_height > 0) {
      // A replaced element sized in one dimension keeps its aspect ratio.
      if (css_width && !css_height) {
        intrinsic_height = *css_width * intrinsic_height / intrinsic_width;
      } else if (css_height && !css_width) {
        intrinsic_width = *css_height * intrinsic_width / intrinsic_height;
      }
    }

    // Border-box width, or NaN if it follows from the content.
    double width = kNaN;
    if (Definite(forced_width)) {
      width = std::max(0.0, forced_width - edges.horizontal_margins());
    } else if (css_width) {
      width = *css_width + (style->border_box ? 0 : edges.horizontal_inner());
    } else if (has_intrinsic) {
      width = intrinsic_width + edges.horizontal_inner();
    } else if (measuring) {
      // Determined below.
    } else if (style->is_inline_level) {
      width = std::min(MaxContentWidth(element), available_width) -
              edges.horizontal_margins();
    } else {
      width = available_width - edges.horizontal_margins();
    }
    auto clamp_width = [&](double value) {
      if (auto max = style->Length(LengthId::kMaxWidth, percent_base)) {
        value = std::min(
            value, *max + (style->border_box ? 0 : edges.horizontal_inner()));
      }
      if (auto min = style->Length(LengthId::kMinWidth, percent_base)) {
        value = std::max(
            value, *min + (style->border_box ? 0 : edges.horizontal_inner()));
      }
      return std::max(value, 0.0);
    };
    if (Definite(width) && !Definite(forced_width)) width = clamp_width(width);

    // "margin: 0 auto" centres a block of known width.
    if (css_width && !style->is_inline_level && !Definite(forced_width) &&
        !measuring && style->margin_left_auto && style->margin_right_auto) {
      double room = available_width - width;
      if (room > 0) edges.margin_left = edges.margin_right = room / 2;
    }

    double height = kNaN;
    if (Definite(forced_height)) {
      height = std::max(0.0, forced_height - edges.vertical_margins());
    } else if (css_height) {
      height = *css_height + (style->border_box ? 0 : edges.vertical_inner());
    } else if (has_intrinsic) {
      height = intrinsic_height + edges.vertical_inner();
    }

    double content_x =
        x + edges.margin_left + edges.border_left + edges.padding_left;
    double content_y =
        y + edges.margin_top + edges.border_top + edges.padding_top;
    double content_width =
        Definite(width)
            ? std::max(0.0, width - edges.horizontal_inner())
            : std::max(0.0, available_width - edges.horizontal_margins() -
                                edges.horizontal_inner());
    double content_height = Definite(height)
                                ? std::max(0.0, height - edges.vertical_inner())
                                : kNaN;

    if (!measuring && style->positioned) pending_.emplace_back();
    Extent content;
    if (!IsReplaced(element)) {
      bool measure_children = measuring || !Definite(width);
      if (style->display == ComputedStyle::Display::kFlex ||
          style->display == ComputedStyle::Display::kTableRow) {
        content =
            LayoutFlex(element, style, content_x, content_y, content_width,
                       content_height, measure_children, &local);
      } else {
        content =
            LayoutFlow(element, style, content_x, content_y, content_width,
                       content_height, measure_children, &local);
      }
      // Non-finite margin arithmetic (e.g. Inf - Inf = NaN) can force
      // measuring mode during a non-measuring pass; clear child boxes and
      // dirty flags so no stale boxes or dirty descendants remain under a
      // clean ancestor.
      if (measure_children && !measuring) ClearChildrenBoxes(element);
    } else if (!measuring) {
      ClearChildrenBoxes(element);
    }
    if (!Definite(width)) {
      width = clamp_width(content.width + edges.horizontal_inner());
    }
    if (!Definite(height)) height = content.height + edges.vertical_inner();
    if (!Definite(forced_height)) {
      double inner = style->border_box ? 0 : edges.vertical_inner();
      if (auto max = style->Length(LengthId::kMaxHeight, available_height)) {
        height = std::min(height, *max + inner);
      }
      if (auto min = style->Length(LengthId::kMinHeight, available_height)) {
        height = std::max(height, *min + inner);
      }
    }

    BoxResult result{width + edges.horizontal_margins(),
                     height + edges.vertical_margins(), edges.margin_bottom};
    if (!measuring) {
      LayoutBox& box = data_->boxes[element];
      box.x = x + edges.margin_left;
      box.y = y + edges.margin_top;
      box.width = width;
      box.height = height;
      box.border_left = edges.border_left;
      box.border_top = edges.border_top;
      box.client_width =
          std::max(0.0, width - edges.border_left - edges.border_right);
      box.client_height =
          std::max(0.0, height - edges.border_top - edges.border_bottom);
      box.scroll_width =
          std::max(box.client_width,
                   content.width + edges.padding_left + edges.padding_right);
      box.scroll_height =
          std::max(box.client_height,
                   content.height + edges.padding_top + edges.padding_bottom);

      if (style->positioned) {
        std::vector<Pending> pending = std::move(pending_.back());
        pending_.pop_back();
        double cb_x = box.x + edges.border_left;
        double cb_y = box.y + edges.border_top;
        double cb_width = box.client_width;
        double cb_height = box.client_height;
        for (const Pending& p : pending) {
          LayoutPositioned(p, cb_x, cb_y, cb_width, cb_height, &local);
        }
      }
    }
    FinishSubtreeCache(element,
                       {.style_id = style->style_id,
                        .x = x,
                        .y = y,
                        .available_width = available_width,
                        .available_height = available_height,
                        .forced_width = forced_width,
                        .forced_height = forced_height,
                        .result = result},
                       measuring, outer_depth, &local, out);
    return result;
  }

  // Width of a run of text as laid out inside an element with |style|,
  // collapsing runs of white space.
  static double TextRunWidth8(const ComputedStyle* style,
                              std::string_view text) {
    double count = 0;
    bool in_space = true;
    bool any = false;
    for (char c : text) {
      if (IsHtmlSpace(c)) {
        if (!in_space) ++count;
        in_space = true;
      } else {
        ++count;
        in_space = false;
        any = true;
      }
    }
    return any ? count * style->char_width : 0;
  }

  static double TextRunWidth16(const ComputedStyle* style,
                               std::u16string_view text) {
    double count = 0;
    bool in_space = true;
    bool any = false;
    for (size_t i = 0; i < text.size(); ++i) {
      char16_t c = text[i];
      if (c < 0x80 && IsHtmlSpace(static_cast<char>(c))) {
        if (!in_space) ++count;
        in_space = true;
      } else {
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < text.size() &&
            text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
          ++i;
        }
        ++count;
        in_space = false;
        any = true;
      }
    }
    return any ? count * style->char_width : 0;
  }

  static double TextRunWidth(const ComputedStyle* style, const String& text) {
    if (text.empty()) return 0;
    if (text.is_8bit()) {
      return style->pre ? static_cast<double>(text.length()) * style->char_width
                        : TextRunWidth8(style, text.view8());
    }
    std::u16string_view view = text.impl()->view16();
    return style->pre ? CodePoints16(view) * style->char_width
                      : TextRunWidth16(style, view);
  }

  // State of the line box being filled by LayoutFlow.
  struct Line {
    double x = 0;
    double height = 0;
  };

  // Block flow: block-level children stack vertically; inline-level children
  // and text fill line boxes.
  Extent LayoutFlow(Element* parent, const ComputedStyle* style, double x,
                    double y, double width, double height, bool measuring,
                    Cacheability* out) {
    double cursor_y = y;
    double max_width = 0;
    double previous_margin = 0;
    Line line;
    const bool wraps = !measuring && !style->nowrap && width > 0;

    auto end_line = [&]() {
      if (line.x == 0 && line.height == 0) return;
      cursor_y += line.height;
      max_width = std::max(max_width, line.x);
      line = Line();
      previous_margin = 0;
    };
    auto add_text = [&](double text_width) {
      if (wraps && line.x + text_width > width) {
        double total = line.x + text_width;
        double rows = std::ceil(total / width);
        cursor_y += (rows - 1) * style->line_height;
        max_width = std::max(max_width, width);
        line.x = total - (rows - 1) * width;
      } else {
        line.x += text_width;
      }
      line.height = std::max(line.height, style->line_height);
    };

    ForEachFlatChild(parent, measuring, &out->has_slot, [&](Node* child) {
      if (child->IsText()) {
        if (!measuring) child->set_flag(Node::kSubtreeLayoutDirty, false);
        const String& text = static_cast<CharacterData*>(child)->data();
        if (!style->pre) {
          double text_width = TextRunWidth(style, text);
          if (text_width > 0) add_text(text_width);
          return;
        }
        auto add_pre_lines = [&](auto view, auto newline, auto row_width) {
          size_t start = 0;
          while (start <= view.size()) {
            size_t stop = view.find(newline, start);
            bool last = stop == decltype(view)::npos;
            if (last) stop = view.size();
            auto row = view.substr(start, stop - start);
            if (!row.empty() || !last) add_text(row_width(row));
            if (last) break;
            end_line();
            start = stop + 1;
          }
        };
        if (text.is_8bit()) {
          add_pre_lines(text.view8(), '\n', [&](std::string_view row) {
            return static_cast<double>(row.size()) * style->char_width;
          });
        } else {
          add_pre_lines(text.impl()->view16(), u'\n',
                        [&](std::u16string_view row) {
                          return CodePoints16(row) * style->char_width;
                        });
        }
        return;
      }
      if (!child->IsElement()) {
        if (!measuring) child->set_flag(Node::kSubtreeLayoutDirty, false);
        return;
      }
      Element* element = static_cast<Element*>(child);
      const ComputedStyle* child_style = ComputedStyleFor(element);
      if (!child_style ||
          child_style->display == ComputedStyle::Display::kNone) {
        if (!measuring) ClearSubtreeBoxes(element);
        return;
      }
      if (child_style->out_of_flow) {
        if (!measuring) {
          QueuePositioned(element, child_style, x + line.x, cursor_y, out);
        }
        return;
      }
      if (element->HasTag("br")) {
        if (!measuring) {
          LayoutBox& box = data_->boxes[element];
          box = LayoutBox();
          box.x = x + line.x;
          box.y = cursor_y;
          box.height = style->line_height;
          data_->subtrees.erase(element);
          data_->max_content.erase(element);
          ClearChildrenBoxes(element);
          element->set_flag(Node::kSubtreeLayoutDirty, false);
        }
        line.height = std::max(line.height, style->line_height);
        end_line();
        return;
      }
      if (child_style->is_inline_level) {
        BoxResult result = LayoutElement(element, x + line.x, cursor_y, width,
                                         height, kNaN, kNaN, measuring, out);
        if (wraps && line.x > 0 && line.x + result.width > width) {
          end_line();
          result = LayoutElement(element, x, cursor_y, width, height, kNaN,
                                 kNaN, measuring, out);
        }
        line.x += result.width;
        line.height = std::max(line.height, result.height);
        return;
      }
      end_line();
      // Adjacent vertical margins of siblings collapse.
      double margin_top = child_style->LengthOr(LengthId::kMarginTop, width, 0);
      double overlap = std::max(0.0, std::min(previous_margin, margin_top));
      BoxResult result = LayoutElement(element, x, cursor_y - overlap, width,
                                       height, kNaN, kNaN, measuring, out);
      cursor_y += result.height - overlap;
      previous_margin = result.margin_bottom;
      max_width = std::max(max_width, result.width);
    });
    end_line();
    return {max_width, cursor_y - y};
  }

  struct FlexItem {
    CPPGC_STACK_ALLOCATED();

   public:
    Element* element = nullptr;  // null for a run of text
    const ComputedStyle* style = nullptr;
    double base = 0;  // margin-box size on the main axis
    double size = 0;
    double grow = 0;
    double shrink = 1;
  };

  void QueuePositioned(Element* element, const ComputedStyle* style, double x,
                       double y, Cacheability* out) {
    Pending pending{element, x, y};
    if (style->fixed) {
      pending_.front().push_back(pending);
      out->min_escape_depth = 0;
    } else {
      pending_.back().push_back(pending);
      out->min_escape_depth =
          std::min(out->min_escape_depth, pending_.size() - 1);
    }
  }

  Extent LayoutFlex(Element* parent, const ComputedStyle* style, double x,
                    double y, double width, double height, bool measuring,
                    Cacheability* out) {
    const bool is_table_row =
        style->display == ComputedStyle::Display::kTableRow;
    const bool column = style->flex_column && !is_table_row;
    std::vector<FlexItem> items;
    ForEachFlatChild(parent, measuring, &out->has_slot, [&](Node* child) {
      FlexItem item;
      if (child->IsText()) {
        if (!measuring) child->set_flag(Node::kSubtreeLayoutDirty, false);
        item.base =
            TextRunWidth(style, static_cast<CharacterData*>(child)->data());
        if (item.base == 0) return;
        if (column) item.base = style->line_height;
        item.shrink = 0;
        items.push_back(item);
        return;
      }
      if (!child->IsElement()) {
        if (!measuring) child->set_flag(Node::kSubtreeLayoutDirty, false);
        return;
      }
      item.element = static_cast<Element*>(child);
      item.style = ComputedStyleFor(item.element);
      if (!item.style || item.style->display == ComputedStyle::Display::kNone) {
        if (!measuring) ClearSubtreeBoxes(item.element);
        return;
      }
      if (item.style->out_of_flow) {
        if (!measuring) QueuePositioned(item.element, item.style, x, y, out);
        return;
      }
      item.grow = is_table_row ? 1 : item.style->flex_grow;
      item.shrink = item.style->flex_shrink;
      items.push_back(item);
    });
    return column
               ? FlexColumn(style, &items, x, y, width, height, measuring, out)
               : FlexRow(style, &items, x, y, width, height, measuring, out);
  }

  // Distributes |room| over [begin, end) by flex-grow, or takes the overflow
  // away by flex-shrink.
  static void ResolveFlexSizes(std::vector<FlexItem>* items, size_t begin,
                               size_t end, double room) {
    double total = 0, grow = 0, shrink = 0;
    for (size_t i = begin; i < end; ++i) {
      FlexItem& item = (*items)[i];
      item.size = item.base;
      total += item.base;
      grow += item.grow;
      shrink += item.shrink * item.base;
    }
    double free_space = room - total;
    for (size_t i = begin; i < end; ++i) {
      FlexItem& item = (*items)[i];
      if (free_space > 0 && grow > 0) {
        item.size += free_space * item.grow / grow;
      } else if (free_space < 0 && shrink > 0) {
        item.size = std::max(
            0.0, item.size + free_space * item.shrink * item.base / shrink);
      }
    }
  }

  Extent FlexRow(const ComputedStyle* style, std::vector<FlexItem>* items,
                 double x, double y, double width, double height,
                 bool measuring, Cacheability* out) {
    const double gap = style->LengthOr(LengthId::kColumnGap, width, 0);
    const double row_gap = style->LengthOr(LengthId::kRowGap, height, 0);
    const bool wraps = !measuring && style->flex_wrap;
    const bool stretch = style->align_items_stretch;

    for (FlexItem& item : *items) {
      if (!item.element) continue;
      Edges edges = EdgesOf(item.style, width);
      double extra = edges.horizontal_margins() +
                     (item.style->border_box ? 0 : edges.horizontal_inner());
      std::optional<double> basis =
          item.style->Length(LengthId::kFlexBasis, width);
      if (!basis) basis = item.style->Length(LengthId::kWidth, width);
      item.base = basis ? *basis + extra : MaxContentWidth(item.element);
    }

    Extent extent;
    double cursor_y = y;
    size_t begin = 0;
    while (begin < items->size()) {
      // Find the end of this flex line.
      size_t end = begin;
      double used = 0;
      while (end < items->size()) {
        double next = used + (*items)[end].base + (end > begin ? gap : 0);
        if (wraps && end > begin && next > width) break;
        used = next;
        ++end;
      }
      double gaps = gap * static_cast<double>(end - begin - 1);
      if (measuring) {
        for (size_t i = begin; i < end; ++i)
          (*items)[i].size = (*items)[i].base;
      } else {
        ResolveFlexSizes(items, begin, end, width - gaps);
      }
      bool single_line = begin == 0 && end == items->size();
      double cursor_x = x;
      double line_height = 0;
      for (size_t i = begin; i < end; ++i) {
        FlexItem& item = (*items)[i];
        if (!item.element) {
          line_height = std::max(line_height, style->line_height);
        } else {
          bool stretches = stretch && single_line && Definite(height) &&
                           !item.style->Length(LengthId::kHeight, height);
          BoxResult result = LayoutElement(
              item.element, cursor_x, cursor_y, width, height, item.size,
              stretches ? height : kNaN, measuring, out);
          line_height = std::max(line_height, result.height);
        }
        cursor_x += item.size + gap;
      }
      extent.width = std::max(extent.width, cursor_x - x - gap);
      cursor_y += line_height + (end < items->size() ? row_gap : 0);
      begin = end;
    }
    extent.height = cursor_y - y;
    return extent;
  }

  Extent FlexColumn(const ComputedStyle* style, std::vector<FlexItem>* items,
                    double x, double y, double width, double height,
                    bool measuring, Cacheability* out) {
    const double gap = style->LengthOr(LengthId::kRowGap, height, 0);
    const bool stretch = style->align_items_stretch;
    // Items stretch across the container unless they have a width.
    auto item_width = [&](const FlexItem& item) {
      return stretch && !measuring &&
                     !item.style->Length(LengthId::kWidth, width)
                 ? width
                 : kNaN;
    };

    // First pass: natural heights. Runs with the caller's |measuring| flag
    // because when flex sizes do not change (the common case, !changed below)
    // this pass already writes the final boxes and skips the second pass.
    Extent extent;
    double cursor_y = y;
    for (FlexItem& item : *items) {
      if (item.element) {
        BoxResult result =
            LayoutElement(item.element, x, cursor_y, width, kNaN,
                          item_width(item), kNaN, measuring, out);
        item.base = result.height;
        extent.width = std::max(extent.width, result.width);
      } else {
        extent.width = std::max(extent.width, item.base);
        item.base = style->line_height;
      }
      item.size = item.base;
      cursor_y += item.base + gap;
    }
    if (!items->empty()) cursor_y -= gap;
    extent.height = cursor_y - y;
    if (measuring || !Definite(height) || items->empty()) return extent;

    // With a definite height, items grow into the free space, and items that
    // may be smaller than their content (scroll containers, or an explicit
    // min-height) shrink to fit.
    bool changed = false;
    for (FlexItem& item : *items) {
      if (!item.element) continue;
      Edges edges = EdgesOf(item.style, width);
      if (auto basis = item.style->Length(LengthId::kFlexBasis, height)) {
        double basis_size =
            *basis + edges.vertical_margins() +
            (item.style->border_box ? 0 : edges.vertical_inner());
        bool may_be_smaller =
            item.style->scroll_container || item.style->has_min_height;
        if (basis_size > item.base || may_be_smaller) item.base = basis_size;
      }
      if (!item.style->scroll_container && !item.style->has_min_height) {
        item.shrink = 0;
      }
    }
    base::SmallVector<double, 8> natural;
    natural.reserve(items->size());
    for (const FlexItem& item : *items) natural.push_back(item.size);
    ResolveFlexSizes(items, 0, items->size(),
                     height - gap * static_cast<double>(items->size() - 1));
    for (size_t i = 0; i < items->size(); ++i) {
      if (std::abs((*items)[i].size - natural[i]) > 0.01) changed = true;
    }
    if (!changed) return extent;

    // Second pass with the resolved heights.
    cursor_y = y;
    for (FlexItem& item : *items) {
      if (item.element) {
        LayoutElement(item.element, x, cursor_y, width, kNaN, item_width(item),
                      item.size, measuring, out);
      }
      cursor_y += item.size + gap;
    }
    extent.height = cursor_y - gap - y;
    return extent;
  }

  // Lays out an absolutely positioned box against its containing block.
  void LayoutPositioned(const Pending& pending, double cb_x, double cb_y,
                        double cb_width, double cb_height, Cacheability* out) {
    Element* element = pending.element;
    const ComputedStyle* style = ComputedStyleFor(element);
    if (!style) return;
    std::optional<double> left = style->Length(LengthId::kLeft, cb_width);
    std::optional<double> right = style->Length(LengthId::kRight, cb_width);
    std::optional<double> top = style->Length(LengthId::kTop, cb_height);
    std::optional<double> bottom = style->Length(LengthId::kBottom, cb_height);

    double forced_width = kNaN;
    if (!style->Length(LengthId::kWidth, cb_width)) {
      double room = cb_width - left.value_or(0) - right.value_or(0);
      forced_width =
          left && right ? room : std::min(MaxContentWidth(element), room);
    }
    double forced_height = kNaN;
    if (!style->Length(LengthId::kHeight, cb_height) && top && bottom) {
      forced_height = cb_height - *top - *bottom;
    }

    double x = left ? cb_x + *left : pending.static_x;
    double y = top ? cb_y + *top : pending.static_y;
    BoxResult result = LayoutElement(element, x, y, cb_width, cb_height,
                                     forced_width, forced_height, false, out);
    // Boxes anchored to the right or bottom edge can only be placed once
    // their size is known.
    bool moved = false;
    if (!left && right) {
      x = cb_x + cb_width - *right - result.width;
      moved = true;
    }
    if (!top && bottom) {
      y = cb_y + cb_height - *bottom - result.height;
      moved = true;
    }
    if (moved) {
      LayoutElement(element, x, y, cb_width, cb_height, forced_width,
                    forced_height, false, out);
    }
  }

  double SVGNumber(const Element* element, const AtomicString& attribute,
                   double percent_base, double fallback) {
    const AtomicString& value = element->GetAttribute(attribute);
    if (value.is_null()) return fallback;
    if (value.is_8bit()) {
      return ParseCSSLength(value.view8(), percent_base, 16,
                            Viewport::Of(window_))
          .value_or(fallback);
    }
    return ParseCSSLength(value.ToUtf8(), percent_base, 16,
                          Viewport::Of(window_))
        .value_or(fallback);
  }

  // An <svg> element is a replaced inline box; what is inside it is placed
  // by attributes, not by CSS layout.
  BoxResult LayoutSVGRoot(Element* element, const ComputedStyle* style,
                          double x, double y, double available_width,
                          double available_height, bool measuring,
                          Cacheability* out) {
    const LayoutAtoms& atoms = LAtoms();
    double percent_base =
        available_width >= kUnbounded ? kNaN : available_width;
    double width =
        style->Length(LengthId::kWidth, percent_base)
            .value_or(SVGNumber(element, atoms.width, percent_base, 300));
    double height =
        style->Length(LengthId::kHeight, available_height)
            .value_or(SVGNumber(element, atoms.height, available_height, 150));
    if (!measuring) {
      LayoutSVG(element, x, y, width, height, true, out);
    }
    return {width, height, 0};
  }

  void LayoutSVG(Element* element, double x, double y, double viewport_width,
                 double viewport_height, bool is_root, Cacheability* out) {
    if (!is_root) {
      const ComputedStyle* style = ComputedStyleFor(element);
      if (!style || style->display == ComputedStyle::Display::kNone) {
        ClearSubtreeBoxes(element);
        return;
      }
    }
    const LayoutAtoms& atoms = LAtoms();
    const AtomicString& tag = element->local_name();
    LayoutBox box;
    box.x = x;
    box.y = y;
    auto number = [&](const AtomicString& attribute, double base) {
      return SVGNumber(element, attribute, base, 0);
    };
    if (is_root) {
      box.width = viewport_width;
      box.height = viewport_height;
    } else if (tag.EqualsAscii("svg") || tag.EqualsAscii("rect") ||
               tag.EqualsAscii("image") || tag.EqualsAscii("foreignObject") ||
               tag.EqualsAscii("use")) {
      box.x = x + number(atoms.x, viewport_width);
      box.y = y + number(atoms.y, viewport_height);
      box.width = number(atoms.width, viewport_width);
      box.height = number(atoms.height, viewport_height);
    } else if (tag.EqualsAscii("circle")) {
      double r = number(atoms.r, viewport_width);
      box.x = x + number(atoms.cx, viewport_width) - r;
      box.y = y + number(atoms.cy, viewport_height) - r;
      box.width = box.height = 2 * r;
    } else if (tag.EqualsAscii("ellipse")) {
      double rx = number(atoms.rx, viewport_width);
      double ry = number(atoms.ry, viewport_height);
      box.x = x + number(atoms.cx, viewport_width) - rx;
      box.y = y + number(atoms.cy, viewport_height) - ry;
      box.width = 2 * rx;
      box.height = 2 * ry;
    } else if (tag.EqualsAscii("line")) {
      double x1 = number(atoms.x1, viewport_width);
      double x2 = number(atoms.x2, viewport_width);
      double y1 = number(atoms.y1, viewport_height);
      double y2 = number(atoms.y2, viewport_height);
      box.x = x + std::min(x1, x2);
      box.y = y + std::min(y1, y2);
      box.width = std::abs(x2 - x1);
      box.height = std::abs(y2 - y1);
    } else if (tag.EqualsAscii("text") || tag.EqualsAscii("tspan")) {
      box.x = x + number(atoms.x, viewport_width);
      box.y = y + number(atoms.y, viewport_height) - kLineHeight;
      box.width = TextWidth(element->TextContent());
      box.height = kLineHeight;
    }
    box.client_width = box.scroll_width = box.width;
    box.client_height = box.scroll_height = box.height;
    data_->boxes[element] = box;
    if (!is_root) element->set_flag(Node::kSubtreeLayoutDirty, false);

    // Children are placed relative to this element's origin: the box of a
    // nested viewport, plus any translate() in the transform attribute.
    double origin_x = is_root || tag.EqualsAscii("svg") ? box.x : x;
    double origin_y = is_root || tag.EqualsAscii("svg") ? box.y : y;
    const AtomicString& transform_attr = element->GetAttribute(atoms.transform);
    if (!transform_attr.is_null()) {
      std::string owned;
      std::string_view sv;
      if (transform_attr.is_8bit()) {
        sv = transform_attr.view8();
      } else {
        owned = transform_attr.ToUtf8();
        sv = owned;
      }
      size_t translate = sv.find("translate(");
      if (translate != std::string_view::npos) {
        const char* base =
            transform_attr.is_8bit() ? transform_attr.c_str8() : owned.c_str();
        const char* p = base + translate + 10;
        char* end = nullptr;
        origin_x += std::strtod(p, &end);
        while (*end == ',' || *end == ' ') ++end;
        if (*end != ')') origin_y += std::strtod(end, nullptr);
      }
    }
    for (Node* child = element->first(); child; child = child->next_sibling()) {
      if (!child->IsElement()) {
        child->set_flag(Node::kSubtreeLayoutDirty, false);
        continue;
      }
      Element* child_element = static_cast<Element*>(child);
      if (child_element->ns() != Namespace::kSVG) {
        // HTML inside <foreignObject>.
        LayoutElement(child_element, box.x, box.y, box.width, box.height, kNaN,
                      kNaN, false, out);
      } else {
        LayoutSVG(child_element, origin_x, origin_y, viewport_width,
                  viewport_height, false, out);
      }
    }
  }

  Window* window_;
  LayoutData* data_;
  absl::flat_hash_map<const void*, double> pass_max_content_;
  // Light-DOM elements laid out through a <slot> during this pass, so a later
  // display: none <slot> with the same name cannot erase their boxes.
  absl::flat_hash_set<const void*> slotted_in_pass_;
  // One list per positioned ancestor being laid out, innermost last. The
  // first list is for the viewport.
  std::vector<std::vector<Pending>> pending_;
};

LayoutData* DataFor(Document* document) {
  if (!document->layout_data) {
    document->layout_data = std::make_shared<LayoutData>();
  }
  LayoutData* data = static_cast<LayoutData*>(document->layout_data.get());
  uint64_t key = StyleKey(document);
  uint64_t full_version = document->full_layout_version();
  uint64_t style_epoch = StyleEpoch();
  if (data->full_layout_version != full_version ||
      data->style_epoch != style_epoch) {
    data->boxes.clear();
    data->subtrees.clear();
    data->max_content.clear();
    data->full_layout_version = full_version;
    data->style_epoch = style_epoch;
    data->key = key;
    data->done = false;
  } else if (data->key != key) {
    data->key = key;
    data->done = false;
  }
  return data;
}

}  // namespace

void DropCachedLayout(Node* node) {
  if (!node || !node->IsElement()) return;
  Document* document = node->document();
  if (!document || !document->layout_data) return;
  LayoutData* data = static_cast<LayoutData*>(document->layout_data.get());
  data->boxes.erase(node);
  data->subtrees.erase(node);
  data->max_content.erase(node);
}

const LayoutBox& LayoutBoxFor(Element* element) {
  static const LayoutBox* empty = new LayoutBox();
  Document* document = element->document();
  if (!element->is_connected() || !document->default_view()) return *empty;
  LayoutData* data = DataFor(document);
  if (!data->done) {
    data->done = true;
    if (Element* root = document->document_element()) {
      LayoutPass(document, data).Run(root);
    }
  }
  auto it = data->boxes.find(element);
  return it == data->boxes.end() ? *empty : it->second;
}

LayoutRect BoundingClientRect(Element* element) {
  const LayoutBox& box = LayoutBoxFor(element);
  return {box.x, box.y, box.width, box.height};
}

double TextWidth(const String& text) {
  if (text.empty()) return 0;
  if (text.is_8bit()) return static_cast<double>(text.length()) * kCharWidth;
  return CodePoints16(text.impl()->view16()) * kCharWidth;
}

void FontMetrics(Element* element, double* char_width, double* line_height) {
  const ComputedStyle* style = element ? ComputedStyleFor(element) : nullptr;
  *char_width = style ? style->char_width : kCharWidth;
  *line_height = style ? style->line_height : kLineHeight;
}

namespace {

String Pixels(double value) {
  char buffer[32];
  if (value == std::floor(value)) {
    snprintf(buffer, sizeof(buffer), "%.0fpx", value);
  } else {
    snprintf(buffer, sizeof(buffer), "%gpx", value);
  }
  return String::FromLatin1(buffer);
}

bool IsLengthProperty(std::string_view name) {
  static const char* const kPrefixes[] = {"margin-", "padding-", "min-",
                                          "max-"};
  for (const char* prefix : kPrefixes) {
    if (name.substr(0, strlen(prefix)) == prefix) return true;
  }
  if (name.size() > 6 && name.substr(0, 7) == "border-" &&
      name.substr(name.size() - 6) == "-width") {
    return true;
  }
  return name == "top" || name == "left" || name == "right" ||
         name == "bottom" || name == "row-gap" || name == "column-gap" ||
         name == "flex-basis" || name == "text-indent" ||
         name == "letter-spacing" || name == "word-spacing";
}

}  // namespace

String ComputedStyleValue(Element* element, const AtomicString& property) {
  const ComputedStyle* style = ComputedStyleFor(element);
  if (!style || !property.is_8bit()) return String::Empty();
  std::string_view name = property.view8();
  using Display = ComputedStyle::Display;

  if (name == "display") return String::FromUtf8(style->display_keyword);
  if (name == "font-size") return Pixels(style->font_size);
  if (name == "line-height") {
    const std::string* value = style->Get("line-height");
    return !value || *value == "normal" ? String::FromLatin1("normal")
                                        : Pixels(style->line_height);
  }
  if (name == "width" || name == "height") {
    bool is_width = name == "width";
    bool has_box = style->display != Display::kNone &&
                   !(style->display == Display::kInline &&
                     element->ns() != Namespace::kSVG);
    if (!has_box) {
      const std::string* value = style->Get(name);
      return value ? String::FromUtf8(*value) : String::FromLatin1("auto");
    }
    const LayoutBox& box = LayoutBoxFor(element);
    double size = is_width ? box.width : box.height;
    if (!style->border_box) {
      // The used content-box size.
      static const char* const kHorizontal[] = {"padding-left", "padding-right",
                                                "border-left-width",
                                                "border-right-width"};
      static const char* const kVertical[] = {"padding-top", "padding-bottom",
                                              "border-top-width",
                                              "border-bottom-width"};
      for (const char* edge : is_width ? kHorizontal : kVertical) {
        size -= style->Length(edge, box.width).value_or(0);
      }
    }
    return Pixels(std::max(0.0, size));
  }
  if (name == "margin" || name == "padding") {
    std::string out;
    for (const char* side : {"-top", "-right", "-bottom", "-left"}) {
      std::string longhand = std::string(name) + side;
      if (!out.empty()) out.push_back(' ');
      out +=
          ComputedStyleValue(element, AtomicString(std::string_view(longhand)))
              .ToUtf8();
    }
    return String::FromUtf8(out);
  }
  if (const std::string* value = style->Get(name)) {
    if (IsLengthProperty(name)) {
      // Lengths are reported as used pixel values. Percentages that need
      // the containing block stay as written.
      if (auto length = style->Length(name, std::nan(""))) {
        return Pixels(*length);
      }
    }
    return String::FromUtf8(*value);
  }

  // Initial values for the properties pages commonly read. Anything that is
  // not listed reads as "", which is what a browser returns for a property
  // it does not know.
  static const struct {
    const char* name;
    const char* value;
  } kInitialValues[] = {
      {"position", "static"},
      {"visibility", "visible"},
      {"opacity", "1"},
      {"float", "none"},
      {"clear", "none"},
      {"overflow", "visible"},
      {"overflow-x", "visible"},
      {"overflow-y", "visible"},
      {"box-sizing", "content-box"},
      {"font-size", "16px"},
      {"font-family", "serif"},
      {"font-weight", "400"},
      {"font-style", "normal"},
      {"font-variant", "normal"},
      {"font-stretch", "100%"},
      {"font", "16px serif"},
      {"line-height", "normal"},
      {"letter-spacing", "normal"},
      {"word-spacing", "0px"},
      {"text-align", "start"},
      {"text-transform", "none"},
      {"text-indent", "0px"},
      {"text-decoration", "none"},
      {"white-space", "normal"},
      {"word-break", "normal"},
      {"overflow-wrap", "normal"},
      {"tab-size", "8"},
      {"direction", "ltr"},
      {"unicode-bidi", "normal"},
      {"writing-mode", "horizontal-tb"},
      {"color", "rgb(0, 0, 0)"},
      {"background-color", "rgba(0, 0, 0, 0)"},
      {"background-image", "none"},
      {"border-top-width", "0px"},
      {"border-right-width", "0px"},
      {"border-bottom-width", "0px"},
      {"border-left-width", "0px"},
      {"border-top-style", "none"},
      {"border-right-style", "none"},
      {"border-bottom-style", "none"},
      {"border-left-style", "none"},
      {"border-collapse", "separate"},
      {"border-radius", "0px"},
      {"margin-top", "0px"},
      {"margin-right", "0px"},
      {"margin-bottom", "0px"},
      {"margin-left", "0px"},
      {"padding-top", "0px"},
      {"padding-right", "0px"},
      {"padding-bottom", "0px"},
      {"padding-left", "0px"},
      {"top", "auto"},
      {"right", "auto"},
      {"bottom", "auto"},
      {"left", "auto"},
      {"z-index", "auto"},
      {"min-width", "0px"},
      {"min-height", "0px"},
      {"max-width", "none"},
      {"max-height", "none"},
      {"transform", "none"},
      {"transform-origin", "0px 0px"},
      {"transition", "all 0s ease 0s"},
      {"transition-duration", "0s"},
      {"transition-delay", "0s"},
      {"transition-property", "all"},
      {"animation", "none 0s ease 0s 1 normal none running"},
      {"animation-name", "none"},
      {"animation-duration", "0s"},
      {"animation-delay", "0s"},
      {"cursor", "auto"},
      {"pointer-events", "auto"},
      {"user-select", "auto"},
      {"content", "normal"},
      {"zoom", "1"},
      {"vertical-align", "baseline"},
      {"list-style-type", "disc"},
      {"table-layout", "auto"},
      {"flex-direction", "row"},
      {"flex-wrap", "nowrap"},
      {"align-items", "normal"},
      {"justify-content", "normal"},
      {"gap", "normal"},
      {"scroll-behavior", "auto"},
      {"resize", "none"},
      {"outline-width", "0px"},
      {"outline-style", "none"},
      {"fill", "rgb(0, 0, 0)"},
      {"stroke", "none"},
      {"stroke-width", "1px"},
  };
  for (const auto& initial : kInitialValues) {
    if (name == initial.name) return String::FromLatin1(initial.value);
  }
  return String::Empty();
}

}  // namespace mock_dom
}  // namespace v8
