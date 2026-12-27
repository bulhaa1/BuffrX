// SDL's keys as the engine's key numbers (hotkey_chord.h), for the hotkey recorder. Pure.
#pragma once

#include <SDL3/SDL_keycode.h>
#include <SDL3/SDL_scancode.h>

#include <cstdint>

#include "../../engine/hotkey_chord.h"

namespace bx {

inline unsigned key_of_sdl_scancode(SDL_Scancode code) {
  if (code >= SDL_SCANCODE_A && code <= SDL_SCANCODE_Z) return static_cast<unsigned>('A' + (code - SDL_SCANCODE_A));
  if (code >= SDL_SCANCODE_1 && code <= SDL_SCANCODE_9) return static_cast<unsigned>('1' + (code - SDL_SCANCODE_1));
  switch (code) {
    case SDL_SCANCODE_0: return '0';
    case SDL_SCANCODE_COMMA: return key::comma;
    case SDL_SCANCODE_PERIOD: return key::period;
    case SDL_SCANCODE_LEFTBRACKET: return key::left_bracket;
    case SDL_SCANCODE_RIGHTBRACKET: return key::right_bracket;
    default: return 0;
  }
}

inline unsigned key_of_sdl(SDL_Keycode code, SDL_Scancode scancode = SDL_SCANCODE_UNKNOWN) {
  if (code >= SDLK_A && code <= SDLK_Z) return code - SDLK_A + 'A';
  if (code >= SDLK_0 && code <= SDLK_9) return code;
  if (code >= SDLK_F1 && code <= SDLK_F12) return key::f1 + (code - SDLK_F1);
  if (code >= SDLK_F13 && code <= SDLK_F24) return key::f1 + 12 + (code - SDLK_F13);
  if (code >= SDLK_KP_1 && code <= SDLK_KP_9) return key::numpad0 + 1 + (code - SDLK_KP_1);
  switch (code) {
    case SDLK_KP_0: return key::numpad0;
    case SDLK_SPACE: return key::space;
    case SDLK_TAB: return key::tab;
    case SDLK_RETURN: case SDLK_KP_ENTER: return key::enter;
    case SDLK_ESCAPE: return key::escape;
    case SDLK_BACKSPACE: return key::backspace;
    case SDLK_INSERT: return key::insert;
    case SDLK_DELETE: return key::del;
    case SDLK_HOME: return key::home;
    case SDLK_END: return key::end;
    case SDLK_PAGEUP: return key::page_up;
    case SDLK_PAGEDOWN: return key::page_down;
    case SDLK_LEFT: return key::left;
    case SDLK_UP: return key::up;
    case SDLK_RIGHT: return key::right;
    case SDLK_DOWN: return key::down;
    case SDLK_PRINTSCREEN: return key::print_screen;
    case SDLK_SCROLLLOCK: return key::scroll_lock;
    case SDLK_PAUSE: return key::pause;
    case SDLK_KP_MULTIPLY: return key::multiply;
    case SDLK_KP_PLUS: return key::add;
    case SDLK_KP_MINUS: return key::subtract;
    case SDLK_KP_PERIOD: return key::decimal;
    case SDLK_KP_DIVIDE: return key::divide;
    case SDLK_COMMA: return key::comma;
    case SDLK_PERIOD: return key::period;
    case SDLK_LEFTBRACKET: return key::left_bracket;
    case SDLK_RIGHTBRACKET: return key::right_bracket;
    // The modifiers by themselves: the recorder shows them while they are held.
    case SDLK_LSHIFT: case SDLK_RSHIFT: return 0x10;
    case SDLK_LCTRL: case SDLK_RCTRL: return 0x11;
    case SDLK_LALT: case SDLK_RALT: return 0x12;
    case SDLK_LGUI: case SDLK_RGUI: return 0x5B;
    default: return key_of_sdl_scancode(scancode);
  }
}

}  // namespace bx
