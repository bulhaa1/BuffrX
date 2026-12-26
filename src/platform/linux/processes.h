// One process as /proc tells it.
#pragma once

#include <cstdint>

#include "../../engine/audio_auto.h"

namespace bx {

// False when there is no such process. The name is empty when it may not be read.
bool process_node(uint32_t pid, AutoProcessNode& node);

}  // namespace bx
