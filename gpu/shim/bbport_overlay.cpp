// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_overlay.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <deque>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <vector>
#include <thread>

#include <SDL3/SDL.h>
#include "bbport_saves.h"
#include "bbport_settings.h"
#include <miniz.h>
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_vulkan.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_low_latency.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

// DejaVu Sans (Cyrillic), embedded (third_party/fonts, Bitstream Vera license).
#ifdef _WIN32
asm(".section .rdata,\"dr\"\n"
    ".balign 16\n"
    ".global bb_font_ttf\n"
    "bb_font_ttf:\n"
    ".incbin \"" BB_FONT_PATH "\"\n"
    ".global bb_font_ttf_end\n"
    "bb_font_ttf_end:\n"
    ".text\n");
#else
asm(".section .rodata\n"
    ".balign 16\n"
    ".hidden bb_font_ttf\n"
    ".global bb_font_ttf\n"
    "bb_font_ttf:\n"
    ".incbin \"" BB_FONT_PATH "\"\n"
    ".hidden bb_font_ttf_end\n"
    ".global bb_font_ttf_end\n"
    "bb_font_ttf_end:\n"
    ".previous\n");
#endif
extern "C" const unsigned char bb_font_ttf[];
extern "C" const unsigned char bb_font_ttf_end[];

extern "C" void runtime_restart(void); // bb-probe (probe.c)
extern "C" int runtime_savedata_wait_idle(unsigned timeout_ms); // bb-probe (runtime_savedata.c)

namespace BbOverlay {

namespace {

std::mutex imgui_mutex; // the ImGui context: window thread (input) and present thread
bool initialized = false;
std::atomic<bool> menu_open{false};
bool l3_down = false, r3_down = false;
bool dirty = false; // settings changed while open: saved on close
// The game's text dialog (SetTextEntry), guarded by imgui_mutex.
bool text_entry_active = false;
std::string text_entry_prompt, text_entry_text;
float base_scale = 1.0f;

// Present rate for the FPS counter.
std::chrono::steady_clock::time_point last_present{};
float frame_ms_avg = 0.0f, last_present_ms = 0.0f;

void SetOpen(bool value) {
    if (menu_open.exchange(value) == value) {
        return;
    }
    ImGui::GetIO().MouseDrawCursor = value;
    if (!value && dirty) {
        dirty = false;
        BbSettings::Save();
    }
}

ImGuiKey KeyFromSdl(SDL_Keycode key) {
    switch (key) {
    case SDLK_TAB: return ImGuiKey_Tab;
    case SDLK_LEFT: return ImGuiKey_LeftArrow;
    case SDLK_RIGHT: return ImGuiKey_RightArrow;
    case SDLK_UP: return ImGuiKey_UpArrow;
    case SDLK_DOWN: return ImGuiKey_DownArrow;
    case SDLK_PAGEUP: return ImGuiKey_PageUp;
    case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
    case SDLK_HOME: return ImGuiKey_Home;
    case SDLK_END: return ImGuiKey_End;
    case SDLK_DELETE: return ImGuiKey_Delete;
    case SDLK_BACKSPACE: return ImGuiKey_Backspace;
    case SDLK_SPACE: return ImGuiKey_Space;
    case SDLK_RETURN: return ImGuiKey_Enter;
    case SDLK_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDLK_ESCAPE: return ImGuiKey_Escape;
    case SDLK_LCTRL: return ImGuiKey_LeftCtrl;
    case SDLK_RCTRL: return ImGuiKey_RightCtrl;
    case SDLK_LSHIFT: return ImGuiKey_LeftShift;
    case SDLK_RSHIFT: return ImGuiKey_RightShift;
    case SDLK_LALT: return ImGuiKey_LeftAlt;
    case SDLK_RALT: return ImGuiKey_RightAlt;
    default: return ImGuiKey_None;
    }
}

ImGuiKey KeyFromGamepad(u8 button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceDown;
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceRight;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

float PixelDensity(SDL_WindowID id) {
    SDL_Window* window = SDL_GetWindowFromID(id);
    const float density = window ? SDL_GetWindowPixelDensity(window) : 1.0f;
    return density > 0.0f ? density : 1.0f;
}

// Marks the settings dirty when a widget changed them.
template <typename T>
void Store(std::atomic<T>& target, T value, bool changed) {
    if (changed) {
        target = value;
        dirty = true;
    }
}

struct QuitText {
    const char *button, *title, *body, *quit, *cancel, *quitting;
};
const QuitText& Quitting() {
    static const QuitText en{"Quit game", "Quit the game?",
                             "Progress since the last save is lost. A save in progress is "
                             "finished first.",
                             "Quit", "Cancel", "Quitting..."};
    return en;
}
std::atomic<bool> quitting{false};

// The same exit as closing the window (SDL_EVENT_QUIT ends the window thread's loop), once a save
// in progress has finished (at most 5 seconds).
void Quit() {
    if (quitting.exchange(true)) {
        return;
    }
    std::thread([] {
        const int waited = runtime_savedata_wait_idle(5000);
        std::printf("Quit: from the settings menu, %s\n",
                    waited == 0 ? "no save in progress"
                    : waited > 0 ? "after waiting for the save in progress to finish"
                                 : "a save still in progress after 5 s (quitting anyway)");
        std::fflush(stdout);
        SDL_Event event{};
        event.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&event);
    }).detach();
}

// The launcher's colours (launcher/uncharted_launcher.py: dark brown panels, gold accents, warm white text).
ImVec4 Hex(uint32_t rgb, float alpha = 1.0f) {
    return ImVec4(float(rgb >> 16 & 0xff) / 255.0f, float(rgb >> 8 & 0xff) / 255.0f, float(rgb & 0xff) / 255.0f, alpha);
}
constexpr uint32_t theme_bg = 0x0d0a07, theme_panel = 0x110d09, theme_surface = 0x15100b, theme_card = 0x1e1710,
                   theme_card_hi = 0x271e15, theme_line = 0x352a1d, theme_text = 0xf3e9d4, theme_muted = 0x9c8e76,
                   theme_gold = 0xe2a64a, theme_gold_hi = 0xf4c46e, theme_gold_dim = 0xa5762f, theme_button = 0x2a2117,
                   theme_button_hi = 0x36291c, theme_track = 0x33281c, theme_warn = 0xe07a4f;

void ApplyTheme(ImGuiStyle& style) {
    ImVec4* c = style.Colors;
    c[ImGuiCol_Text] = Hex(theme_text);
    c[ImGuiCol_TextDisabled] = Hex(theme_muted);
    c[ImGuiCol_WindowBg] = Hex(theme_bg, 0.95f);
    c[ImGuiCol_ChildBg] = Hex(theme_panel, 0.85f);
    c[ImGuiCol_PopupBg] = Hex(theme_surface, 0.98f);
    c[ImGuiCol_Border] = Hex(theme_line);
    c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_FrameBg] = Hex(0x120e0a);
    c[ImGuiCol_FrameBgHovered] = Hex(theme_button);
    c[ImGuiCol_FrameBgActive] = Hex(theme_button_hi);
    c[ImGuiCol_TitleBg] = Hex(theme_panel);
    c[ImGuiCol_TitleBgActive] = Hex(theme_surface);
    c[ImGuiCol_TitleBgCollapsed] = Hex(theme_panel, 0.8f);
    c[ImGuiCol_MenuBarBg] = Hex(theme_panel);
    c[ImGuiCol_ScrollbarBg] = Hex(theme_surface, 0.6f);
    c[ImGuiCol_ScrollbarGrab] = Hex(theme_track);
    c[ImGuiCol_ScrollbarGrabHovered] = Hex(0x463624);
    c[ImGuiCol_ScrollbarGrabActive] = Hex(theme_gold_dim);
    c[ImGuiCol_CheckMark] = Hex(theme_gold);
    c[ImGuiCol_CheckboxSelectedBg] = Hex(theme_button_hi);
    c[ImGuiCol_TreeLines] = Hex(theme_line);
    c[ImGuiCol_DragDropTargetBg] = Hex(theme_gold, 0.15f);
    c[ImGuiCol_SliderGrab] = Hex(theme_gold_dim);
    c[ImGuiCol_SliderGrabActive] = Hex(theme_gold);
    c[ImGuiCol_Button] = Hex(theme_button);
    c[ImGuiCol_ButtonHovered] = Hex(theme_button_hi);
    c[ImGuiCol_ButtonActive] = Hex(theme_gold_dim);
    c[ImGuiCol_Header] = Hex(theme_gold_dim, 0.30f);
    c[ImGuiCol_HeaderHovered] = Hex(theme_gold, 0.22f);
    c[ImGuiCol_HeaderActive] = Hex(theme_gold, 0.40f);
    c[ImGuiCol_Separator] = Hex(theme_line);
    c[ImGuiCol_SeparatorHovered] = Hex(theme_gold_dim);
    c[ImGuiCol_SeparatorActive] = Hex(theme_gold);
    c[ImGuiCol_ResizeGrip] = Hex(theme_gold_dim, 0.25f);
    c[ImGuiCol_ResizeGripHovered] = Hex(theme_gold, 0.6f);
    c[ImGuiCol_ResizeGripActive] = Hex(theme_gold, 0.9f);
    c[ImGuiCol_InputTextCursor] = Hex(theme_gold_hi);
    c[ImGuiCol_Tab] = Hex(theme_card);
    c[ImGuiCol_TabHovered] = Hex(theme_button_hi);
    c[ImGuiCol_TabSelected] = Hex(0x3a2c1c);
    c[ImGuiCol_TabSelectedOverline] = Hex(theme_gold);
    c[ImGuiCol_TabDimmed] = Hex(theme_card);
    c[ImGuiCol_TabDimmedSelected] = Hex(theme_button);
    c[ImGuiCol_TabDimmedSelectedOverline] = Hex(theme_gold_dim);
    c[ImGuiCol_PlotLines] = Hex(theme_gold_dim);
    c[ImGuiCol_PlotLinesHovered] = Hex(theme_gold_hi);
    c[ImGuiCol_PlotHistogram] = Hex(theme_gold_dim);
    c[ImGuiCol_PlotHistogramHovered] = Hex(theme_gold_hi);
    c[ImGuiCol_TableHeaderBg] = Hex(theme_card);
    c[ImGuiCol_TableBorderStrong] = Hex(theme_line);
    c[ImGuiCol_TableBorderLight] = Hex(0x261d14);
    c[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_TableRowBgAlt] = Hex(theme_text, 0.03f);
    c[ImGuiCol_TextLink] = Hex(theme_gold_hi);
    c[ImGuiCol_TextSelectedBg] = Hex(theme_gold, 0.35f);
    c[ImGuiCol_DragDropTarget] = Hex(theme_gold);
    c[ImGuiCol_NavCursor] = Hex(theme_gold);
    c[ImGuiCol_NavWindowingHighlight] = Hex(theme_gold_hi, 0.7f);
    c[ImGuiCol_NavWindowingDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.4f);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.5f);
}

