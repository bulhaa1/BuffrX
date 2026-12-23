// Standalone runner for the HDR thumbnail conversion tests (real swscale, no files).
#include <cstdio>

int g_checks = 0;
int g_failures = 0;

void check(bool condition, const char* name) {
  ++g_checks;
  if (condition) {
    std::printf("  ok   %s\n", name);
  } else {
    ++g_failures;
    std::printf("  FAIL %s\n", name);
  }
}

#include "hdr_tonemap_tests.h"
#include "hdr_thumbnail_tests.h"
#include "hdr_frame_convert_tests.h"

int main() {
  test_hdr_tonemap();
  test_hdr_thumbnail();
  test_hdr_frame_convert();
  std::printf("checks: %d, failures: %d\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
