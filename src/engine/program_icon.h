// The picture the desktop shows for a program (the interface's app rows), as straight-alpha BGRA. False when it has none.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace bx {

bool program_icon(const std::string& program_path, int box, std::vector<uint8_t>& bgra, int& width, int& height);

}  // namespace bx