// The page BB_MENU_TEST opens next (test only; MenuTest below).
const char* test_page = nullptr;

// ---- The menu's look: a centred panel over the dimmed game, pages in a sidebar, settings in cards with the label on
// the left and the control on the right, and a footer that explains the setting under the mouse or the controller's
// focus (the controller has no hover tooltips). ----
float K() {
    return base_scale;
}
const char* info_next = nullptr;  // the explanation of the row in focus this frame

void Explain(const char* text) {
    if (text && (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || ImGui::IsItemFocused())) {
        info_next = text;
    }
}

void SectionBegin(const char* title) {
    ImGui::Dummy(ImVec2(0.0f, 4.0f * K()));
    ImGui::PushStyleColor(ImGuiCol_Text, Hex(theme_gold));
    ImGui::TextUnformatted(title);
    ImGui::PopStyleColor();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * K(), 14.0f * K()));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f * K());
    ImGui::PushStyleColor(ImGuiCol_ChildBg, Hex(theme_card, 0.92f));
    ImGui::BeginChild(title, ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding |
                          ImGuiChildFlags_NavFlattened);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}
void SectionEnd() {
    ImGui::EndChild();
}

// The label on the left; the next item fills the right part of the row.
void RowLabel(const char* label) {
    const float x = ImGui::GetCursorPosX();
    const float w = ImGui::GetContentRegionAvail().x;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(x + w * 0.46f);
    ImGui::SetNextItemWidth(-FLT_MIN);
}

bool RowCombo(const char* label, const char* preview, const char* info) {
    RowLabel(label);
    char id[96];
    std::snprintf(id, sizeof(id), "##%s", label);
    const bool open = ImGui::BeginCombo(id, preview, ImGuiComboFlags_HeightLarge);
    if (open) {
        info_next = info;  // the list belongs to this row (the popup is the current window now)
    } else {
        Explain(info);
    }
    return open;
}

void ValueRow(const char* label, const char* value, const char* info = nullptr) {
    RowLabel(label);
    ImGui::TextDisabled("%s", value);
    Explain(info);
}

// A switch like the launcher's: label on the left, the switch at the right end of the row.
bool ToggleSwitch(const char* label, bool& v, const char* info) {
    const float x = ImGui::GetCursorPosX(), w = ImGui::GetContentRegionAvail().x;
    const float h = ImGui::GetFrameHeight(), tw = h * 1.85f;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(x + w - tw);
    char id[96];
    std::snprintf(id, sizeof(id), "##toggle %s", label);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(tw, h));
    if (pressed) {
        v = !v;
    }
    Explain(info);
    const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
    // The knob slides over a few frames.
    ImGuiStorage* storage = ImGui::GetStateStorage();
    const ImGuiID key = ImGui::GetItemID();
    const float target = v ? 1.0f : 0.0f;
    float t = storage->GetFloat(key, target);
    t += (target - t) * std::min(1.0f, ImGui::GetIO().DeltaTime * 14.0f);
    if (std::abs(target - t) < 0.01f) {
        t = target;
    }
    storage->SetFloat(key, t);
    const ImVec4 track = ImLerp(Hex(hot ? 0x3d3022 : theme_track), Hex(hot ? theme_gold_hi : theme_gold), t);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + tw, p.y + h), ImGui::GetColorU32(track), h * 0.5f);
    const float r = h * 0.5f - 3.0f * K();
    dl->AddCircleFilled(ImVec2(p.x + h * 0.5f + t * (tw - h), p.y + h * 0.5f), r,
                        ImGui::GetColorU32(ImLerp(Hex(0xa3957d), Hex(0x1a1408), t)));
    return pressed;
}

void Toggle(const char* label, std::atomic<bool>& value, const char* info) {
    bool v = value;
    const bool changed = ToggleSwitch(label, v, info);  // first: as one argument list, v could be read first
    Store(value, v, changed);
}

void SliderRow(const char* label, std::atomic<float>& value, float lo, float hi, const char* info) {
    RowLabel(label);
    char id[96];
    std::snprintf(id, sizeof(id), "##%s", label);
    float v = value;
    const bool changed = ImGui::SliderFloat(id, &v, lo, hi, "%.2f");
    Explain(info);
    Store(value, v, changed);
}

void Warn(const char* text) {
    ImGui::PushTextWrapPos();
    ImGui::TextColored(Hex(theme_warn), "%s", text);
    ImGui::PopTextWrapPos();
}

bool PrimaryButton(const char* label, const ImVec2& size = ImVec2(0.0f, 0.0f)) {
    ImGui::PushStyleColor(ImGuiCol_Button, Hex(theme_gold));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Hex(theme_gold_hi));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Hex(theme_gold_dim));
    ImGui::PushStyleColor(ImGuiCol_Text, Hex(0x1a1408));
    const bool pressed = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    return pressed;
}

float ButtonWidth(const char* label) {
    return ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2.0f;
}

// A small rounded tag ("IN PLAY").
void Pill(const char* text, uint32_t color) {
    const ImVec2 size = ImGui::CalcTextSize(text);
    const ImVec2 pad(8.0f * K(), 2.0f * K());
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + size.x + pad.x * 2.0f, p.y + size.y + pad.y * 2.0f),
                      ImGui::GetColorU32(Hex(color, 0.16f)), 99.0f);
    dl->AddText(ImVec2(p.x + pad.x, p.y + pad.y), ImGui::GetColorU32(Hex(color)), text);
    ImGui::Dummy(ImVec2(size.x + pad.x * 2.0f, size.y + pad.y * 2.0f));
}

