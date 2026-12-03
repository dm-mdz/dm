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


static int once_cb_called = 0;
static int once_close_cb_called = 0;
static int twice_cb_called = 0;
static int twice_close_cb_called = 0;
static int repeat_cb_called = 0;
static int repeat_close_cb_called = 0;
static int order_cb_called = 0;
static int timer_check_double_call_called = 0;
static int zero_timeout_cb_calls = 0;
static uint64_t start_time;
static dm_timer_st tiny_timer;
static dm_timer_st huge_timer1;
static dm_timer_st huge_timer2;


static void once_close_cb(dm_handle_st* handle) {
  printf("ONCE_CLOSE_CB\n");

  ASSERT_NOT_NULL(handle);
  ASSERT_OK(dm_is_active(handle));

  once_close_cb_called++;
}


static void once_cb(dm_timer_st* handle) {
  printf("ONCE_CB %d\n", once_cb_called);

  ASSERT_NOT_NULL(handle);
  ASSERT_OK(dm_is_active((dm_handle_st*) handle));

  once_cb_called++;

  dm_close((dm_handle_st*)handle, once_close_cb);

  /* Just call this randomly for the code coverage. */
  dm_update_time(dm_default_loop());
}

static void twice_close_cb(dm_handle_st* handle) {
  printf("TWICE_CLOSE_CB\n");

  ASSERT_NOT_NULL(handle);
  ASSERT_OK(dm_is_active(handle));

  twice_close_cb_called++;
}

static void twice_cb(dm_timer_st* handle) {
  printf("TWICE_CB %d\n", twice_cb_called);

  ASSERT_NOT_NULL(handle);
  ASSERT_OK(dm_is_active((dm_handle_st*) handle));

  twice_cb_called++;

  dm_close((dm_handle_st*)handle, twice_close_cb);
}



static void repeat_close_cb(dm_handle_st* handle) {
  printf("REPEAT_CLOSE_CB\n");

  ASSERT_NOT_NULL(handle);

  repeat_close_cb_called++;
}


static void repeat_cb(dm_timer_st* handle) {
  printf("REPEAT_CB\n");

  ASSERT_NOT_NULL(handle);
  ASSERT_EQ(1, dm_is_active((dm_handle_st*) handle));

  repeat_cb_called++;

  if (repeat_cb_called == 5) {
    dm_close((dm_handle_st*)handle, repeat_close_cb);
  }
}


static void never_cb(dm_timer_st* handle) {
  FATAL("never_cb should never be called");
}


TEST_IMPL(timer) {
  dm_timer_st once_timers[10];
  dm_timer_st *once;
  dm_timer_st repeat, never;
  unsigned int i;
  int r;

  start_time = dm_now(dm_default_loop());
  ASSERT_LT(0, start_time);

  /* Let 10 timers time out in 500 ms total. */
  for (i = 0; i < ARRAY_SIZE(once_timers); i++) {
    once = once_timers + i;
    r = dm_timer_init(dm_default_loop(), once);
    ASSERT_OK(r);
    r = dm_timer_start(once, once_cb, i * 50, 0);
    ASSERT_OK(r);
  }

  /* The 11th timer is a repeating timer that runs 4 times */
  r = dm_timer_init(dm_default_loop(), &repeat);
  ASSERT_OK(r);
  r = dm_timer_start(&repeat, repeat_cb, 100, 100);
  ASSERT_OK(r);

  /* The 12th timer should not do anything. */
  r = dm_timer_init(dm_default_loop(), &never);
  ASSERT_OK(r);
  r = dm_timer_start(&never, never_cb, 100, 100);
  ASSERT_OK(r);
  r = dm_timer_stop(&never);
  ASSERT_OK(r);
  dm_unref((dm_handle_st*)&never);

  dm_run(dm_default_loop(), DM_RUN_DEFAULT);

  ASSERT_EQ(10, once_cb_called);
  ASSERT_EQ(10, once_close_cb_called);
  printf("repeat_cb_called %d\n", repeat_cb_called);
  ASSERT_EQ(5, repeat_cb_called);
  ASSERT_EQ(1, repeat_close_cb_called);

  ASSERT_LE(500, dm_now(dm_default_loop()) - start_time);

  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}


TEST_IMPL(timer_start_twice) {
  dm_timer_st once;
  int r;

  r = dm_timer_init(dm_default_loop(), &once);
  ASSERT_OK(r);
  r = dm_timer_start(&once, never_cb, 86400 * 1000, 0);
  ASSERT_OK(r);
  r = dm_timer_start(&once, twice_cb, 10, 0);
  ASSERT_OK(r);
  r = dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  ASSERT_OK(r);

  ASSERT_EQ(1, twice_cb_called);

  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}


TEST_IMPL(timer_init) {
  dm_timer_st handle;

  ASSERT_OK(dm_timer_init(dm_default_loop(), &handle));
  ASSERT_OK(dm_timer_get_repeat(&handle));
  ASSERT_UINT64_LE(0, dm_timer_get_due_in(&handle));
  ASSERT_OK(dm_is_active((dm_handle_st*) &handle));

  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}


