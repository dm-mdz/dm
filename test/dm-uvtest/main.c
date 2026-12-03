/* dm-uvtest —— 适配后的 dm_* 接口最小测试入口。
 * 调用选定的 TEST_IMPL 函数(它们已从 uv_* 替换为 dm_*)。
 */

#include "task.h"
#include "dm.h"

#include <stdio.h>

/* 选定测试的 TEST_IMPL 声明(来自各 test-*.c) */
int run_test_timer(void);
int run_test_timer_init(void);
int run_test_idle_starvation(void);
int run_test_loop_update_time(void);
int run_test_hrtime(void);
int run_test_get_loadavg(void);

int main(void)
{
  int failed = 0;

  printf("=== dm-uvtest:适配后的 dm_* 接口测试 ===\n");
  failed += run_test_timer();
  failed += run_test_timer_init();
  failed += run_test_idle_starvation();
  failed += run_test_loop_update_time();
  failed += run_test_hrtime();
  failed += run_test_get_loadavg();

  printf("结果:%s\n", failed == 0 ? "全部通过" : "有失败");
  return failed != 0;
}