// A card with a gold edge for things that need the player (restart, practice mode). Ended with ImGui::EndChild.
void NoticeBegin(const char* id) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * K(), 12.0f * K()));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f * K());
    ImGui::PushStyleColor(ImGuiCol_ChildBg, Hex(theme_gold, 0.08f));
    ImGui::PushStyleColor(ImGuiCol_Border, Hex(theme_gold_dim));
    ImGui::BeginChild(id, ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_Borders |
                          ImGuiChildFlags_NavFlattened);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
}

// Text on the left, a gold button at the right end of the same line; true when it is pressed.
bool NoticeLine(const char* text, const char* button) {
    const float x = ImGui::GetCursorPosX(), w = ImGui::GetContentRegionAvail().x;
    const float bw = ButtonWidth(button);
    ImGui::AlignTextToFramePadding();
    ImGui::PushTextWrapPos(x + w - bw - 16.0f * K());
    ImGui::TextColored(Hex(theme_gold_hi), "%s", text);
    ImGui::PopTextWrapPos();
    ImGui::SameLine(x + w - bw);
    return PrimaryButton(button);
}

void RestartNotice() {
    auto& s = BbSettings::Get();
    if (s.object_motion != s.startup_object_motion || s.live_resolution != s.startup_live_resolution ||
        BbSettings::ResolutionNeedsRestart()) {
        NoticeBegin("##restart");
        if (NoticeLine("Some changes apply after the game restarts.", "Restart now")) {
            BbSettings::Save();
            runtime_restart();
        }
        ImGui::EndChild();
        ImGui::Dummy(ImVec2(0.0f, 4.0f * K()));
    }
}

const char* NotSupported(bool supported, const char* label, char* buffer, size_t size) {
    if (supported) {
        return label;
    }
    std::snprintf(buffer, size, "%s  (not on this GPU)", label);
    return buffer;
}

// ---- Pages ----