static void order_cb_a(dm_timer_st *handle) {
  ASSERT_EQ(order_cb_called++, *(int*)handle->data);
}


static void order_cb_b(dm_timer_st *handle) {
  ASSERT_EQ(order_cb_called++, *(int*)handle->data);
}


TEST_IMPL(timer_order) {
  int first;
  int second;
  dm_timer_st handle_a;
  dm_timer_st handle_b;

  first = 0;
  second = 1;
  ASSERT_OK(dm_timer_init(dm_default_loop(), &handle_a));
  ASSERT_OK(dm_timer_init(dm_default_loop(), &handle_b));

  /* Test for starting handle_a then handle_b */
  handle_a.data = &first;
  ASSERT_OK(dm_timer_start(&handle_a, order_cb_a, 0, 0));
  handle_b.data = &second;
  ASSERT_OK(dm_timer_start(&handle_b, order_cb_b, 0, 0));
  ASSERT_OK(dm_run(dm_default_loop(), DM_RUN_DEFAULT));

  ASSERT_EQ(2, order_cb_called);

  ASSERT_OK(dm_timer_stop(&handle_a));
  ASSERT_OK(dm_timer_stop(&handle_b));

  /* Test for starting handle_b then handle_a */
  order_cb_called = 0;
  handle_b.data = &first;
  ASSERT_OK(dm_timer_start(&handle_b, order_cb_b, 0, 0));

  handle_a.data = &second;
  ASSERT_OK(dm_timer_start(&handle_a, order_cb_a, 0, 0));
  ASSERT_OK(dm_run(dm_default_loop(), DM_RUN_DEFAULT));

  ASSERT_EQ(2, order_cb_called);

  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}


static void zero_timeout_cb(dm_timer_st* handle) {
  ASSERT_OK(dm_timer_start(handle, zero_timeout_cb, 0, 0));
  dm_stop(handle->loop);
  zero_timeout_cb_calls++;
}


TEST_IMPL(timer_zero_timeout) {
  dm_timer_st timer;
  dm_loop_st* loop;

  loop = dm_default_loop();
  ASSERT_OK(dm_timer_init(loop, &timer));
  ASSERT_OK(dm_timer_start(&timer, zero_timeout_cb, 0, 0));
  ASSERT_EQ(1, dm_run(loop, DM_RUN_DEFAULT));  /* because of dm_stop() */
  ASSERT_EQ(1, zero_timeout_cb_calls);
  dm_close((dm_handle_st*) &timer, NULL);
  ASSERT_OK(dm_run(loop, DM_RUN_DEFAULT));
  ASSERT_EQ(1, zero_timeout_cb_calls);

  MAKE_VALGRIND_HAPPY(loop);
  return 0;
}


static void tiny_timer_cb(dm_timer_st* handle) {
  ASSERT_PTR_EQ(handle, &tiny_timer);
  dm_close((dm_handle_st*) &tiny_timer, NULL);
  dm_close((dm_handle_st*) &huge_timer1, NULL);
  dm_close((dm_handle_st*) &huge_timer2, NULL);
}


TEST_IMPL(timer_huge_timeout) {
  ASSERT_OK(dm_timer_init(dm_default_loop(), &tiny_timer));
  ASSERT_OK(dm_timer_init(dm_default_loop(), &huge_timer1));
  ASSERT_OK(dm_timer_init(dm_default_loop(), &huge_timer2));
  ASSERT_OK(dm_timer_start(&tiny_timer, tiny_timer_cb, 1, 0));
  ASSERT_OK(dm_timer_start(&huge_timer1,
                           tiny_timer_cb,
                           0xffffffffffffLL,
                           0));
  ASSERT_OK(dm_timer_start(&huge_timer2, tiny_timer_cb, (uint64_t) -1, 0));
  ASSERT_UINT64_EQ(1, dm_timer_get_due_in(&tiny_timer));
  ASSERT_UINT64_EQ(281474976710655, dm_timer_get_due_in(&huge_timer1));
  ASSERT_UINT64_LE(0, dm_timer_get_due_in(&huge_timer2));
  ASSERT_OK(dm_run(dm_default_loop(), DM_RUN_DEFAULT));
  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}


static void huge_repeat_cb(dm_timer_st* handle) {
  static int ncalls;

  if (ncalls == 0)
    ASSERT_PTR_EQ(handle, &huge_timer1);
  else
    ASSERT_PTR_EQ(handle, &tiny_timer);

  if (++ncalls == 10) {
    dm_close((dm_handle_st*) &tiny_timer, NULL);
    dm_close((dm_handle_st*) &huge_timer1, NULL);
  }
}


