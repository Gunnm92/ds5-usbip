// SPDX-License-Identifier: MIT
// Unit tests of ds5-usbip-client (no hardware, no daemon).
#include "client_check.hpp"

int main() {
  test_core();
#ifndef CLIENT_TEST_CORE_ONLY
  test_linux();
#endif
  if (g_client_failures) {
    std::fprintf(stderr, "client_test: %d failure(s)\n", g_client_failures);
    return 1;
  }
  std::printf("client_test: OK\n");
  return 0;
}