void PicturePage() {
    auto& s = BbSettings::Get();
    RestartNotice();
    SectionBegin("UPSCALER");
    static const char* upscalers[] = {"Off", "FSR 3.1", "FSR 4 (INT8)", "FSR 4.1.1 (INT8)",
                                      "TAA (native anti-aliasing)", "DLSS (NVIDIA RTX)", "XeSS (Intel)"};
    const int upscaler = s.upscaler;
    if (RowCombo("Upscaler", upscalers[upscaler],
                 "How the scene is anti-aliased and upscaled. FSR 3.1 and TAA run on any GPU; FSR 4 needs "
                 "INT8 support, DLSS an NVIDIA RTX card, XeSS works best on Intel Arc.")) {
        for (int i = 0; i < BbSettings::UpscalerCount; ++i) {
            const bool supported = i == BbSettings::UpscalerFsr4     ? s.fsr4_supported.load()
                                   : i == BbSettings::UpscalerFsr411 ? s.fsr411_supported.load()
                                   : i == BbSettings::UpscalerDlss   ? s.dlss_supported.load()
                                   : i == BbSettings::UpscalerXess   ? s.xess_supported.load()
                                                                     : true;
            char label[96];
            ImGui::BeginDisabled(!supported);
            if (ImGui::Selectable(NotSupported(supported, upscalers[i], label, sizeof(label)), i == upscaler)) {
                Store(s.upscaler, i, true);
            }
            ImGui::EndDisabled();
        }
        ImGui::EndCombo();
    }
    char problem_text[512];
    if (const char* problem = s.dlss_problem.load(); problem && upscaler == BbSettings::UpscalerDlss) {
        std::snprintf(problem_text, sizeof(problem_text), "DLSS: %s", problem);
        Warn(problem_text);
    }
    if (const char* problem = s.xess_problem.load(); problem && upscaler == BbSettings::UpscalerXess) {
        std::snprintf(problem_text, sizeof(problem_text), "XeSS: %s", problem);
        Warn(problem_text);
    }
    if (const char* problem = s.fsr4_problem.load()) {
        std::snprintf(problem_text, sizeof(problem_text), "FSR 4 unavailable: %s%s", problem,
                      BbSettings::IsFsr4(s.upscaler) ? "" : " The mode above is active; FSR 4 can be picked again.");
        Warn(problem_text);
    }
    const bool upscaler_on = s.upscaler != BbSettings::UpscalerOff;
    const bool taa = s.upscaler == BbSettings::UpscalerTaa;
    ImGui::BeginDisabled(!upscaler_on || taa);
    const int preset = taa ? BbSettings::NativeAA : s.preset.load();
    char preset_label[64];
    std::snprintf(preset_label, sizeof(preset_label), "%s (x%.1f)", BbSettings::PresetName(preset),
                  BbSettings::PresetScale(preset));
    if (RowCombo("Quality preset", preset_label,
                 BbSettings::FixedRenderSession()
                     ? "How much smaller than the output the scene renders. Changes apply after a restart in this "
                       "session (the render size was fixed at start)."
                     : "How much smaller than the output the scene renders: Native AA keeps the full size and only "
                       "anti-aliases. Applies from the next frame.")) {
        for (int i = 0; i < BbSettings::PresetCount; ++i) {
            char label[96];
            const float scale = BbSettings::PresetScale(i);
            const int output = s.output_res;
            std::snprintf(label, sizeof(label), "%s (x%.1f, render %dx%d)", BbSettings::PresetName(i), scale,
                          int(std::lround(BbSettings::OutputWidths[output] / scale / 2) * 2),
                          int(std::lround(BbSettings::OutputHeights[output] / scale / 2) * 2));
            if (ImGui::Selectable(label, i == preset)) {
                Store(s.preset, i, true);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    char render[48];
    std::snprintf(render, sizeof(render), "%d x %d", s.active_render_width.load(), s.active_render_height.load());
    ValueRow("Scene renders at", render, "The size the game's 3D scene is drawn at right now, before upscaling.");
    if (BbSettings::FixedRenderSession()) {
        ValueRow("Preset at start", BbSettings::PresetName(s.startup_preset));
    }
    if (BbSettings::IsFsr4(s.upscaler)) {
        Toggle("FSR 4 auto exposure", s.fsr4_auto_exposure,
               "FSR 4 normalises colour by exposure to decide when to drop old frames. Try it off if you see "
               "ghosting. Applies at once.");
        Toggle("FSR 4 invert jitter", s.fsr4_invert_jitter,
               "A check for ghosting and smearing with FSR 4. Applies at once.");
    }
    SectionEnd();

    ImGui::BeginDisabled(!upscaler_on);
    SectionBegin("SHARPNESS AND DETAIL");
    Toggle("Sharpening", s.sharpen, "AMD's RCAS sharpening after upscaling.");
    ImGui::BeginDisabled(!s.sharpen);
    SliderRow("Strength", s.sharpness, 0.0f, 2.0f,
              "Up to 1: the upscaler's own sharpening. Above 1 an extra pass is added. Ctrl+click to type a value.");
    ImGui::EndDisabled();
    Toggle("Sub-pixel jitter", s.jitter,
           "The scene shifts by a fraction of a pixel each frame so the upscaler gathers detail from several "
           "frames. Off: history smoothing only.");
    SectionEnd();
    ImGui::EndDisabled();
    if (taa) {
        ImGui::Spacing();
        ImGui::TextDisabled("TAA anti-aliases at the output size, without upscaling; the FSR preset comes back "
                            "when FSR is picked.");
    }
}

void DisplayPage() {
    auto& s = BbSettings::Get();
    RestartNotice();
    SectionBegin("FRAME GENERATION");
    static const char* frame_gens[] = {"Off", "FSR 3 (any GPU)", "DLSS (NVIDIA RTX 40/50)"};
    const int frame_gen = s.frame_gen;
    if (RowCombo("Frame generation", frame_gens[frame_gen],
                 "Frames made between two game frames: 60 FPS on screen becomes 120. Needs Mailbox or Immediate "
                 "presentation and a monitor that fast. Adds a little input latency; menus and videos are not "
                 "generated.")) {
        for (int i = 0; i < BbSettings::FrameGenCount; ++i) {
            const bool supported = i != BbSettings::FrameGenDlss || s.dlssg_max_multiplier > 1;
            char label[96];
            ImGui::BeginDisabled(!supported);
            if (ImGui::Selectable(NotSupported(supported, frame_gens[i], label, sizeof(label)), i == frame_gen)) {
                Store(s.frame_gen, i, true);
            }
            ImGui::EndDisabled();
        }
        ImGui::EndCombo();
    }
    const int max_multiplier = s.frame_gen == BbSettings::FrameGenDlss ? s.dlssg_max_multiplier.load() : 2;
    ImGui::BeginDisabled(s.frame_gen == BbSettings::FrameGenOff || max_multiplier <= 2);
    RowLabel("Multiplier");
    int multiplier = std::min(s.frame_gen_multiplier.load(), max_multiplier);
    if (ImGui::SliderInt("##Multiplier", &multiplier, 2, std::max(max_multiplier, 2), "%dx")) {
        Store(s.frame_gen_multiplier, multiplier, true);
    }
    Explain("Frames shown per game frame. More than 2x needs DLSS frame generation on an RTX 50 card.");
    ImGui::EndDisabled();
    if (const char* problem = s.frame_gen_problem.load()) {
        Warn(problem);
    }
    SectionEnd();

    SectionBegin("RESOLUTION");
    static const char* outputs[] = {"1280 x 720", "1920 x 1080", "2560 x 1440", "3840 x 2160"};
    const int output = s.output_res;
    if (RowCombo("Output resolution", outputs[output],
                 BbSettings::FixedRenderSession()
                     ? "The size of the finished frame and the game's HUD. Applies after a restart."
                     : "The size of the finished frame and the game's HUD. Changes at the next frame; the upscaler's "
                       "history starts again (a short pause).")) {
        for (int i = 0; i < BbSettings::OutputCount; ++i) {
            if (ImGui::Selectable(outputs[i], i == output)) {
                Store(s.output_res, i, true);
            }
        }
        ImGui::EndCombo();
    }
    static const char* live_modes[] = {"Auto (by GPU)", "Off (faster)", "On"};
    const int live = s.live_resolution + 1;
    if (RowCombo("Live resolution changes", live_modes[live],
                 "On: resolution and preset change without a restart, but post-processing stays at 1080p (slower "
                 "on the Steam Deck and older GPUs). Off: everything renders at the preset's size. Auto turns it on "
                 "for strong GPUs. Applies after a restart.")) {
        for (int i = 0; i < 3; ++i) {
            if (ImGui::Selectable(live_modes[i], i == live)) {
                Store(s.live_resolution, i - 1, true);
            }
        }
        ImGui::EndCombo();
    }
    SectionEnd();

    SectionBegin("ON SCREEN");
    Toggle("FPS counter", s.show_fps, "Frames per second in the top corner while you play.");
    SectionEnd();
}

void AdvancedPage() {
    auto& s = BbSettings::Get();
    RestartNotice();
    const bool upscaler_on = s.upscaler != BbSettings::UpscalerOff;
    const bool taa = s.upscaler == BbSettings::UpscalerTaa;
    if (!upscaler_on) {
        ImGui::TextDisabled("These need an upscaler (Picture page).");
    }
    ImGui::BeginDisabled(!upscaler_on);
    ImGui::BeginDisabled(taa);
    SectionBegin("REACTIVE MASK");
    Toggle("Reactive mask", s.reactive,
           "Marks transparent effects (particles, haze) so the upscaler relies less on old frames: fewer trails "
           "behind effects, a little shimmer under them.");
    ImGui::BeginDisabled(!s.reactive);
    SliderRow("Scale", s.reactive_scale, 0.0f, 4.0f, "How strongly effects are marked.");
    SliderRow("Threshold", s.reactive_threshold, 0.0f, 1.0f, "How visible an effect must be before it is marked.");
    SliderRow("Maximum", s.reactive_max, 0.0f, 1.0f, "The most any pixel is marked.");
    bool show_mask = s.debug_view == BbSettings::DebugReactive;
    if (ToggleSwitch("Show the mask", show_mask, "Debug view: the mask instead of the picture.")) {
        s.debug_view = show_mask ? BbSettings::DebugReactive : BbSettings::DebugNone;
    }
    ImGui::EndDisabled();
    SectionEnd();
    ImGui::EndDisabled();

    SectionBegin("MOTION VECTORS");
    Toggle("Character motion vectors", s.object_motion,
           "Exact motion for animated objects: clothing and weapons break up less in motion. Applies after a "
           "restart.");
    bool show_motion = s.debug_view == BbSettings::DebugMotion;
    if (ToggleSwitch("Show motion vectors", show_motion,
                     "Debug view. Red/green: horizontal/vertical motion (8 pixels = full). Blue: the pixel has an "
                     "exact object vector. A moving object with neither is treated as still, which causes trails.")) {
        s.debug_view = show_motion ? BbSettings::DebugMotion : BbSettings::DebugNone;
    }
    SectionEnd();
    ImGui::EndDisabled();
}

// The Saves page: the running game's campaign saves (bbport_saves.h), one card each. Re-read once a second.
void SavesPage() {
    static std::vector<BbSaves::GameSave> games;
    static std::string problem, message;
    static double read_at = -10.0;
    static int load_digit = -1;
    const double now = ImGui::GetTime();
    if (now - read_at > 1.0) {
        games = BbSaves::Games(problem);
        read_at = now;
    }
    if (!problem.empty()) {
        ImGui::TextDisabled("%s", problem.c_str());
        return;
    }
    if (games.empty()) {
        ImGui::TextDisabled("No saves yet: they appear after the game's first autosave.");
    }
    for (const BbSaves::GameSave& g : games) {
        char id[32];
        std::snprintf(id, sizeof(id), "##save%d", g.digit);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * K(), 12.0f * K()));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f * K());
        ImGui::PushStyleColor(ImGuiCol_ChildBg, Hex(g.in_play ? theme_card_hi : theme_card, 0.92f));
        ImGui::PushStyleColor(ImGuiCol_Border, Hex(g.in_play ? theme_gold_dim : theme_line));
        ImGui::BeginChild(id, ImVec2(0.0f, 0.0f),
                          ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding |
                              ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened);
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(2);
        if (ImGui::BeginTable("##row", 3, ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthFixed, 130.0f * K());
            ImGui::TableSetupColumn("where", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("load", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushFont(nullptr, 22.0f);
            ImGui::Text("Game %d", g.digit + 1);
            ImGui::PopFont();
            if (g.in_play) {
                Pill("IN PLAY", theme_gold);
            } else if (g.newest) {
                Pill("CONTINUE", theme_muted);
            }
            ImGui::TableNextColumn();
            if (g.checkpoint.known) {
                ImGui::Text("Chapter %d  -  %s", g.checkpoint.chapter, g.checkpoint.chapter_title);
                if (g.checkpoint.number > 0) {
                    ImGui::TextDisabled("Checkpoint %d  -  %s", g.checkpoint.number, g.checkpoint.name);
                } else {
                    ImGui::TextDisabled("%s", g.checkpoint.name);
                }
            } else {
                ImGui::TextDisabled("Place not known");
            }
            ImGui::TextDisabled("Saved %s", g.date.c_str());
            ImGui::TableNextColumn();
            if (g.in_play ? ImGui::Button("Load") : PrimaryButton("Load")) {
                load_digit = g.digit;
                ImGui::OpenPopup("##load");
            }
            Explain("Restarts the game into this save (it becomes the one Continue starts).");
            if (ImGui::BeginPopupModal("##load", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
                ImGui::Text("Load Game %d?", load_digit + 1);
                ImGui::TextDisabled("The game restarts. Play since your last checkpoint is lost.");
                ImGui::Spacing();
                if (PrimaryButton("Load and restart")) {
                    BbSaves::Load(load_digit, message);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel")) {
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SetItemDefaultFocus();
                ImGui::EndPopup();
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();
        ImGui::Dummy(ImVec2(0.0f, 2.0f * K()));
    }
    ImGui::Spacing();
    if (ImGui::Button("Copy the game in play to a new save")) {
        BbSaves::Copy(message);
        read_at = -10.0;
    }
    Explain("A second save to come back to later. The game in play stays the one you play and Continue starts.");
    if (!message.empty()) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(Hex(theme_gold_hi), "%s", message.c_str());
        ImGui::PopTextWrapPos();
    }
}

// The Checkpoints page: every playable checkpoint of the running game by chapter; a jump plays on a practice copy.
void CheckpointsPage(bool& keep_open) {
    static std::vector<BbSaves::Checkpoint> list;
    static BbSaves::Checkpoint current, target;
    static std::string message;
    static double read_at = -10.0;
    const double now = ImGui::GetTime();
    if (now - read_at > 1.0) {
        list = BbSaves::Checkpoints();
        current = BbSaves::Current();
        read_at = now;
    }
    if (const int result = BbSaves::JumpResult()) {
        message = result > 0 ? "" : result == -1 ? "The game did not find that checkpoint." :
                                   "Checkpoint jumps are not supported in this game version.";
    }
    if (!BbSaves::JumpsAvailable() || list.empty()) {
        ImGui::TextDisabled("Checkpoints are listed once the game runs (Uncharted 1, 2 and 3, EU and US releases).");
        return;
    }
    if (BbSaves::Practising()) {
        NoticeBegin("##practice");
        if (NoticeLine("Practice mode: you play on a copy and your own save stays as it was, until the game "
                       "restarts.",
                       "Keep as a new save")) {
            ImGui::OpenPopup("##keep");
        }
        Explain("The practice copy, as the game last saved it, becomes a new save. The game restarts into it.");
        if (ImGui::BeginPopupModal("##keep", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
            ImGui::TextUnformatted("Keep the practice progress as a new save?");
            ImGui::TextDisabled("The game restarts into it. Your other saves stay as they are.");
            ImGui::Spacing();
            if (PrimaryButton("Keep and restart")) {
                BbSaves::KeepPractice(message);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::SetItemDefaultFocus();
            ImGui::EndPopup();
        }
        ImGui::EndChild();
        ImGui::Dummy(ImVec2(0.0f, 4.0f * K()));
    }
    if (current.known) {
        SectionBegin("YOU ARE HERE");
        ImGui::PushFont(nullptr, 22.0f);
        ImGui::Text("Chapter %d  -  %s", current.chapter, current.chapter_title);
        ImGui::PopFont();
        ImGui::TextDisabled("Checkpoint %d  -  %s", current.number, current.name);
        SectionEnd();
    }
    if (!message.empty()) {
        Warn(message.c_str());
    }
    SectionBegin("CHAPTERS");
    // One entry per chapter, at its first checkpoint: the games' lists go back to an earlier chapter number here and
    // there (Uncharted 1's chapters 8 to 10), and those checkpoints join their chapter.
    std::vector<int> done;
    for (size_t i = 0; i < list.size(); ++i) {
        const int chapter = list[i].chapter;
        if (std::find(done.begin(), done.end(), chapter) != done.end()) {
            continue;
        }
        done.push_back(chapter);
        char header[160];
        std::snprintf(header, sizeof(header), "Chapter %d  -  %s##ch%d", chapter, list[i].chapter_title, chapter);
        if (current.known && current.chapter == chapter) {
            ImGui::SetNextItemOpen(true, ImGuiCond_Appearing);
        }
        if (ImGui::TreeNodeEx(header, ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_FramePadding)) {
            for (size_t k = i; k < list.size(); ++k) {
                const BbSaves::Checkpoint& c = list[k];
                if (c.chapter != chapter) {
                    continue;
                }
                char label[160];
                std::snprintf(label, sizeof(label), "%3d    %s##cp%u", c.number, c.name, c.task);
                const bool here = current.known && current.task == c.task;
                if (here) {
                    ImGui::PushStyleColor(ImGuiCol_Text, Hex(theme_gold_hi));
                }
                if (ImGui::Selectable(label, here)) {
                    target = c;
                    ImGui::OpenPopup("##jump");
                }
                if (here) {
                    ImGui::PopStyleColor();
                }
                Explain(here ? "Where your save is now. Picking it starts this checkpoint again."
                             : "Jump here. The first jump starts practice mode: your own save stays as it is.");
            }
            if (ImGui::BeginPopupModal("##jump", nullptr,
                                       ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
                ImGui::Text("Jump to checkpoint %d  -  %s?", target.number, target.name);
                if (!BbSaves::Practising()) {
                    ImGui::TextDisabled("Practice mode starts: your own save stays as it is now.");
                }
                ImGui::Spacing();
                if (PrimaryButton("Jump")) {
                    if (BbSaves::Jump(target, message)) {
                        message.clear();
                        keep_open = false;
                    }
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel")) {
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SetItemDefaultFocus();
                ImGui::EndPopup();
            }
            ImGui::TreePop();
        }
    }
    SectionEnd();
}

// A sidebar entry: a gold bar and a lighter row on the page shown.
bool NavItem(const char* label, bool selected) {
    const float h = 46.0f * K();
    const float w = ImGui::GetContentRegionAvail().x;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    char id[64];
    std::snprintf(id, sizeof(id), "##nav %s", label);
    const bool pressed = ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (selected) {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), ImGui::GetColorU32(Hex(theme_card_hi)), 8.0f * K());
        dl->AddRectFilled(ImVec2(p.x, p.y + 11.0f * K()), ImVec2(p.x + 4.0f * K(), p.y + h - 11.0f * K()),
                          ImGui::GetColorU32(Hex(theme_gold)), 2.0f * K());
    } else if (hot) {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), ImGui::GetColorU32(Hex(theme_button, 0.8f)), 8.0f * K());
    }
    const float size = ImGui::GetFontSize() * 1.08f;
    dl->AddText(nullptr, size, ImVec2(p.x + 20.0f * K(), p.y + (h - size) * 0.5f),
                ImGui::GetColorU32(Hex(selected ? theme_gold_hi : hot ? theme_text : theme_muted)), label);
    return pressed;
}

void Menu() {
    const float k = K();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    // The game dims behind the menu.
    ImGui::GetBackgroundDrawList()->AddRectFilled(vp->Pos, ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y),
                                                  IM_COL32(0, 0, 0, 150));
    const ImVec2 size(std::min(1120.0f * k, vp->WorkSize.x * 0.94f), std::min(740.0f * k, vp->WorkSize.y * 0.92f));
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.0f * k);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, Hex(theme_bg, 0.97f));
    bool keep_open = true;
    const bool shown = ImGui::Begin("##menu", nullptr,
                                    ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    if (!shown) {
        ImGui::End();
        return;
    }

    enum { PagePicture, PageDisplay, PageSaves, PageCheckpoints, PageAdvanced, PageCount };
    static const char* names[PageCount] = {"Picture", "Display", "Saves", "Checkpoints", "Advanced"};
    static const char* about[PageCount] = {
        "Upscaler, quality preset and sharpness. Changes show at once unless a note says otherwise.",
        "Frame generation, output resolution and what is shown on screen.",
        "Your saves for this game. Load restarts the game into one; nothing here writes over or deletes a save.",
        "Jump to any checkpoint you like. Jumps play on a practice copy until the game restarts.",
        "Fine controls for the upscaler, and debug views."};
    static int page = PagePicture;
    if (test_page) {
        for (int i = 0; i < PageCount; ++i) {
            if (!std::strcmp(test_page, names[i])) {
                page = i;
            }
        }
        test_page = nullptr;
    }
    // L1/R1 (Page Up/Down) change page and Circle (Escape) closes, unless a list or question is open: those keys
    // close it first (last frame's state, as this frame's key handling may already have closed it).
    static bool popup_last = false;
    if (!popup_last) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_PageUp, false)) {
            page = (page + PageCount - 1) % PageCount;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_PageDown, false)) {
            page = (page + 1) % PageCount;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            keep_open = false;
        }
    }

    // Header: the name, the frame rate and a close button.
    const ImVec2 wp = ImGui::GetWindowPos();
    const float header_h = 68.0f * k;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float brand = 28.0f * k;
    dl->AddText(nullptr, brand, ImVec2(wp.x + 28.0f * k, wp.y + (header_h - brand) * 0.5f),
                ImGui::GetColorU32(Hex(theme_gold)), "UNCHARTED");
    const float brand_w = ImGui::GetFont()->CalcTextSizeA(brand, FLT_MAX, 0.0f, "UNCHARTED").x;
    const float small = ImGui::GetFontSize();
    dl->AddText(nullptr, small,
                ImVec2(wp.x + 28.0f * k + brand_w + 14.0f * k, wp.y + (header_h - small) * 0.5f + 2.0f * k),
                ImGui::GetColorU32(Hex(theme_muted)), "PAUSE MENU");
    char fps[32];
    std::snprintf(fps, sizeof(fps), "%.0f FPS", frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f);
    const float close = 34.0f * k;
    const float fps_w = ImGui::CalcTextSize(fps).x;
    dl->AddText(ImVec2(wp.x + size.x - 28.0f * k - close - 18.0f * k - fps_w, wp.y + (header_h - small) * 0.5f),
                ImGui::GetColorU32(Hex(theme_muted)), fps);
    ImGui::SetCursorPos(ImVec2(size.x - 24.0f * k - close, (header_h - close) * 0.5f));
    if (ImGui::InvisibleButton("##close", ImVec2(close, close))) {
        keep_open = false;
    }
    {
        const ImVec2 c = ImGui::GetItemRectMin();
        const bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
        if (hot) {
            dl->AddRectFilled(c, ImVec2(c.x + close, c.y + close), ImGui::GetColorU32(Hex(theme_button)), 8.0f * k);
        }
        const float m = close * 0.32f;
        const ImU32 col = ImGui::GetColorU32(Hex(hot ? theme_gold_hi : theme_muted));
        dl->AddLine(ImVec2(c.x + m, c.y + m), ImVec2(c.x + close - m, c.y + close - m), col, 2.0f * k);
        dl->AddLine(ImVec2(c.x + close - m, c.y + m), ImVec2(c.x + m, c.y + close - m), col, 2.0f * k);
    }
    dl->AddLine(ImVec2(wp.x, wp.y + header_h), ImVec2(wp.x + size.x, wp.y + header_h),
                ImGui::GetColorU32(Hex(theme_line)));

    // Sidebar: the pages, then Resume and Quit at the bottom.
    const float nav_w = 236.0f * k;
    ImGui::SetCursorPos(ImVec2(0.0f, header_h + 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, Hex(theme_panel, 0.9f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * k, 18.0f * k));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * k, 4.0f * k));
    ImGui::BeginChild("##nav", ImVec2(nav_w, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened,
                      ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleColor();
    for (int i = 0; i < PageCount; ++i) {
        if (NavItem(names[i], i == page)) {
            page = i;
        }
        if (i == page) {
            ImGui::SetItemDefaultFocus();
        }
    }
    const float button_h = ImGui::GetFrameHeight() * 1.25f;
    const float bottom =
        button_h * 2.0f + ImGui::GetStyle().ItemSpacing.y * 3.0f + ImGui::GetTextLineHeight() + 18.0f * k;
    ImGui::SetCursorPosY(ImGui::GetWindowHeight() - bottom);
    ImGui::TextDisabled("L1 / R1   change page");
    if (PrimaryButton("Resume", ImVec2(-FLT_MIN, button_h))) {
        keep_open = false;
    }
    const QuitText& q = Quitting();
    ImGui::BeginDisabled(quitting);
    if (ImGui::Button(quitting ? q.quitting : q.button, ImVec2(-FLT_MIN, button_h))) {
        ImGui::OpenPopup("##quit");
    }
    ImGui::EndDisabled();
    ImGui::PopStyleVar(2);
    // The confirmation: mouse, keyboard or controller (D-pad, Cross); Cancel has the focus.
    if (ImGui::BeginPopupModal("##quit", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::TextUnformatted(q.title);
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.0f);
        ImGui::TextDisabled("%s", q.body);
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (PrimaryButton(q.quit)) {
            if (dirty) {
                dirty = false;
                BbSettings::Save();
            }
            Quit();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(q.cancel)) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::SetItemDefaultFocus();
        ImGui::EndPopup();
    }
    ImGui::EndChild();
    dl->AddLine(ImVec2(wp.x + nav_w, wp.y + header_h), ImVec2(wp.x + nav_w, wp.y + size.y),
                ImGui::GetColorU32(Hex(theme_line)));

    // The page: its title and what it is for, the settings (scrolling), and the footer explaining the one in focus.
    ImGui::SameLine(0.0f, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(32.0f * k, 22.0f * k));
    ImGui::BeginChild("##content", ImVec2(0.0f, 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened,
                      ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleVar();
    ImGui::PushFont(nullptr, 30.0f);
    ImGui::TextUnformatted(names[page]);
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, Hex(theme_muted));
    ImGui::PushTextWrapPos();
    ImGui::TextUnformatted(about[page]);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0.0f, 6.0f * k));
    const float footer_h = ImGui::GetTextLineHeightWithSpacing() * 3.0f + 18.0f * k;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild("##body", ImVec2(0.0f, -footer_h), ImGuiChildFlags_NavFlattened);
    ImGui::PopStyleVar();
    info_next = nullptr;
    switch (page) {
    case PagePicture:
        PicturePage();
        break;
    case PageDisplay:
        DisplayPage();
        break;
    case PageSaves:
        SavesPage();
        break;
    case PageCheckpoints:
        CheckpointsPage(keep_open);
        break;
    default:
        AdvancedPage();
        break;
    }
    ImGui::Dummy(ImVec2(0.0f, 8.0f * k));
    ImGui::EndChild();
    const ImVec2 f = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(f.x, f.y + 4.0f * k),
                                        ImVec2(f.x + ImGui::GetContentRegionAvail().x, f.y + 4.0f * k),
                                        ImGui::GetColorU32(Hex(theme_line)));
    ImGui::Dummy(ImVec2(0.0f, 10.0f * k));
    ImGui::PushTextWrapPos();
    if (info_next) {
        ImGui::TextUnformatted(info_next);
    } else {
        ImGui::TextDisabled("Point at a setting to see what it does. Settings are saved as you change them.");
    }
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    popup_last = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    ImGui::End();
    if (!keep_open) {
        SetOpen(false);
    }
}

