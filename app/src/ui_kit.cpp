#include "ui_kit.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

namespace touchfc::ui {

namespace {
float g_s = 1.f;

ImU32 fade(ImU32 c, float a) {
  const float v = static_cast<float>((c >> IM_COL32_A_SHIFT) & 0xff) * std::clamp(a, 0.f, 1.f);
  return (c & ~IM_COL32_A_MASK) | (static_cast<ImU32>(v) << IM_COL32_A_SHIFT);
}

ImU32 styled(ImU32 c) { return fade(c, ImGui::GetStyle().Alpha); }

// Eases a value kept per widget toward its target.
float ease(ImGuiID id, float target, float rate = 16.f) {
  float* v = ImGui::GetStateStorage()->GetFloatRef(id, target);
  *v += (target - *v) * std::min(1.f, ImGui::GetIO().DeltaTime * rate);
  if (std::fabs(target - *v) < 0.004f) *v = target;
  return *v;
}

const char* label_end(const char* s) {
  const char* e = std::strstr(s, "##");
  return e ? e : s + std::strlen(s);
}
}  // namespace

void set_scale(float dpi_scale) { g_s = dpi_scale > 0.f ? dpi_scale : 1.f; }

ImU32 mix(ImU32 a, ImU32 b, float t) {
  t = std::clamp(t, 0.f, 1.f);
  ImU32 out = 0;
  for (const int sh : {IM_COL32_R_SHIFT, IM_COL32_G_SHIFT, IM_COL32_B_SHIFT, IM_COL32_A_SHIFT}) {
    const float x = static_cast<float>((a >> sh) & 0xff), y = static_cast<float>((b >> sh) & 0xff);
    out |= static_cast<ImU32>(std::lround(x + (y - x) * t)) << sh;
  }
  return out;
}

ImU32 ink_on(ImU32 c) {
  const float l = 0.299f * static_cast<float>((c >> IM_COL32_R_SHIFT) & 0xff) +
                  0.587f * static_cast<float>((c >> IM_COL32_G_SHIFT) & 0xff) +
                  0.114f * static_cast<float>((c >> IM_COL32_B_SHIFT) & 0xff);
  return l > 150.f ? IM_COL32(10, 10, 12, 255) : IM_COL32(250, 250, 250, 255);
}

void card_begin(const char* id, const char* title) {
  ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(27, 30, 36, 255));
  ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(255, 255, 255, 16));
  ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.f * g_s);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.f * g_s, 11.f * g_s));
  ImGui::BeginChild(id, ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                    ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
  ImGui::PopStyleVar(2);
  ImGui::PopStyleColor(2);
  if (title && title[0]) caption(title);
}

void card_end() { ImGui::EndChild(); }

void caption(const char* text) {
  ImGui::PushStyleColor(ImGuiCol_Text, kInkDim);
  ImGui::TextUnformatted(text);
  ImGui::PopStyleColor();
}

bool button(const char* label, Kind kind, ImVec2 size, const char* tip) {
  struct Set {
    ImU32 base, hot, down, text, line;
  };
  static constexpr Set kSets[] = {
      {IM_COL32(43, 48, 57, 255), IM_COL32(56, 62, 73, 255), IM_COL32(66, 73, 86, 255), kInk, IM_COL32(255, 255, 255, 18)},
      {IM_COL32(41, 184, 107, 255), IM_COL32(56, 209, 128, 255), IM_COL32(33, 158, 92, 255), IM_COL32(8, 20, 13, 255), 0},
      {IM_COL32(74, 32, 38, 255), IM_COL32(196, 52, 62, 255), IM_COL32(166, 40, 50, 255), IM_COL32(255, 196, 200, 255),
       IM_COL32(226, 82, 92, 120)},
      {IM_COL32(255, 255, 255, 0), IM_COL32(255, 255, 255, 20), IM_COL32(255, 255, 255, 34), IM_COL32(200, 205, 214, 255),
       IM_COL32(255, 255, 255, 36)},
  };
  const Set& k = kSets[static_cast<int>(kind)];
  ImGui::PushStyleColor(ImGuiCol_Button, k.base);
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, k.hot);
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, k.down);
  ImGui::PushStyleColor(ImGuiCol_Text, k.text);
  ImGui::PushStyleColor(ImGuiCol_Border, k.line);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, k.line ? 1.f : 0.f);
  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 7.f * g_s);
  const bool hit = ImGui::Button(label, size);
  ImGui::PopStyleVar(2);
  ImGui::PopStyleColor(5);
  if (tip) ImGui::SetItemTooltip("%s", tip);
  return hit;
}

