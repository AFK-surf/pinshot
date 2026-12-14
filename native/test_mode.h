#pragma once
#include <stdlib.h>
#include <string.h>

static inline int ps_test_cloaked(void) {
  return getenv("PINSHOT_TEST") && getenv("PINSHOT_TEST_CLOAKED");
}

static inline int ps_test_run(void) {
  const char *t = getenv("PINSHOT_TEST");
  return t && *t && strcmp(t, "0") != 0;
}