// The game's text dialog: what is typed, and how to finish (keyboard or controller).
void TextEntryBox() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.42f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(viewport->WorkSize.x * 0.32f, 0.0f),
                                        ImVec2(viewport->WorkSize.x * 0.8f, FLT_MAX));
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImGui::Begin("##text_entry", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextColored(Hex(theme_gold), "%s", text_entry_prompt.c_str());
    ImGui::Separator();
    ImGui::SetWindowFontScale(1.4f);
    ImGui::Text("%s_", text_entry_text.c_str());
    ImGui::SetWindowFontScale(1.0f);
    ImGui::Separator();
    ImGui::TextDisabled("Keyboard: type, Backspace to erase, Enter = OK, Esc = cancel");
    ImGui::TextDisabled("Controller: Cross (A) = OK, Circle (B) = cancel");
    ImGui::End();
}

void FpsCounter() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - pad,
                                   viewport->WorkPos.y + pad),
                            ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.5f);
    ImGui::Begin("##fps", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    const auto& s = BbSettings::Get();
    const char* latency = Vulkan::LowLatency::Name();
    ImGui::Text("%.0f FPS  %.1f ms  %s%s%s", frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f,
                frame_ms_avg,
                s.upscaler == BbSettings::UpscalerFsr3   ? "FSR 3.1"
                : s.upscaler == BbSettings::UpscalerFsr4 ? "FSR 4"
                : s.upscaler == BbSettings::UpscalerFsr411 ? "FSR 4.1.1"
                : s.upscaler == BbSettings::UpscalerTaa ? "TAA"
                : s.upscaler == BbSettings::UpscalerDlss ? "DLSS"
                : s.upscaler == BbSettings::UpscalerXess ? "XeSS"
                                                         : "",
                latency ? "  " : "", latency ? latency : "");
    ImGui::End();
}