bool toggle(const char* label, bool* on, const char* tip) {
  const float h = ImGui::GetFontSize() * 1.1f, w = h * 1.8f, row = std::max(h, ImGui::GetFontSize()) + 6.f * g_s;
  const char* end = label_end(label);
  const ImVec2 ts = ImGui::CalcTextSize(label, end);
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const float full = std::max(w + 9.f * g_s + ts.x, 1.f);
  const bool hit = ImGui::InvisibleButton(label, ImVec2(full, row));
  if (hit) *on = !*on;
  const bool hot = ImGui::IsItemHovered();
  const float t = ease(ImGui::GetItemID(), *on ? 1.f : 0.f);
  auto* dl = ImGui::GetWindowDrawList();
  const float y = p.y + 0.5f * (row - h);
  const ImU32 track = mix(hot ? IM_COL32(74, 81, 94, 255) : IM_COL32(58, 64, 75, 255), kAccent, t);
  dl->AddRectFilled(ImVec2(p.x, y), ImVec2(p.x + w, y + h), styled(track), 0.5f * h);
  const float r = 0.5f * h - 2.5f * g_s;
  dl->AddCircleFilled(ImVec2(p.x + 0.5f * h + t * (w - h), y + 0.5f * h), r, styled(IM_COL32(250, 251, 252, 255)));
  dl->AddText(ImVec2(p.x + w + 9.f * g_s, p.y + 0.5f * (row - ts.y)), styled(mix(kInkDim, kInk, std::max(t, hot ? 1.f : 0.f))),
              label, end);
  if (tip) ImGui::SetItemTooltip("%s", tip);
  return hit;
}

bool flip_switch(const char* id, const char* a, const char* b, int cur, ImVec2 size, const char* tip) {
  if (size.y <= 0.f) size.y = ImGui::GetFrameHeight();
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const bool hit = ImGui::InvisibleButton(id, size);
  const bool hot = ImGui::IsItemHovered();
  if (hot) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  const float t = ease(ImGui::GetItemID(), cur ? 1.f : 0.f, 14.f);
  auto* dl = ImGui::GetWindowDrawList();
  const float r = 0.5f * size.y, in = 3.f * g_s, half = 0.5f * size.x;
  dl->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), styled(IM_COL32(15, 17, 21, 255)), r);
  dl->AddRect(p, ImVec2(p.x + size.x, p.y + size.y), styled(hot ? IM_COL32(255, 255, 255, 60) : IM_COL32(255, 255, 255, 26)), r);
  const float x = p.x + t * half;
  dl->AddRectFilled(ImVec2(x + in, p.y + in), ImVec2(x + half - in, p.y + size.y - in), styled(kAccent), r - in);
  const char* lab[2] = {a, b};
  for (int i = 0; i < 2; ++i) {
    const ImVec2 ts = ImGui::CalcTextSize(lab[i]);
    const float lit = i ? t : 1.f - t;
    dl->AddText(ImVec2(p.x + (0.5f + i) * half - 0.5f * ts.x, p.y + 0.5f * (size.y - ts.y)),
                styled(mix(hot ? kInk : kInkDim, IM_COL32(8, 20, 13, 255), lit)), lab[i]);
  }
  if (tip) ImGui::SetItemTooltip("%s", tip);
  return hit;
}

