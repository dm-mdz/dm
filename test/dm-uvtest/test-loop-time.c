/* Copyright Joyent, Inc. and other Node contributors. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include <dm.h>
#include "task.h"


TEST_IMPL(loop_update_time) {
  uint64_t start;

  start = dm_now(dm_default_loop());
  while (dm_now(dm_default_loop()) - start < 1000)
    ASSERT_OK(dm_run(dm_default_loop(), DM_RUN_NOWAIT));

  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}

static void cb(dm_timer_st* timer) {
  dm_close((dm_handle_st*)timer, NULL);
}

TEST_IMPL(loop_backend_timeout) {
  dm_loop_st *loop = dm_default_loop();
  dm_timer_st timer;
  int r;

  /* The default loop has some internal watchers to initialize. */
  loop->active_handles++;
  r = dm_run(loop, DM_RUN_NOWAIT);
  ASSERT_EQ(1, r);
  loop->active_handles--;
  ASSERT_OK(dm_loop_alive(loop));

  r = dm_timer_init(loop, &timer);
  ASSERT_OK(r);

  ASSERT_OK(dm_loop_alive(loop));
  ASSERT_OK(dm_backend_timeout(loop));

  r = dm_timer_start(&timer, cb, 1000, 0); /* 1 sec */
  ASSERT_OK(r);
  ASSERT_EQ(1000, dm_backend_timeout(loop));

  r = dm_run(loop, DM_RUN_DEFAULT);
  ASSERT_OK(r);
  ASSERT_OK(dm_backend_timeout(loop));

  MAKE_VALGRIND_HAPPY(loop);
  return 0;
}