// ---- Trophy notices (NotifyTrophy): the console's "trophy earned" box, one at a time ----------
struct Toast {
    int grade = 4;
    std::string game, name;
    std::vector<unsigned char> png;
};
std::mutex toast_mutex;
std::deque<Toast> toast_queue;       // guarded by toast_mutex
std::atomic<bool> toast_busy{false}; // something is queued or on screen
bool toast_on = false;
Toast toast_now;
std::chrono::steady_clock::time_point toast_start;
ImTextureData* toast_icon = nullptr; // one 256x256 texture, rewritten for every notice
ImVec2 toast_icon_uv{1.0f, 1.0f};
constexpr float ToastSeconds = 6.0f;
constexpr int ToastIconSize = 256;

// 8-bit RGB/RGBA PNG without interlacing (what the trophy packs hold) to RGBA.
bool DecodePng(const std::vector<unsigned char>& png, std::vector<unsigned char>& rgba, int& width,
               int& height) {
    static const unsigned char signature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (png.size() < 33 || std::memcmp(png.data(), signature, 8) != 0) {
        return false;
    }
    const auto be32 = [](const unsigned char* p) {
        return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | u32(p[3]);
    };
    std::vector<unsigned char> idat;
    int color_type = -1;
    for (size_t at = 8; at + 12 <= png.size();) {
        const u32 length = be32(&png[at]);
        const unsigned char* type = &png[at + 4];
        if (length > png.size() || at + 12 + length > png.size()) {
            return false;
        }
        const unsigned char* body = &png[at + 8];
        if (std::memcmp(type, "IHDR", 4) == 0 && length >= 13) {
            width = int(be32(body));
            height = int(be32(body + 4));
            color_type = body[9];
            if (body[8] != 8 || (color_type != 2 && color_type != 6) || body[12] != 0) {
                return false;
            }
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            idat.insert(idat.end(), body, body + length);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            break;
        }
        at += 12 + length;
    }
    if (color_type < 0 || width <= 0 || height <= 0 || width > ToastIconSize ||
        height > ToastIconSize || idat.empty()) {
        return false;
    }
    const int bpp = color_type == 6 ? 4 : 3;
    const size_t stride = size_t(width) * bpp;
    std::vector<unsigned char> raw((stride + 1) * height);
    mz_ulong raw_size = mz_ulong(raw.size());
    if (mz_uncompress(raw.data(), &raw_size, idat.data(), mz_ulong(idat.size())) != MZ_OK ||
        raw_size != raw.size()) {
        return false;
    }
    std::vector<unsigned char> pixels(stride * height);
    for (int y = 0; y < height; ++y) {
        const unsigned char* in = &raw[y * (stride + 1)];
        const int filter = *in++;
        unsigned char* row = &pixels[y * stride];
        const unsigned char* up = y ? row - stride : nullptr;
        for (size_t x = 0; x < stride; ++x) {
            const int a = x >= size_t(bpp) ? row[x - bpp] : 0;
            const int b = up ? up[x] : 0;
            const int c = (up && x >= size_t(bpp)) ? up[x - bpp] : 0;
            int predictor = 0;
            switch (filter) {
            case 0: break;
            case 1: predictor = a; break;
            case 2: predictor = b; break;
            case 3: predictor = (a + b) / 2; break;
            case 4: {
                const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b),
                          pc = std::abs(p - c);
                predictor = (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
                break;
            }
            default: return false;
            }
            row[x] = static_cast<unsigned char>(in[x] + predictor);
        }
    }
    rgba.assign(size_t(width) * height * 4, 255);
    for (size_t i = 0; i < size_t(width) * height; ++i) {
        std::memcpy(&rgba[i * 4], &pixels[i * bpp], bpp);
    }
    return true;
}

