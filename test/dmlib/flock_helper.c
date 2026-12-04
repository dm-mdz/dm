/**
 ******************************************************************************
 * @file    flock_helper.c
 * @author  MDZ
 * @version 0.1.0
 * @brief   test_infra_v34 跨进程文件锁辅助子进程（真实 OS 多进程互斥/崩溃释放/继承测试）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/flock.h>
#include <dm/fs_util.h>

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

static uint32 helper__parse_u32(dm_in const char *pcStr, dm_in uint32 u32Default)
{
  char *pcEnd = NULL;
  unsigned long ulVal = 0u;

  if ((NULL == pcStr) || ('\0' == pcStr[0]))
  {
    return u32Default;
  }
  ulVal = strtoul(pcStr, &pcEnd, 10);
  if ((pcEnd == pcStr) || ('\0' != *pcEnd))
  {
    return u32Default;
  }
  return (uint32)ulVal;
}

int main(int argc, char **argv)
{
  const char *pcCmd = NULL;

  if (argc < 3)
  {
    return 10;
  }
  pcCmd = argv[1];

  if (0 == strcmp(pcCmd, "hold"))
  {
    dm_flock_t *pLock = NULL;
    dm_flock_mode_et eMode = DM_FLOCK_EXCLUSIVE;
    uint32 u32Ms = 200u;

    if (argc < 6)
    {
      return 11;
    }
    eMode = (0 == strcmp(argv[3], "shared")) ? DM_FLOCK_SHARED : DM_FLOCK_EXCLUSIVE;
    u32Ms = helper__parse_u32(argv[4], 200u);
    if (DM_OK != dm_flock_open(argv[2], &pLock))
    {
      return 12;
    }
    if (DM_OK != dm_flock_try_lock(pLock, eMode))
    {
      dm_flock_close(pLock);
      return 13;
    }
    if (DM_OK != dm_fs_write_atomic(argv[5], "ready\n", 6u, 0600))
    {
      dm_flock_close(pLock);
      return 14;
    }
    dm_sleep(u32Ms);
    (void)dm_flock_unlock(pLock);
    dm_flock_close(pLock);
    return 0;
  }

  if (0 == strcmp(pcCmd, "crash"))
  {
    dm_flock_t *pLock = NULL;
    uint32 u32Ms = 120u;

    if (argc < 5)
    {
      return 21;
    }
    u32Ms = helper__parse_u32(argv[3], 120u);
    if (DM_OK != dm_flock_open(argv[2], &pLock))
    {
      return 22;
    }
    if (DM_OK != dm_flock_try_lock(pLock, DM_FLOCK_EXCLUSIVE))
    {
      dm_flock_close(pLock);
      return 23;
    }
    if (DM_OK != dm_fs_write_atomic(argv[4], "ready\n", 6u, 0600))
    {
      dm_flock_close(pLock);
      return 24;
    }
    dm_sleep(u32Ms);
    /* 故意不调用 unlock / close 直接异常退出，验证 OS 内核立即释放锁 */
    _exit(9);
  }

  if (0 == strcmp(pcCmd, "sleep"))
  {
    uint32 u32Ms = helper__parse_u32(argv[2], 600u);
    if (argc >= 4)
    {
      (void)dm_fs_write_atomic(argv[3], "ready\n", 6u, 0600);
    }
    dm_sleep(u32Ms);
    return 0;
  }

  if (0 == strcmp(pcCmd, "trylock"))
  {
    dm_flock_t *pLock = NULL;
    int iRc = DM_OK;

    if (DM_OK != dm_flock_open(argv[2], &pLock))
    {
      return 31;
    }
    iRc = dm_flock_try_lock(pLock, DM_FLOCK_EXCLUSIVE);
    dm_flock_close(pLock);
    if (DM_OK == iRc)
    {
      return 0;
    }
    return (DM_BUSY == iRc) ? 2 : 3;
  }

  return 99;
}
