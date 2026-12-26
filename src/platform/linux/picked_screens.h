// obs_source_create for a screen or window the desktop's dialog asks for: the one that is kept, or a new one that asks.
#pragma once

struct obs_data;
struct obs_source;

namespace bx {

obs_source* picked_source(const char* type, const char* name, obs_data* settings);

}  // namespace bx