// Puts the notice's icon into the shared texture (the first notice creates it).
void SetToastIcon(const std::vector<unsigned char>& png) {
    std::vector<unsigned char> rgba;
    int w = 0, h = 0;
    const bool ok = !png.empty() && DecodePng(png, rgba, w, h);
    if (!ok && !toast_icon) {
        return;
    }
    const bool created = toast_icon == nullptr;
    if (created) {
        toast_icon = IM_NEW(ImTextureData)();
        toast_icon->Create(ImTextureFormat_RGBA32, ToastIconSize, ToastIconSize);
        toast_icon->UseColors = true;
    }
    std::memset(toast_icon->Pixels, 0, size_t(ToastIconSize) * ToastIconSize * 4);
    if (ok) {
        for (int y = 0; y < h; ++y) {
            std::memcpy(toast_icon->GetPixelsAt(0, y), &rgba[size_t(y) * w * 4], size_t(w) * 4);
        }
        toast_icon_uv = ImVec2(float(w) / ToastIconSize, float(h) / ToastIconSize);
    } else {
        toast_icon_uv = ImVec2(0.0f, 0.0f); // nothing to show: an empty square
    }
    if (created) {
        ImGui::RegisterUserTexture(toast_icon);
    } else {
        toast_icon->UpdateRect = {0, 0, ToastIconSize, ToastIconSize};
        toast_icon->Updates.push_back(toast_icon->UpdateRect);
        toast_icon->Status = ImTextureStatus_WantUpdates;
    }
}

void TrophyToast() {
    const auto now = std::chrono::steady_clock::now();
    if (!toast_on) {
        std::scoped_lock lock{toast_mutex};
        if (toast_queue.empty()) {
            toast_busy = false;
            return;
        }
        toast_now = std::move(toast_queue.front());
        toast_queue.pop_front();
        toast_on = true;
        toast_start = now;
        SetToastIcon(toast_now.png);
        toast_now.png = {};
    }
    const float t = std::chrono::duration<float>(now - toast_start).count();
    if (t >= ToastSeconds) {
        toast_on = false;
        return;
    }
    const float s = base_scale;
    const float slide = std::min(t / 0.35f, 1.0f);
    const float eased = 1.0f - (1.0f - slide) * (1.0f - slide);
    const float alpha = std::min(1.0f, (ToastSeconds - t) / 0.5f);
    static const ImVec4 colors[] = {ImVec4(0.62f, 0.82f, 0.96f, 1.0f), ImVec4(0.96f, 0.78f, 0.28f, 1.0f),
                                    ImVec4(0.80f, 0.83f, 0.88f, 1.0f), ImVec4(0.82f, 0.52f, 0.24f, 1.0f)};
    static const char* const names[] = {"Platinum trophy earned", "Gold trophy earned",
                                        "Silver trophy earned", "Bronze trophy earned"};
    const int grade = std::clamp(toast_now.grade, 1, 4) - 1;

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
               viewport->WorkPos.y + (18.0f - (1.0f - eased) * 110.0f) * s),
        ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(340.0f * s, 0.0f), ImVec2(FLT_MAX, FLT_MAX));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * s, 12.0f * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f * s);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, Hex(theme_bg, 0.95f));
    ImGui::PushStyleColor(ImGuiCol_Border, colors[grade]);
    ImGui::Begin("##trophy_toast", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    if (toast_icon) {
        ImGui::Image(toast_icon->GetTexRef(), ImVec2(64.0f * s, 64.0f * s), ImVec2(0.0f, 0.0f),
                     toast_icon_uv);
        ImGui::SameLine(0.0f, 12.0f * s);
    }
    ImGui::BeginGroup();
    ImGui::TextColored(colors[grade], "%s", names[grade]);
    ImGui::SetWindowFontScale(1.2f);
    ImGui::TextUnformatted(toast_now.name.c_str());
    ImGui::SetWindowFontScale(1.0f);
    if (!toast_now.game.empty()) {
        ImGui::TextDisabled("%s", toast_now.game.c_str());
    }
    ImGui::EndGroup();
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(4);
}

} // namespace

