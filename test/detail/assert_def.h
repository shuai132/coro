#pragma once

#include <cstdio>
#include <cstdlib>

// clang-format off

#define CORO_TEST_ASSERT_FAIL(e, file, line) \
  ((void)fprintf(stderr, "%s:%d: failed assertion `%s'\n", file, line, e), abort())

#define ASSERT(e) ((void)((e) ? ((void)0) : CORO_TEST_ASSERT_FAIL(#e, __FILE__, __LINE__)))
