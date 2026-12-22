#define main longshot_property_test
#include "longshot_algo_test.c"
#undef main

int ps_test_longshot(void) {
  return longshot_property_test(0, NULL);
}
