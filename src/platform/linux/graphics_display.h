// The connection libobs draws through on Linux. Windows has no counterpart: Direct3D needs no display to be named first.
#pragma once

#include <string>

namespace bx {

// Connects to the desktop and tells libobs which kind it is. Once, before obs_startup; the connection lives as long as the
// process, because libobs keeps using it. False with `error` when there is no desktop to connect to.
bool open_graphics_display(std::string& error);

// An X11 connection (a Display*) that ends BuffrX the usual way when the X server goes.
void end_with_x11(void* display);

// "wayland" or "x11", once connected.
const char* graphics_display_kind();

}  // namespace bx
