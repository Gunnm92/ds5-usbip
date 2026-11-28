// SPDX-License-Identifier: MIT
// Minimal checks for the client tests (no framework).
#pragma once
#include <cstdio>

inline int g_client_failures = 0;
#define CHECK(cond) \
  do { \
    if (!(cond)) { \
      std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
      ++g_client_failures; \
    } \
  } while (0)

void test_core();     // client_test_core.cpp: rtp, jitter buffer, settings, status
void test_linux();    // client_test_linux.cpp: device finder; calls test_install()
void test_install();  // client_test_install.cpp: install texts
