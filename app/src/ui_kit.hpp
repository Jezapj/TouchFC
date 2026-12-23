#pragma once

// The GimmickFC look on ImGui: switches, a two-way toggle, cards, buttons and
// the small icons the menu and the overlay prompt share. Present thread only.

#include <imgui.h>

namespace touchfc::ui {

enum class Kind { Normal, Accent, Danger, Quiet };

inline constexpr ImU32 kInk = IM_COL32(238, 240, 244, 255);
inline constexpr ImU32 kInkDim = IM_COL32(150, 157, 170, 255);
inline constexpr ImU32 kAccent = IM_COL32(46, 200, 110, 255);
inline constexpr ImU32 kAmber = IM_COL32(240, 170, 40, 255);

void set_scale(float dpi_scale);
ImU32 mix(ImU32 a, ImU32 b, float t);
ImU32 ink_on(ImU32 c);  // black or white, whichever reads on the colour

// A titled, rounded section over the full width; its height follows its content.
void card_begin(const char* id, const char* title);
void card_end();
void caption(const char* text);  // small dim heading inside a card

bool button(const char* label, Kind kind, ImVec2 size, const char* tip = nullptr);
// A sliding on/off switch with its label. True when clicked.
bool toggle(const char* label, bool* on, const char* tip = nullptr);
// Two choices joined as one light switch: a click anywhere flips it. cur is 0
// or 1. True when clicked (the caller owns the state).
bool flip_switch(const char* id, const char* a, const char* b, int cur, ImVec2 size, const char* tip = nullptr);
// A dot and a short state, for a row of them.
void status(bool ok, const char* text);
// Text cut to width w with "..." when it does not fit.
void text_fit(ImDrawList* dl, ImFont* font, float size, ImVec2 p, float w, ImU32 col, const char* text);

// Icons, centred on c.
void shirt(ImDrawList* dl, ImVec2 c, float h, ImU32 col, float alpha = 1.f);
void swap_icon(ImDrawList* dl, ImVec2 c, float w, ImU32 col);
void arrow_icon(ImDrawList* dl, ImVec2 c, float w, bool right, ImU32 col);

}  // namespace touchfc::ui
