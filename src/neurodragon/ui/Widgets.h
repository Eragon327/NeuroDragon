#pragma once

#include <imgui.h>

#include <string>
#include <string_view>
#include <vector>

namespace neurodragon::ui::widgets {

// Row layout: label on the left, control right-aligned inside the same row. The
// row's right edge is captured by beginRow() so callers do not have to repeat the
// available-width maths.
void                beginRow();
void                labelRow(std::string_view label);
[[nodiscard]] float rowRight();

// Medium-weight section title.
void sectionHeader(char const* label);

// "label ......... value" - the stats-column primitive.
void statRow(char const* label, char const* value, ImU32 valueColor = 0);

// Small dim note (key hints, units).
void hint(char const* text);

// Label on the left and a switch on the right; the whole row is the hit target.
//
// `enabled == false` draws the row faded and inert, and `disabledWhy` becomes the "!" after
// the label - the same marker warnNext() uses and the same tip box - so a switch that
// cannot be used says why on demand instead of leaving the player to guess (2026-12-08).
bool toggle(char const* label, bool* value, char const* disabledWhy = nullptr, bool enabled = true);

// Label, track and editable numeric field in one row; narrow rows stack the track.
// Returns true on the frame the value changed.
//
// The number on the right is clickable: it turns into a text box prefilled with the
// value the row showed. Enter or clicking away commits - the text has to parse as one
// whole finite number, which is then clamped to [min, max]; anything else ("" , "-",
// "1e", "nan") keeps the previous value. Escape always keeps it. `format` is what the
// row displays and what the box is prefilled with; `suffix` is a unit and stays out of
// the box. A disabled row is not editable.
bool slider(
    char const* label,
    float*      value,
    float       min,
    float       max,
    char const* format,
    char const* suffix  = nullptr,
    bool        enabled = true
);
// slider() over an int: the box takes the same text, and a committed fraction is
// rounded to the nearest integer like the track produces.
bool sliderInt(char const* label, int* value, int min, int max, char const* suffix = nullptr);

// Label on the left and a full remaining-width dropdown on the right.
bool combo(char const* label, int* current, char const* const* items, int count);

// Pipeline strip primitives, drawn at explicit screen positions so the menu can
// lay them out without fighting ImGui's cursor.
void nodeBox(ImVec2 pos, ImVec2 size, char const* title, char const* line1, char const* line2, bool active);
void nodeArrow(ImVec2 from, ImVec2 to, bool accent);

// Frame-time sparkline with a 0..maxMs scale.
void frameGraph(ImVec2 pos, ImVec2 size, std::vector<float> const& values, float maxMs);

// The panel's one action button. A zero in either axis of `size` means "auto":
// the width then fits the label plus the button's own padding, the height one line
// of text plus padding. `primary` is the filled accent button - at most one per
// screen - and everything else is the outlined secondary.
//
// The label doubles as the ImGui id, so a label that appears twice in a window
// needs a "##suffix". A button inside ImGui::BeginDisabled() keeps its outline and
// a readable label; it just never reports a press.
bool button(char const* label, ImVec2 size = ImVec2(0, 0), bool primary = false);

// Width button(label) takes with an automatic width. Rows that right-align a button
// need the number before the item exists.
[[nodiscard]] float buttonWidth(char const* label);

// Risk warning for the next labelled control (toggle / combo / segmented): an amber "!"
// right after that control's label text, with `text` shown while it is hovered.
//
// Rule (2026-12-07, user): only for a choice that has a serious, non-obvious cost in the
// release build - e.g. NR after upscaling causes large performance swings - and only
// while that choice is the one selected. Explanations, units and how-to text are not
// warnings: they go in a hint line or nowhere. Diagnostics/TEST rows never get one.
//
// The same marker carries the quieter colour when it explains a disabled control (toggle,
// segmented) instead: that is a reason, not a risk, but it is the same widget and the same
// tip box - the panel has one way to say something about a row, not two (2026-12-08).
void warnNext(char const* text);

// "label ....... (dot) value": a state read-back. The dot and the value share `color`
// (green running / amber waiting / red error / faint off), so the state reads without
// the text. The value is the conclusion; reasons go on the line below, not in it.
void statusRow(char const* label, char const* value, ImU32 color);

// Label on the left and a row of equal-width segments on the right - the choice for a
// short list (multipliers). `enabled[i] == false` greys segment i out, and the first
// non-empty `disabledWhy[i]` among the greyed ones becomes the "!" after the label, so the
// explanation has one place instead of one box per segment. `allDisabled` greys the whole
// row (the label too). Disabled segments are shown, never hidden. Returns true on the frame
// the selection changed.
bool segmented(
    char const*        label,
    int*               current,
    char const* const* items,
    int                count,
    bool const*        enabled     = nullptr,
    char const* const* disabledWhy = nullptr,
    bool               allDisabled = false
);

// Footer action button: kept as the name the footer used; identical to button().
bool footerButton(char const* label, ImVec2 size, bool primary);

// Text helper for the draw-list laid-out parts.
void                text(ImVec2 pos, ImU32 color, char const* value);
[[nodiscard]] float textWidth(char const* value);

} // namespace neurodragon::ui::widgets
