// obs_source_create for a screen or window the desktop's dialog asks for: the one that is kept, or a new one that asks.
#pragma once

#include <string>

struct obs_data;
struct obs_source;

namespace bx {

// The signature names the desk a kept answer belongs to; a different desk asks again.
obs_source* picked_source(const char* type, const char* name, obs_data* settings,
                          const std::string& signature = std::string());

// Returns once the desktop's dialog about the screen is out of the way, so another question does not open on top of it. At
// once when a screen was picked at an earlier start; a dialog that is closed without an answer is waited for one minute.
void wait_for_screen_question();

}  // namespace bx