void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count) {
    std::scoped_lock lock{imgui_mutex};
    if (initialized) {
        return;
    }
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // window positions are not kept
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.BackendPlatformName = "bbport";

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 8.0f;
    style.ChildRounding = 6.0f;
    style.PopupRounding = 6.0f;
    style.FrameRounding = 5.0f;
    style.GrabRounding = 5.0f;
    style.TabRounding = 5.0f;
    style.ScrollbarRounding = 6.0f;
    style.WindowBorderSize = 1.0f;
    style.FramePadding = ImVec2(10.0f, 6.0f);
    style.ItemSpacing = ImVec2(10.0f, 8.0f);
    style.GrabMinSize = 14.0f;
    style.WindowPadding = ImVec2(16.0f, 14.0f);
    style.WindowTitleAlign = ImVec2(0.0f, 0.5f);
    ApplyTheme(style);

    ImFontConfig font_config;
    font_config.FontDataOwnedByAtlas = false;
    io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(bb_font_ttf),
                                   int(bb_font_ttf_end - bb_font_ttf), 18.0f, &font_config);

    const vk::Instance vk_instance = instance.GetInstance();
    ImGui_ImplVulkan_LoadFunctions(
        instance.ApiVersion(),
        [](const char* name, void* user) {
            return VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(
                *static_cast<const vk::Instance*>(user), name);
        },
        const_cast<vk::Instance*>(&vk_instance));

    const VkFormat color_format = static_cast<VkFormat>(format);
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = instance.ApiVersion();
    info.Instance = vk_instance;
    info.PhysicalDevice = instance.GetPhysicalDevice();
    info.Device = instance.GetDevice();
    info.QueueFamily = instance.GetGraphicsQueueFamilyIndex();
    info.Queue = instance.GetGraphicsQueue();
    info.DescriptorPoolSize = 16;
    info.MinImageCount = std::max(image_count, 2u);
    info.ImageCount = std::max(image_count, 2u);
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    if (!ImGui_ImplVulkan_Init(&info)) {
        std::printf("Overlay: ImGui Vulkan backend init failed\n");
        ImGui::DestroyContext();
        return;
    }
    initialized = true;
    std::printf("Overlay: menu ready (Insert or L3+R3)\n");
}

void UpdateTextInput(SDL_Window* window) {
    bool want = false;
    {
        std::scoped_lock lock{imgui_mutex};
        want = initialized && menu_open && ImGui::GetIO().WantTextInput;
    }
    if (want != SDL_TextInputActive(window)) {
        if (want) {
            SDL_StartTextInput(window);
        } else {
            SDL_StopTextInput(window);
        }
    }
}

bool HandleEvent(const SDL_Event& event) {
    std::scoped_lock lock{imgui_mutex};
    if (!initialized) {
        return false;
    }
    ImGuiIO& io = ImGui::GetIO();
    const bool is_open = menu_open;
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        const bool down = event.type == SDL_EVENT_KEY_DOWN;
        if (down && !event.key.repeat &&
            (event.key.key == SDLK_INSERT || (is_open && event.key.key == SDLK_ESCAPE))) {
            SetOpen(event.key.key == SDLK_INSERT ? !is_open : false);
            return true;
        }
        if (!is_open) {
            return false;
        }
        io.AddKeyEvent(ImGuiMod_Ctrl, (event.key.mod & SDL_KMOD_CTRL) != 0);
        io.AddKeyEvent(ImGuiMod_Shift, (event.key.mod & SDL_KMOD_SHIFT) != 0);
        io.AddKeyEvent(ImGuiMod_Alt, (event.key.mod & SDL_KMOD_ALT) != 0);
        if (const ImGuiKey key = KeyFromSdl(event.key.key); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        const bool down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        const u8 button = event.gbutton.button;
        if (button == SDL_GAMEPAD_BUTTON_LEFT_STICK) {
            l3_down = down;
        } else if (button == SDL_GAMEPAD_BUTTON_RIGHT_STICK) {
            r3_down = down;
        }
        if (down && l3_down && r3_down) {
            SetOpen(!is_open);
            return true;
        }
        if (!is_open) {
            return false;
        }
        if (const ImGuiKey key = KeyFromGamepad(button); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT: {
        // Typed characters (Ctrl+click on a slider, a text field): key events alone erase but
        // do not type. SDL sends them while text input is on (UpdateTextInput).
        if (!is_open) {
            return false;
        }
        io.AddInputCharactersUTF8(event.text.text);
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        if (!is_open) {
            return false;
        }
        const float density = PixelDensity(event.motion.windowID);
        io.AddMousePosEvent(event.motion.x * density, event.motion.y * density);
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (!is_open) {
            return false;
        }
        const int button = event.button.button == SDL_BUTTON_LEFT    ? 0
                           : event.button.button == SDL_BUTTON_RIGHT  ? 1
                           : event.button.button == SDL_BUTTON_MIDDLE ? 2
                                                                      : -1;
        if (button >= 0) {
            io.AddMouseButtonEvent(button, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        }
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        if (!is_open) {
            return false;
        }
        io.AddMouseWheelEvent(event.wheel.x, event.wheel.y);
        return true;
    default:
        return false;
    }
}

// Test only: BB_MENU_TEST=<page>@<seconds>[,<page>@<seconds>...]: the menu opens on that page that many seconds
// after the first frame (window captures of the menu in automated runs; while it is open the game gets no input).
void MenuTest() {
    static const char* next = std::getenv("BB_MENU_TEST");
    static const auto start = std::chrono::steady_clock::now();
    static char page[32];
    unsigned seconds = 0;
    if (!next || !*next || std::sscanf(next, "%31[^@]@%u", page, &seconds) != 2 ||
        std::chrono::steady_clock::now() - start < std::chrono::seconds(seconds)) {
        return;
    }
    test_page = page;
    SetOpen(true);
    next = std::strchr(next, ',');
    if (next) {
        ++next;
    }
}
bool Visible() {
    if (initialized) {
        MenuTest();
    }
    return initialized &&
           (menu_open || text_entry_active || BbSettings::Get().show_fps || toast_busy);
}

void NotifyTrophy(int grade, std::string game, std::string name, std::vector<unsigned char> png) {
    std::scoped_lock lock{toast_mutex};
    if (toast_queue.size() < 32) {
        toast_queue.push_back({grade, std::move(game), std::move(name), std::move(png)});
        toast_busy = true;
    }
}

bool CapturesInput() {
    return menu_open || text_entry_active;
}

void SetTextEntry(bool active, const std::string& prompt, const std::string& text) {
    std::scoped_lock lock{imgui_mutex};
    text_entry_active = active;
    text_entry_prompt = prompt;
    text_entry_text = text;
}

// Called for every presented frame: the interval for the FPS readout and BB_FPS_LOG.
void NotePresent() {
    const auto now = std::chrono::steady_clock::now();
    const float ms = std::chrono::duration<float, std::milli>(now - last_present).count();
    last_present = now;
    last_present_ms = ms;
    if (ms > 0.0f && ms < 1000.0f) {
        frame_ms_avg = frame_ms_avg == 0.0f ? ms : frame_ms_avg * 0.95f + ms * 0.05f;
    }
    // BB_FPS_LOG=1: presents per second and the slowest frame, every 5 seconds (test runs).
    static const bool fps_log = [] {
        const char* env = std::getenv("BB_FPS_LOG");
        return env && env[0] == '1';
    }();
    if (fps_log) {
        static auto window_start = now;
        static int frames = 0;
        static float worst = 0.0f;
        ++frames;
        worst = std::max(worst, ms < 1000.0f ? ms : 0.0f);
        const float elapsed = std::chrono::duration<float>(now - window_start).count();
        if (elapsed >= 5.0f) {
            std::printf("Frame rate: %.1f FPS, slowest frame %.1f ms\n", frames / elapsed, worst);
            window_start = now;
            frames = 0;
            worst = 0.0f;
        }
    }
}

void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent) {
    const float ms = last_present_ms;
    if (!Visible()) {
        return;
    }
    std::scoped_lock lock{imgui_mutex};
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(extent.width), float(extent.height));
    io.DeltaTime = ms > 0.0f && ms < 1000.0f ? ms / 1000.0f : 1.0f / 60.0f;
    // UI scale follows the display height (1080p = 1).
    const float scale = std::max(float(extent.height) / 1080.0f, 0.75f);
    if (std::abs(scale - base_scale) > 0.01f) {
        ImGuiStyle& style = ImGui::GetStyle();
        style.ScaleAllSizes(scale / base_scale);
        style.FontScaleMain = scale;
        base_scale = scale;
    }

    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (menu_open) {
        Menu();
    }
    if (BbSettings::Get().show_fps && !menu_open) {
        FpsCounter();
    }
    if (text_entry_active) {
        TextEntryBox();
    }
    TrophyToast();
    ImGui::Render();

    const vk::RenderingAttachmentInfo attachment{
        .imageView = view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {{0, 0}, extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    {
        // Font atlas uploads submit to the graphics queue themselves.
        std::scoped_lock submit_lock{Vulkan::Scheduler::submit_mutex};
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmdbuf);
    }
    cmdbuf.endRendering();
}

} // namespace BbOverlay