void status(bool ok, const char* text) {
  const float fs = ImGui::GetFontSize(), r = fs * 0.22f;
  const ImVec2 p = ImGui::GetCursorScreenPos();
  const ImU32 c = ok ? kAccent : kAmber;
  auto* dl = ImGui::GetWindowDrawList();
  dl->AddCircleFilled(ImVec2(p.x + 1.6f * r, p.y + 0.55f * fs), 1.6f * r, fade(c, 0.22f));
  dl->AddCircleFilled(ImVec2(p.x + 1.6f * r, p.y + 0.55f * fs), r, c);
  ImGui::Dummy(ImVec2(3.2f * r, fs));
  ImGui::SameLine(0.f, 5.f * g_s);
  ImGui::PushStyleColor(ImGuiCol_Text, ok ? IM_COL32(206, 211, 220, 255) : IM_COL32(236, 200, 140, 255));
  ImGui::TextUnformatted(text);
  ImGui::PopStyleColor();
}

void text_fit(ImDrawList* dl, ImFont* font, float size, ImVec2 p, float w, ImU32 col, const char* text) {
  if (font->CalcTextSizeA(size, FLT_MAX, 0.f, text).x <= w) {
    dl->AddText(font, size, p, col, text);
    return;
  }
  const float dots = font->CalcTextSizeA(size, FLT_MAX, 0.f, "...").x;
  const char* rest = text;
  const float used = font->CalcTextSizeA(size, std::max(1.f, w - dots), 0.f, text, nullptr, &rest).x;
  dl->AddText(font, size, p, col, text, rest);
  dl->AddText(font, size, ImVec2(p.x + used, p.y), col, "...");
}

void shirt(ImDrawList* dl, ImVec2 c, float h, ImU32 col, float alpha) {
  static constexpr float kP[][2] = {{0.f, -0.33f},   {-0.15f, -0.45f}, {-0.29f, -0.41f}, {-0.56f, -0.19f}, {-0.43f, 0.04f},
                                    {-0.29f, -0.07f}, {-0.29f, 0.46f},  {0.29f, 0.46f},   {0.29f, -0.07f},  {0.43f, 0.04f},
                                    {0.56f, -0.19f},  {0.29f, -0.41f},  {0.15f, -0.45f}};
  constexpr int kN = static_cast<int>(sizeof(kP) / sizeof(kP[0]));
  ImVec2 q[kN];
  for (int i = 0; i < kN; ++i)  // clockwise, as ImGui's anti-aliased fill wants
    q[i] = ImVec2(c.x + kP[kN - 1 - i][0] * h, c.y + kP[kN - 1 - i][1] * h);
  dl->AddConcavePolyFilled(q, kN, fade(col, alpha));
  // A soft shade under the sleeves and a light rim, so white and black kits
  // both show on the dark card.
  const ImU32 rim = ink_on(col) == IM_COL32(10, 10, 12, 255) ? IM_COL32(0, 0, 0, 90) : IM_COL32(255, 255, 255, 110);
  dl->AddPolyline(q, kN, fade(rim, alpha), ImDrawFlags_Closed, std::max(1.f, h * 0.035f));
}

void arrow_icon(ImDrawList* dl, ImVec2 c, float w, bool right, ImU32 col) {
  const float d = right ? 1.f : -1.f, hw = 0.5f * w, hd = 0.3f * w, th = std::max(1.5f, 0.11f * w);
  const ImVec2 tip(c.x + d * hw, c.y);
  dl->AddLine(ImVec2(c.x - d * hw, c.y), tip, col, th);
  dl->AddLine(ImVec2(tip.x - d * hd, c.y - hd), tip, col, th);
  dl->AddLine(ImVec2(tip.x - d * hd, c.y + hd), tip, col, th);
}

void swap_icon(ImDrawList* dl, ImVec2 c, float w, ImU32 col) {
  arrow_icon(dl, ImVec2(c.x, c.y - 0.24f * w), w, true, col);
  arrow_icon(dl, ImVec2(c.x, c.y + 0.24f * w), w, false, col);
}

}  // namespace touchfc::ui
