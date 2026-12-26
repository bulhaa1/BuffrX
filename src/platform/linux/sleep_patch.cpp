// Nothing to replace: on Linux the frame wait of libobs is one nanosleep to the time asked, with no spin at the end.
#include "../../engine/sleep_patch.h"

namespace bx {

bool install_sleep_patch(std::string& note) {
  note = "it sleeps already on Linux";
  return false;
}

}  // namespace bx