TEST_IMPL(timer_huge_repeat) {
  ASSERT_OK(dm_timer_init(dm_default_loop(), &tiny_timer));
  ASSERT_OK(dm_timer_init(dm_default_loop(), &huge_timer1));
  ASSERT_OK(dm_timer_start(&tiny_timer, huge_repeat_cb, 2, 2));
  ASSERT_OK(dm_timer_start(&huge_timer1, huge_repeat_cb, 1, (uint64_t) -1));
  ASSERT_OK(dm_run(dm_default_loop(), DM_RUN_DEFAULT));
  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}


static unsigned int timer_run_once_timer_cb_called;


static void timer_run_once_timer_cb(dm_timer_st* handle) {
  timer_run_once_timer_cb_called++;
}


TEST_IMPL(timer_run_once) {
  dm_timer_st timer_handle;

  ASSERT_OK(dm_timer_init(dm_default_loop(), &timer_handle));
  ASSERT_OK(dm_timer_start(&timer_handle, timer_run_once_timer_cb, 0, 0));
  ASSERT_OK(dm_run(dm_default_loop(), DM_RUN_ONCE));
  ASSERT_EQ(1, timer_run_once_timer_cb_called);

  ASSERT_OK(dm_timer_start(&timer_handle, timer_run_once_timer_cb, 1, 0));
  ASSERT_OK(dm_run(dm_default_loop(), DM_RUN_ONCE));
  ASSERT_EQ(2, timer_run_once_timer_cb_called);

  dm_close((dm_handle_st*) &timer_handle, NULL);
  ASSERT_OK(dm_run(dm_default_loop(), DM_RUN_ONCE));

  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}


TEST_IMPL(timer_is_closing) {
  dm_timer_st handle;

  ASSERT_OK(dm_timer_init(dm_default_loop(), &handle));
  dm_close((dm_handle_st *)&handle, NULL);

  ASSERT_EQ(DM_EINVAL, dm_timer_start(&handle, never_cb, 100, 100));

  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}


TEST_IMPL(timer_null_callback) {
  dm_timer_st handle;

  ASSERT_OK(dm_timer_init(dm_default_loop(), &handle));
  ASSERT_EQ(DM_EINVAL, dm_timer_start(&handle, NULL, 100, 100));

  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}


static uint64_t timer_early_check_expected_time;


static void timer_early_check_cb(dm_timer_st* handle) {
  uint64_t hrtime = dm_hrtime() / 1000000;
  ASSERT_GE(hrtime, timer_early_check_expected_time);
}


TEST_IMPL(timer_early_check) {
  dm_timer_st timer_handle;
  const uint64_t timeout_ms = 10;

  timer_early_check_expected_time = dm_now(dm_default_loop()) + timeout_ms;

  ASSERT_OK(dm_timer_init(dm_default_loop(), &timer_handle));
  ASSERT_OK(dm_timer_start(&timer_handle,
                           timer_early_check_cb,
                           timeout_ms,
                           0));
  ASSERT_OK(dm_run(dm_default_loop(), DM_RUN_DEFAULT));

  dm_close((dm_handle_st*) &timer_handle, NULL);
  ASSERT_OK(dm_run(dm_default_loop(), DM_RUN_DEFAULT));

  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}

static void timer_check_double_call(dm_timer_st* handle) {
  timer_check_double_call_called++;
}

TEST_IMPL(timer_no_double_call_once) {
  dm_timer_st timer_handle;
  const uint64_t timeout_ms = 10;

  ASSERT_OK(dm_timer_init(dm_default_loop(), &timer_handle));
  ASSERT_OK(dm_timer_start(&timer_handle,
                           timer_check_double_call,
                           timeout_ms,
                           timeout_ms));
  dm_sleep(timeout_ms * 2);
  ASSERT_EQ(1, dm_run(dm_default_loop(), DM_RUN_ONCE));
  ASSERT_EQ(1, timer_check_double_call_called);

  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}

TEST_IMPL(timer_no_double_call_nowait) {
  dm_timer_st timer_handle;
  const uint64_t timeout_ms = 10;

  ASSERT_OK(dm_timer_init(dm_default_loop(), &timer_handle));
  ASSERT_OK(dm_timer_start(&timer_handle,
                           timer_check_double_call,
                           timeout_ms,
                           timeout_ms));
  dm_sleep(timeout_ms * 2);
  ASSERT_EQ(1, dm_run(dm_default_loop(), DM_RUN_NOWAIT));
  ASSERT_EQ(1, timer_check_double_call_called);

  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}

TEST_IMPL(timer_no_run_on_unref) {
  dm_timer_st timer_handle;

  ASSERT_OK(dm_timer_init(dm_default_loop(), &timer_handle));
  ASSERT_OK(dm_timer_start(&timer_handle, (dm_timer_cb) abort, 0, 0));
  dm_unref((dm_handle_st*) &timer_handle);
  ASSERT_OK(dm_run(dm_default_loop(), DM_RUN_DEFAULT));

  MAKE_VALGRIND_HAPPY(dm_default_loop());
  return 0;
}
