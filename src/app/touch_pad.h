#pragma once
// On-screen controls for touchscreens (Android): a D-pad, A, B, L, R, Start, Select and a Menu
// button drawn over the game. Fingers are tracked through SDL finger events; the held GBA buttons
// are read once per frame like a controller. Shown while the player is using the touchscreen and
// hidden once a controller or keyboard is used, until the screen is touched again.
// On other platforms everything here is inert.
#include <SDL3/SDL.h>

#include <cstdint>

struct ImDrawList;

namespace knid::touch_pad {

#if defined(__ANDROID__)
inline constexpr bool kEnabled = true;
#else
inline constexpr bool kEnabled = false;
#endif

// Game screen only. Returns true when the event was a touch it handled. Controller and keyboard
// presses hide the controls (they are still passed on).
bool handle_event(const SDL_Event& e);
// Lets go of every finger (menu opened, game left).
void reset();
// GBA buttons held by fingers, in KEYINPUT bit order (A = bit 0 ... L = bit 9).
std::uint16_t keys();
// True once after the Menu button was tapped.
bool take_menu_press();
bool visible();
// Draws the controls over the game, in ImGui display coordinates.
void draw(ImDrawList* dl, float width, float height);

}  // namespace knid::touch_pad
