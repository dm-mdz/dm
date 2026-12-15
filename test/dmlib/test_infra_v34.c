/**
 ******************************************************************************
 * @file    test_infra_v34.c
 * @author  MDZ
 * @version 0.1.0
 * @brief   DM v3.4.0-core Layer-2 基础层全量单测（TC-FLK-01..10 / TC-SHA-01..08 / TC-FSU-01..12）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/flock.h>
#include <dm/fs_util.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <aclapi.h>
#include <sddl.h>
#include <wchar.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#define TEST_V34_WATCHDOG_MS 10000u

static int g_iPass = 0;
static int g_iFail = 0;

#define TEST_CASE(name) printf("-- %s\n", (name))
#define TEST_CHECK(expr)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (expr)                                                                                      \
    {                                                                                              \
      g_iPass++;                                                                                   \
    }                                                                                              \
    else                                                                                           \
    {                                                                                              \
      g_iFail++;                                                                                   \
      printf("   FAIL %d  %s\n", __LINE__, #expr);                                                 \
    }                                                                                              \
  } while (0)

/* ============================ 子进程辅助（dm_spawn + 10s 看门狗） ============================ */

typedef struct test_child_ctx
{
  dm_loop_st stLoop;
  dm_process_st stProc;
  dm_timer_st stWatchdog;
  int iExited;
  int iTimedOut;
  int64 i64ExitCode;
  int iProcOpen;
  int iTimerOpen;
} test_child_ctx_st;

static void test__child_on_exit(dm_in dm_process_st *pstProc, dm_in int64 i64ExitStatus,
                                dm_in int iTermSig)
{
  test_child_ctx_st *pstCtx = (test_child_ctx_st *)pstProc->data;
  (void)iTermSig;
  if (NULL != pstCtx)
  {
    pstCtx->iExited = 1;
    pstCtx->i64ExitCode = i64ExitStatus;
    if (0 != pstCtx->iTimerOpen)
    {
      (void)dm_timer_stop(&pstCtx->stWatchdog);
      dm_close((dm_handle_st *)&pstCtx->stWatchdog, NULL);
      pstCtx->iTimerOpen = 0;
    }
    if (0 != pstCtx->iProcOpen)
    {
      dm_close((dm_handle_st *)&pstCtx->stProc, NULL);
      pstCtx->iProcOpen = 0;
    }
  }
  return;
}

static void test__child_on_watchdog(dm_in dm_timer_st *pstTimer)
{
  test_child_ctx_st *pstCtx = (test_child_ctx_st *)pstTimer->data;
  if (NULL != pstCtx)
  {
    pstCtx->iTimedOut = 1;
    if (0 != pstCtx->iProcOpen)
    {
      (void)dm_process_kill(&pstCtx->stProc, 9);
    }
  }
  return;
}

static int test__child_spawn(dm_out test_child_ctx_st *pstCtx, dm_in char **ppcArgs)
{
  dm_process_options_st stOpt;
  int iRc = 0;

  memset(pstCtx, 0, sizeof(*pstCtx));
  if (0 != dm_loop_init(&pstCtx->stLoop))
  {
    return -1;
  }
  if (0 != dm_timer_init(&pstCtx->stLoop, &pstCtx->stWatchdog))
  {
    (void)dm_loop_close(&pstCtx->stLoop);
    return -1;
  }
  pstCtx->stWatchdog.data = pstCtx;
  pstCtx->iTimerOpen = 1;
  (void)dm_timer_start(&pstCtx->stWatchdog, test__child_on_watchdog, TEST_V34_WATCHDOG_MS, 0u);

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.file = FLOCK_HELPER_BIN;
  stOpt.args = ppcArgs;
  stOpt.exit_cb = test__child_on_exit;
  pstCtx->stProc.data = pstCtx;

  iRc = dm_spawn(&pstCtx->stLoop, &pstCtx->stProc, &stOpt);
  if (0 != iRc)
  {
    (void)dm_timer_stop(&pstCtx->stWatchdog);
    dm_close((dm_handle_st *)&pstCtx->stWatchdog, NULL);
    (void)dm_run(&pstCtx->stLoop, DM_RUN_DEFAULT);
    (void)dm_loop_close(&pstCtx->stLoop);
    return -1;
  }
  pstCtx->iProcOpen = 1;
  return 0;
}

static int test__child_wait_ready(dm_io test_child_ctx_st *pstCtx, dm_in const char *pcReadyFile)
{
  uint64 u64Start = dm_hrtime();
  uint64 u64Limit = (uint64)TEST_V34_WATCHDOG_MS * 1000000ull;

  while ((0 == pstCtx->iExited) && ((dm_hrtime() - u64Start) < u64Limit))
  {
    dm_fs_st stReq;
    int iStatRc = 0;

    (void)dm_run(&pstCtx->stLoop, DM_RUN_NOWAIT);
    memset(&stReq, 0, sizeof(stReq));
    iStatRc = dm_fs_stat(NULL, &stReq, pcReadyFile, NULL);
    dm_fs_req_cleanup(&stReq);
    if (0 == iStatRc)
    {
      return 0;
    }
    dm_sleep(5u);
  }
  return -1;
}

static int64 test__child_join(dm_io test_child_ctx_st *pstCtx)
{
  (void)dm_run(&pstCtx->stLoop, DM_RUN_DEFAULT);
  (void)dm_loop_close(&pstCtx->stLoop);
  TEST_CHECK(0 == pstCtx->iTimedOut);
  return pstCtx->i64ExitCode;
}

static int64 test__run_trylock_child(dm_in const char *pcLockPath)
{
  test_child_ctx_st stChild;
  char *apcArgs[4];

  apcArgs[0] = (char *)FLOCK_HELPER_BIN;
  apcArgs[1] = (char *)"trylock";
  apcArgs[2] = (char *)pcLockPath;
  apcArgs[3] = NULL;
  if (0 != test__child_spawn(&stChild, apcArgs))
  {
    return -1;
  }
  return test__child_join(&stChild);
}

/* ============================ 1. dm/flock 测试 (TC-FLK-01..10) ============================ */

static void test_flock_basic_and_args(dm_in const char *pcDir)
{
  char acLock[384];
  char acBadPath[384];
  dm_flock_t *pLock = NULL;
  dm_fs_st stReq;
  int iRc = 0;

  /* TC-FLK-01: 创建 0600 锁文件、加解锁后文件仍存在（不 unlink） */
  TEST_CASE("TC-FLK-01/02/10: flock open/0600/no-unlink, arg checks & idempotent unlock");
  (void)snprintf(acLock, sizeof(acLock), "%s/flk01.lock", pcDir);
  TEST_CHECK(DM_OK == dm_flock_open(acLock, &pLock));
  TEST_CHECK(NULL != pLock);
  TEST_CHECK(DM_OK == dm_flock_try_lock(pLock, DM_FLOCK_EXCLUSIVE));
  TEST_CHECK(DM_OK == dm_flock_unlock(pLock));
  TEST_CHECK(DM_OK == dm_flock_unlock(pLock)); /* TC-FLK-10 幂等 unlock */
  dm_flock_close(pLock);

  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_stat(NULL, &stReq, acLock, NULL);
  TEST_CHECK(0 == iRc);
#if !defined(_WIN32)
  TEST_CHECK(0600u == (stReq.statbuf.st_mode & 0777u));
#endif
  dm_fs_req_cleanup(&stReq);

  /* TC-FLK-02: 参数防御 */
  TEST_CHECK(DM_INVALID == dm_flock_open(NULL, &pLock));
  TEST_CHECK(DM_INVALID == dm_flock_open("", &pLock));
  TEST_CHECK(DM_INVALID == dm_flock_open(acLock, NULL));
  TEST_CHECK(DM_INVALID == dm_flock_try_lock(NULL, DM_FLOCK_EXCLUSIVE));
  TEST_CHECK(DM_INVALID == dm_flock_lock(NULL, DM_FLOCK_EXCLUSIVE, 10u));
  TEST_CHECK(DM_INVALID == dm_flock_unlock(NULL));
  dm_flock_close(NULL);

  /* TC-FLK-10: 未锁时 unlock 幂等 + 父目录不存在 */
  TEST_CHECK(DM_OK == dm_flock_open(acLock, &pLock));
  TEST_CHECK(DM_OK == dm_flock_unlock(pLock));
  dm_flock_close(pLock);

  (void)snprintf(acBadPath, sizeof(acBadPath), "%s/no_such_parent/x.lock", pcDir);
  pLock = (dm_flock_t *)0x1;
  iRc = dm_flock_open(acBadPath, &pLock);
  TEST_CHECK(((DM_NOT_FOUND == iRc) || (DM_IO == iRc)) && (NULL == pLock));
  return;
}

static void test_flock_multiprocess(dm_in const char *pcDir)
{
  char acLock[384];
  char acReady[384];
  char *apcArgs[7];
  test_child_ctx_st stChild;
  dm_flock_t *pLock = NULL;
  uint64 u64T0 = 0u;
  uint64 u64Ms = 0u;

  /* TC-FLK-03: 真多进程排他互斥 */
  TEST_CASE("TC-FLK-03/04: real multi-process exclusive & shared lock contention");
  (void)snprintf(acLock, sizeof(acLock), "%s/flk03.lock", pcDir);
  (void)snprintf(acReady, sizeof(acReady), "%s/flk03.ready", pcDir);
  apcArgs[0] = (char *)FLOCK_HELPER_BIN;
  apcArgs[1] = (char *)"hold";
  apcArgs[2] = acLock;
  apcArgs[3] = (char *)"exclusive";
  apcArgs[4] = (char *)"400";
  apcArgs[5] = acReady;
  apcArgs[6] = NULL;
  TEST_CHECK(0 == test__child_spawn(&stChild, apcArgs));
  TEST_CHECK(0 == test__child_wait_ready(&stChild, acReady));
  TEST_CHECK(DM_OK == dm_flock_open(acLock, &pLock));
  TEST_CHECK(DM_BUSY == dm_flock_try_lock(pLock, DM_FLOCK_EXCLUSIVE));
  TEST_CHECK(DM_BUSY == dm_flock_try_lock(pLock, DM_FLOCK_SHARED));
  TEST_CHECK(DM_BUSY == dm_flock_lock(pLock, DM_FLOCK_EXCLUSIVE, 0u));
  dm_flock_close(pLock);
  TEST_CHECK(0 == test__child_join(&stChild));

  /* TC-FLK-04: 真多进程共享读并发 */
  (void)snprintf(acLock, sizeof(acLock), "%s/flk04.lock", pcDir);
  (void)snprintf(acReady, sizeof(acReady), "%s/flk04.ready", pcDir);
  apcArgs[2] = acLock;
  apcArgs[3] = (char *)"shared";
  apcArgs[4] = (char *)"400";
  apcArgs[5] = acReady;
  TEST_CHECK(0 == test__child_spawn(&stChild, apcArgs));
  TEST_CHECK(0 == test__child_wait_ready(&stChild, acReady));
  TEST_CHECK(DM_OK == dm_flock_open(acLock, &pLock));
  TEST_CHECK(DM_OK == dm_flock_try_lock(pLock, DM_FLOCK_SHARED));
  TEST_CHECK(DM_OK == dm_flock_unlock(pLock));
  TEST_CHECK(DM_BUSY == dm_flock_try_lock(pLock, DM_FLOCK_EXCLUSIVE));
  dm_flock_close(pLock);
  TEST_CHECK(0 == test__child_join(&stChild));

  /* TC-FLK-05: 超时失败（子进程持锁 1200ms，放宽上界至 900ms 消除 CI 抖动） */
  TEST_CASE("TC-FLK-05/06/07: flock timeout, wait-success & crash auto-release");
  (void)snprintf(acLock, sizeof(acLock), "%s/flk05.lock", pcDir);
  (void)snprintf(acReady, sizeof(acReady), "%s/flk05.ready", pcDir);
  apcArgs[2] = acLock;
  apcArgs[3] = (char *)"exclusive";
  apcArgs[4] = (char *)"1200";
  apcArgs[5] = acReady;
  TEST_CHECK(0 == test__child_spawn(&stChild, apcArgs));
  TEST_CHECK(0 == test__child_wait_ready(&stChild, acReady));
  TEST_CHECK(DM_OK == dm_flock_open(acLock, &pLock));
  u64T0 = dm_hrtime();
  TEST_CHECK(DM_TIMEOUT == dm_flock_lock(pLock, DM_FLOCK_EXCLUSIVE, 120u));
  u64Ms = (dm_hrtime() - u64T0) / 1000000ull;
  TEST_CHECK((u64Ms >= 95u) && (u64Ms <= 900u));
  dm_flock_close(pLock);
  TEST_CHECK(0 == test__child_join(&stChild));

  /* TC-FLK-06: 等待成功 */
  (void)snprintf(acLock, sizeof(acLock), "%s/flk06.lock", pcDir);
  (void)snprintf(acReady, sizeof(acReady), "%s/flk06.ready", pcDir);
  apcArgs[2] = acLock;
  apcArgs[3] = (char *)"exclusive";
  apcArgs[4] = (char *)"150";
  apcArgs[5] = acReady;
  TEST_CHECK(0 == test__child_spawn(&stChild, apcArgs));
  TEST_CHECK(0 == test__child_wait_ready(&stChild, acReady));
  TEST_CHECK(DM_OK == dm_flock_open(acLock, &pLock));
  u64T0 = dm_hrtime();
  TEST_CHECK(DM_OK == dm_flock_lock(pLock, DM_FLOCK_EXCLUSIVE, 2000u));
  u64Ms = (dm_hrtime() - u64T0) / 1000000ull;
  TEST_CHECK(u64Ms < 1500u);
  dm_flock_close(pLock);
  TEST_CHECK(0 == test__child_join(&stChild));

  /* TC-FLK-07: 进程异常退出 OS 自动释放锁 */
  (void)snprintf(acLock, sizeof(acLock), "%s/flk07.lock", pcDir);
  (void)snprintf(acReady, sizeof(acReady), "%s/flk07.ready", pcDir);
  apcArgs[1] = (char *)"crash";
  apcArgs[2] = acLock;
  apcArgs[3] = (char *)"120";
  apcArgs[4] = acReady;
  apcArgs[5] = NULL;
  TEST_CHECK(0 == test__child_spawn(&stChild, apcArgs));
  TEST_CHECK(0 == test__child_wait_ready(&stChild, acReady));
  TEST_CHECK(DM_OK == dm_flock_open(acLock, &pLock));
  TEST_CHECK(DM_OK == dm_flock_lock(pLock, DM_FLOCK_EXCLUSIVE, 2000u));
  dm_flock_close(pLock);
  TEST_CHECK(9 == test__child_join(&stChild));
  return;
}

static void test_flock_cloexec_and_info(dm_in const char *pcDir)
{
  char acLock[384];
  char acReady[384];
  char *apcArgs[5];
  test_child_ctx_st stSleeper;
  dm_flock_t *pLock = NULL;
  char *pcBuf = NULL;
  size_t uLen = 0u;

  /* TC-FLK-08: 防 FD 继承死锁 (O_CLOEXEC / bInheritHandle=FALSE) */
  TEST_CASE("TC-FLK-08/09: O_CLOEXEC non-inheritance & dm_flock_write_info");
  (void)snprintf(acLock, sizeof(acLock), "%s/flk08.lock", pcDir);
  (void)snprintf(acReady, sizeof(acReady), "%s/flk08.ready", pcDir);
  TEST_CHECK(DM_OK == dm_flock_open(acLock, &pLock));
  TEST_CHECK(DM_OK == dm_flock_try_lock(pLock, DM_FLOCK_EXCLUSIVE));

  apcArgs[0] = (char *)FLOCK_HELPER_BIN;
  apcArgs[1] = (char *)"sleep";
  apcArgs[2] = (char *)"700";
  apcArgs[3] = acReady;
  apcArgs[4] = NULL;
  TEST_CHECK(0 == test__child_spawn(&stSleeper, apcArgs));
  TEST_CHECK(0 == test__child_wait_ready(&stSleeper, acReady));

  /* 父进程立即释放锁，此时 stSleeper 仍在睡眠；第三方子进程必须立刻抢到锁 */
  dm_flock_close(pLock);
  TEST_CHECK(0 == test__run_trylock_child(acLock));
  TEST_CHECK(0 == test__child_join(&stSleeper));

  /* TC-FLK-09: write_info 权限与诊断内容验证 */
  (void)snprintf(acLock, sizeof(acLock), "%s/flk09.lock", pcDir);
  TEST_CHECK(DM_OK == dm_flock_open(acLock, &pLock));
  TEST_CHECK(DM_INVALID == dm_flock_write_info(pLock, "pid 1\n"));
  TEST_CHECK(DM_OK == dm_flock_try_lock(pLock, DM_FLOCK_SHARED));
  TEST_CHECK(DM_INVALID == dm_flock_write_info(pLock, "pid 2\n"));
  TEST_CHECK(DM_OK == dm_flock_unlock(pLock));
  TEST_CHECK(DM_OK == dm_flock_try_lock(pLock, DM_FLOCK_EXCLUSIVE));
  TEST_CHECK(DM_OK == dm_flock_write_info(pLock, "pid 42\n"));
  /* 写完信息后排他锁必须仍然有效 */
  TEST_CHECK(2 == test__run_trylock_child(acLock));
  dm_flock_close(pLock);

  TEST_CHECK(DM_OK == dm_fs_read_file(acLock, 0u, &pcBuf, &uLen));
  TEST_CHECK((7u == uLen) && (NULL != pcBuf) && (0 == strcmp(pcBuf, "pid 42\n")));
  dm_free(pcBuf);
  return;
}

static uint64 test__mem_total_allocs(void)
{
  uint64 u64Sum = 0u;
  size_t uTag = 0u;
  size_t uCount = dm_mem_tag_count();

  for (uTag = 0u; uTag < uCount; uTag++)
  {
    dm_mem_tag_stat_st stStat;
    dm_mem_tag_stat((int)uTag, &stStat);
    u64Sum += stStat.u64TotalAllocs;
  }
  return u64Sum;
}

static uint64 test__mem_live_blocks(void)
{
  uint64 u64Sum = 0u;
  size_t uTag = 0u;
  size_t uCount = dm_mem_tag_count();

  for (uTag = 0u; uTag < uCount; uTag++)
  {
    dm_mem_tag_stat_st stStat;
    dm_mem_tag_stat((int)uTag, &stStat);
    u64Sum += stStat.u64LiveBlocks;
  }
  return u64Sum;
}

static uint64 test__mem_live_bytes(void)
{
  uint64 u64Sum = 0u;
  size_t uTag = 0u;
  size_t uCount = dm_mem_tag_count();

  for (uTag = 0u; uTag < uCount; uTag++)
  {
    dm_mem_tag_stat_st stStat;
    dm_mem_tag_stat((int)uTag, &stStat);
    u64Sum += stStat.u64LiveBytes;
  }
  return u64Sum;
}

/* ============================ 2. dm/sha256 测试 (TC-SHA-01..08) ============================ */

static void test_sha256_all(dm_in const char *pcDir)
{
  uint8 au8Dig1[DM_SHA256_DIGEST_SIZE];
  uint8 au8Dig2[DM_SHA256_DIGEST_SIZE];
  char acHex[DM_SHA256_HEX_SIZE];
  char acPath[384];
  dm_sha256_ctx_t stCtx;
  uint32 uIdx = 0u;
  int iZeroOk = 1;

  /* TC-SHA-01: NIST 向量 1（空串 + NULL/0） */
  TEST_CASE("TC-SHA-01..03: NIST FIPS 180-4 vectors (empty, abc, 448-bit, 1M 'a')");
  TEST_CHECK(DM_OK == dm_sha256_buf("", 0u, au8Dig1));
  TEST_CHECK(DM_OK == dm_sha256_to_hex(au8Dig1, acHex, sizeof(acHex)));
  TEST_CHECK(0 ==
             strcmp(acHex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
  TEST_CHECK(DM_OK == dm_sha256_buf(NULL, 0u, au8Dig2));
  TEST_CHECK(0 == memcmp(au8Dig1, au8Dig2, sizeof(au8Dig1)));

  /* TC-SHA-02: NIST 向量 2 ("abc") & 向量 3 (56 字节跨块边界) */
  TEST_CHECK(DM_OK == dm_sha256_buf("abc", 3u, au8Dig1));
  TEST_CHECK(DM_OK == dm_sha256_to_hex(au8Dig1, acHex, sizeof(acHex)));
  TEST_CHECK(0 ==
             strcmp(acHex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
  {
    const char *pcVec3 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    TEST_CHECK(DM_OK == dm_sha256_buf(pcVec3, strlen(pcVec3), au8Dig1));
    TEST_CHECK(DM_OK == dm_sha256_to_hex(au8Dig1, acHex, sizeof(acHex)));
    TEST_CHECK(0 ==
               strcmp(acHex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
  }

  /* TC-SHA-03: NIST 向量 4（1,000,000 个 'a'，不规则分片流式 update） */
  {
    static const size_t s_auSteps[] = {1u, 7u, 63u, 64u, 65u, 4096u};
    uint8 au8A[4096];
    size_t uRem = 1000000u;
    size_t uStepIdx = 0u;

    memset(au8A, 'a', sizeof(au8A));
    dm_sha256_init(&stCtx);
    while (uRem > 0u)
    {
      size_t uTake = s_auSteps[uStepIdx % (sizeof(s_auSteps) / sizeof(s_auSteps[0]))];
      if (uTake > uRem)
      {
        uTake = uRem;
      }
      TEST_CHECK(DM_OK == dm_sha256_update(&stCtx, au8A, uTake));
      uRem -= uTake;
      uStepIdx++;
    }
    TEST_CHECK(DM_OK == dm_sha256_final(&stCtx, au8Dig1));
    TEST_CHECK(DM_OK == dm_sha256_to_hex(au8Dig1, acHex, sizeof(acHex)));
    TEST_CHECK(0 ==
               strcmp(acHex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
  }

  /* TC-SHA-04: 256 KB UTF-8 中文名文件流式摘要 + 堆分配与零泄漏验证 */
  TEST_CASE("TC-SHA-04..08: 256KB UTF-8 file streaming (0 leak / O(1) alloc), zeroize & hex");
  {
    const size_t uBig = 262144u;
    uint8 *pu8Big = (uint8 *)dm_malloc(uBig);
    uint64 u64AllocsBefore = 0u;
    uint64 u64AllocsAfter = 0u;
    uint64 u64BlocksBefore = 0u;
    uint64 u64BlocksAfter = 0u;
    uint64 u64BytesBefore = 0u;
    uint64 u64BytesAfter = 0u;

    TEST_CHECK(NULL != pu8Big);
    for (uIdx = 0u; uIdx < (uint32)uBig; uIdx++)
    {
      pu8Big[uIdx] = (uint8)((uIdx * 131u + 17u) & 0xFFu);
    }
    (void)snprintf(acPath, sizeof(acPath),
                   "%s/\xe6\xb5\x8b\xe8\xaf\x95_\xe6\x8c\x87\xe7\xba\xb9.bin", pcDir);
    TEST_CHECK(DM_OK == dm_fs_write_atomic(acPath, pu8Big, uBig, 0600));

    /* 全平台（含 Windows）强校验：纯内存计算 dm_sha256_buf 严格 0 堆分配 */
    u64AllocsBefore = test__mem_total_allocs();
    TEST_CHECK(DM_OK == dm_sha256_buf(pu8Big, uBig, au8Dig1));
    u64AllocsAfter = test__mem_total_allocs();
    TEST_CHECK(u64AllocsBefore == u64AllocsAfter);

    /* 流式文件摘要：256KB = 32 次 8KB 栈缓冲读取 */
    u64AllocsBefore = test__mem_total_allocs();
    u64BlocksBefore = test__mem_live_blocks();
    u64BytesBefore = test__mem_live_bytes();
    TEST_CHECK(DM_OK == dm_sha256_file(acPath, au8Dig2));
    u64AllocsAfter = test__mem_total_allocs();
    u64BlocksAfter = test__mem_live_blocks();
    u64BytesAfter = test__mem_live_bytes();

    /* 全平台强校验：严格 0 泄漏（存活块数与存活字节数归零增量） */
    TEST_CHECK(u64BlocksBefore == u64BlocksAfter);
    TEST_CHECK(u64BytesBefore == u64BytesAfter);
#if !defined(_WIN32)
    /* POSIX 强校验：dm_sha256_file 自身及 libuv 路径调用严格 0 堆分配 */
    TEST_CHECK(u64AllocsBefore == u64AllocsAfter);
#else
    /*
     * Windows 下 libuv uv_fs_open 需将 UTF-8 路径转为 UTF-16 WCHAR* 调 CreateFileW，
     * 期间通过 uv__malloc（已接入 DM SLUB）做 O(1) 临时路径分配并立即释放，与 256KB
     * 文件体（32 次 8KB 分片读循环）无关；此处验证分配次数 <= 4 且与文件体大小无关。
     */
    {
      uint64 u64BigDelta = u64AllocsAfter - u64AllocsBefore;
      uint64 u64SmallBefore = 0u;
      uint64 u64SmallAfter = 0u;
      uint8 au8SmallDig[DM_SHA256_DIGEST_SIZE];

      TEST_CHECK((u64AllocsAfter >= u64AllocsBefore) && (u64BigDelta <= 4u));
      TEST_CHECK(DM_OK == dm_fs_write_atomic(acPath, pu8Big, 16u, 0600));
      u64SmallBefore = test__mem_total_allocs();
      TEST_CHECK(DM_OK == dm_sha256_file(acPath, au8SmallDig));
      u64SmallAfter = test__mem_total_allocs();
      TEST_CHECK((u64SmallAfter >= u64SmallBefore) &&
                 ((u64SmallAfter - u64SmallBefore) == u64BigDelta));
    }
#endif
    TEST_CHECK(0 == memcmp(au8Dig1, au8Dig2, sizeof(au8Dig1)));
    dm_free(pu8Big);
  }

  /* TC-SHA-05: volatile 状态擦零验证 */
  dm_sha256_init(&stCtx);
  TEST_CHECK(DM_OK == dm_sha256_update(&stCtx, "TOP_SECRET_PASSWORD_1234567890", 30u));
  TEST_CHECK(DM_OK == dm_sha256_final(&stCtx, au8Dig1));
  for (uIdx = 0u; uIdx < (uint32)sizeof(stCtx); uIdx++)
  {
    if (0u != ((const volatile uint8 *)&stCtx)[uIdx])
    {
      iZeroOk = 0;
    }
  }
  TEST_CHECK(1 == iZeroOk);

  /* TC-SHA-06: 参数边界与溢出保护 */
  TEST_CHECK(DM_INVALID == dm_sha256_buf(NULL, 5u, au8Dig1));
  TEST_CHECK(DM_OVERFLOW == dm_sha256_to_hex(au8Dig1, acHex, 64u));
  (void)snprintf(acPath, sizeof(acPath), "%s/nonexistent_sha.bin", pcDir);
  TEST_CHECK(DM_NOT_FOUND == dm_sha256_file(acPath, au8Dig1));

  /* TC-SHA-08: 小写十六进制格式检查 */
  for (uIdx = 0u; uIdx < DM_SHA256_DIGEST_SIZE; uIdx++)
  {
    au8Dig1[uIdx] = (uint8)(uIdx * 8u + 7u);
  }
  TEST_CHECK(DM_OK == dm_sha256_to_hex(au8Dig1, acHex, sizeof(acHex)));
  TEST_CHECK(64u == strlen(acHex));
  TEST_CHECK('\0' == acHex[64]);
  for (uIdx = 0u; uIdx < 64u; uIdx++)
  {
    char cCh = acHex[uIdx];
    TEST_CHECK(((cCh >= '0') && (cCh <= '9')) || ((cCh >= 'a') && (cCh <= 'f')));
  }
  return;
}

/* ============================ 3. dm/fs_util 测试 (TC-FSU-01..12) ============================ */

typedef struct test_atomic_race
{
  const char *pcPath;
  dm_mutex_t stLock;
  int iStop;
  int iWriteFail;
} test_atomic_race_st;

static void test__atomic_writer_thread(dm_io void *pvArg)
{
  test_atomic_race_st *pstR = (test_atomic_race_st *)pvArg;
  uint8 *pu8A = (uint8 *)dm_malloc(65536u);
  uint8 *pu8B = (uint8 *)dm_malloc(65536u);
  uint32 uFlip = 0u;

  if ((NULL == pu8A) || (NULL == pu8B))
  {
    dm_mutex_lock(&pstR->stLock);
    pstR->iWriteFail = 1;
    dm_mutex_unlock(&pstR->stLock);
    dm_free(pu8A);
    dm_free(pu8B);
    return;
  }
  memset(pu8A, 'A', 65536u);
  memset(pu8B, 'B', 65536u);

  for (;;)
  {
    const uint8 *pu8Src = (0u == (uFlip & 1u)) ? pu8A : pu8B;
    int iStop = 0;

    dm_mutex_lock(&pstR->stLock);
    iStop = pstR->iStop;
    dm_mutex_unlock(&pstR->stLock);
    if (0 != iStop)
    {
      break;
    }
    if (DM_OK != dm_fs_write_atomic(pstR->pcPath, pu8Src, 65536u, 0600))
    {
      dm_mutex_lock(&pstR->stLock);
      pstR->iWriteFail++;
      dm_mutex_unlock(&pstR->stLock);
      break;
    }
    uFlip++;
  }
  dm_free(pu8A);
  dm_free(pu8B);
  return;
}

static int test__count_tmp_leftovers(dm_in const char *pcDir)
{
  dm_fs_st stReq;
  dm_dirent_st stEnt;
  int iLeftovers = 0;

  memset(&stReq, 0, sizeof(stReq));
  if (dm_fs_scandir(NULL, &stReq, pcDir, 0, NULL) >= 0)
  {
    while (DM_EOF != dm_fs_scandir_next(&stReq, &stEnt))
    {
      if (NULL != strstr(stEnt.name, ".dm-tmp"))
      {
        iLeftovers++;
      }
    }
  }
  dm_fs_req_cleanup(&stReq);
  return iLeftovers;
}

static void test_fs_util_dir_and_rm(dm_in const char *pcDir)
{
  char acPath[384];
  char acSub[384];
  char acOut[384];
  char acOutFile[384];
  char acLink[384];
  dm_fs_st stReq;
  char *pcBuf = NULL;
  size_t uLen = 0u;

  /* TC-FSU-01 & 02: mkdir_p 递归/幂等/撞普通文件 */
  TEST_CASE("TC-FSU-01..05: mkdir_p, rm_rf, dangerous path block & symlink non-traversal");
  (void)snprintf(acPath, sizeof(acPath),
                 "%s/a/b/c/\xe4\xb8\xad\xe6\x96\x87\xe7\x9b\xae\xe5\xbd\x95", pcDir);
  TEST_CHECK(DM_OK == dm_fs_mkdir_p(acPath, 0755));
  TEST_CHECK(DM_OK == dm_fs_mkdir_p(acPath, 0755));

  (void)snprintf(acPath, sizeof(acPath), "%s/plain_file", pcDir);
  TEST_CHECK(DM_OK == dm_fs_write_atomic(acPath, "hi", 2u, 0644));
  TEST_CHECK(DM_EXISTS == dm_fs_mkdir_p(acPath, 0755));
  (void)snprintf(acSub, sizeof(acSub), "%s/plain_file/sub", pcDir);
  TEST_CHECK(DM_OK != dm_fs_mkdir_p(acSub, 0755));

  /* TC-FSU-03: rm_rf 嵌套树与幂等 */
  (void)snprintf(acSub, sizeof(acSub), "%s/tree/l1/l2", pcDir);
  TEST_CHECK(DM_OK == dm_fs_mkdir_p(acSub, 0755));
  (void)snprintf(acPath, sizeof(acPath), "%s/tree/l1/l2/data.txt", pcDir);
  TEST_CHECK(DM_OK == dm_fs_write_atomic(acPath, "abc", 3u, 0644));
  (void)snprintf(acPath, sizeof(acPath), "%s/tree", pcDir);
  TEST_CHECK(DM_OK == dm_fs_rm_rf(acPath));
  TEST_CHECK(DM_OK == dm_fs_rm_rf(acPath));

  /* TC-FSU-04: 危险路径硬拦截（含末段 "." / ".." / UNC 根） */
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf(NULL));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf(""));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("/"));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("\\"));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("."));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf(".."));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("/."));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("/.."));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("./."));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("./.."));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("a/.."));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("C:\\"));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("C:/"));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("C:/."));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("C:\\.."));
  TEST_CHECK(DM_INVALID == dm_fs_rm_rf("\\\\server\\share"));

  /* TC-FSU-05: 符号链接防逃逸（含直接对带尾斜杠符号链接调用 rm_rf） */
  (void)snprintf(acOut, sizeof(acOut), "%s/outside", pcDir);
  (void)snprintf(acOutFile, sizeof(acOutFile), "%s/outside/keep.txt", pcDir);
  (void)snprintf(acSub, sizeof(acSub), "%s/del_dir", pcDir);
  (void)snprintf(acLink, sizeof(acLink), "%s/del_dir/escape_link", pcDir);
  TEST_CHECK(DM_OK == dm_fs_mkdir_p(acOut, 0755));
  TEST_CHECK(DM_OK == dm_fs_write_atomic(acOutFile, "safe_out", 8u, 0644));
  TEST_CHECK(DM_OK == dm_fs_mkdir_p(acSub, 0755));

  memset(&stReq, 0, sizeof(stReq));
  if (0 == dm_fs_symlink(NULL, &stReq, acOut, acLink, DM_FS_SYMLINK_DIR, NULL))
  {
    char acLinkSlash[400];
    dm_fs_req_cleanup(&stReq);

    /* 带尾斜杠调用 dm_fs_rm_rf(".../escape_link/")：仅删链接本身，绝不穿透进 outside/ */
    (void)snprintf(acLinkSlash, sizeof(acLinkSlash), "%s/", acLink);
    TEST_CHECK(DM_OK == dm_fs_rm_rf(acLinkSlash));
    memset(&stReq, 0, sizeof(stReq));
    TEST_CHECK(DM_ENOENT == dm_fs_lstat(NULL, &stReq, acLink, NULL));
    dm_fs_req_cleanup(&stReq);
    TEST_CHECK(DM_OK == dm_fs_read_file(acOutFile, 0u, &pcBuf, &uLen));
    TEST_CHECK((8u == uLen) && (NULL != pcBuf) && (0 == strcmp(pcBuf, "safe_out")));
    dm_free(pcBuf);

    /* 再建链接并测嵌套目录 rm_rf */
    memset(&stReq, 0, sizeof(stReq));
    TEST_CHECK(0 == dm_fs_symlink(NULL, &stReq, acOut, acLink, DM_FS_SYMLINK_DIR, NULL));
    dm_fs_req_cleanup(&stReq);
    TEST_CHECK(DM_OK == dm_fs_rm_rf(acSub));
    TEST_CHECK(DM_OK == dm_fs_read_file(acOutFile, 0u, &pcBuf, &uLen));
    TEST_CHECK((8u == uLen) && (NULL != pcBuf) && (0 == strcmp(pcBuf, "safe_out")));
    dm_free(pcBuf);
  }
  else
  {
    dm_fs_req_cleanup(&stReq);
    printf("   (skip symlink test on platform without symlink privilege)\n");
  }
  return;
}

static void test_fs_util_rw_and_append(dm_in const char *pcDir)
{
  char acPath[384];
  char acBadPath[384];
  char acLong[4096];
  char *pcBuf = NULL;
  size_t uLen = 0u;
#if !defined(_WIN32)
  dm_fs_st stReq;
#endif

  /* TC-FSU-06: read_file 空文件、正常读与上限拦截 */
  TEST_CASE("TC-FSU-06..12: read_file, write_atomic (+race), append_line & overflow");
  (void)snprintf(acPath, sizeof(acPath), "%s/empty.txt", pcDir);
  TEST_CHECK(DM_OK == dm_fs_write_atomic(acPath, "", 0u, 0644));
  TEST_CHECK(DM_OK == dm_fs_read_file(acPath, 0u, &pcBuf, &uLen));
  TEST_CHECK((0u == uLen) && (NULL != pcBuf) && ('\0' == pcBuf[0]));
  dm_free(pcBuf);

  {
    uint8 au8FourK[4096];
    memset(au8FourK, 'Z', sizeof(au8FourK));
    (void)snprintf(acPath, sizeof(acPath), "%s/fourk.bin", pcDir);
    TEST_CHECK(DM_OK == dm_fs_write_atomic(acPath, au8FourK, sizeof(au8FourK), 0644));
    pcBuf = (char *)0x1;
    TEST_CHECK(DM_RANGE == dm_fs_read_file(acPath, 1024u, &pcBuf, &uLen));
    TEST_CHECK((NULL == pcBuf) && (0u == uLen));
  }

  /* TC-FSU-07: write_atomic 新建(0600) + 覆盖替换 + 0 .dm-tmp 残留 */
  (void)snprintf(acPath, sizeof(acPath), "%s/atomic.dat", pcDir);
  TEST_CHECK(DM_OK == dm_fs_write_atomic(acPath, "v1", 2u, 0600));
  TEST_CHECK(DM_OK == dm_fs_write_atomic(acPath, "v2-longer-content", 17u, 0600));
  TEST_CHECK(DM_OK == dm_fs_read_file(acPath, 0u, &pcBuf, &uLen));
  TEST_CHECK((17u == uLen) && (NULL != pcBuf) && (0 == strcmp(pcBuf, "v2-longer-content")));
  dm_free(pcBuf);
#if !defined(_WIN32)
  memset(&stReq, 0, sizeof(stReq));
  TEST_CHECK(0 == dm_fs_stat(NULL, &stReq, acPath, NULL));
  TEST_CHECK(0600u == (stReq.statbuf.st_mode & 0777u));
  dm_fs_req_cleanup(&stReq);
#endif

  /* TC-FSU-08: 失败保护原件 + 真实 rename 失败后 .dm-tmp 彻底清理 */
  TEST_CHECK(DM_OK == dm_fs_write_atomic(acPath, "safe", 4u, 0600));
  (void)snprintf(acBadPath, sizeof(acBadPath), "%s/no_parent_dir/atomic.dat", pcDir);
  TEST_CHECK(DM_OK != dm_fs_write_atomic(acBadPath, "evil", 4u, 0600));
  TEST_CHECK(DM_OK == dm_fs_read_file(acPath, 0u, &pcBuf, &uLen));
  TEST_CHECK((4u == uLen) && (NULL != pcBuf) && (0 == strcmp(pcBuf, "safe")));
  dm_free(pcBuf);

  /* 覆盖已有目录路径：真实经历创建 .dm-tmp -> 写入 -> fsync -> rename 失败 -> 清理 .dm-tmp */
  {
    char acTargetDir[384];
    (void)snprintf(acTargetDir, sizeof(acTargetDir), "%s/existing_dir_target", pcDir);
    TEST_CHECK(DM_OK == dm_fs_mkdir_p(acTargetDir, 0755));
    TEST_CHECK(DM_OK != dm_fs_write_atomic(acTargetDir, "cannot_replace_dir", 18u, 0600));
    TEST_CHECK(0 == test__count_tmp_leftovers(pcDir));
  }
#if !defined(_WIN32)
  /* 只读目录（0500）内覆写失败，原件保持 "safe" 且 0 临时文件残留（root 账户跳过权限拦截断言） */
  if (0 != geteuid())
  {
    char acRoDir[384];
    char acRoFile[400];
    (void)snprintf(acRoDir, sizeof(acRoDir), "%s/ro_dir", pcDir);
    (void)snprintf(acRoFile, sizeof(acRoFile), "%s/keep.dat", acRoDir);
    TEST_CHECK(DM_OK == dm_fs_mkdir_p(acRoDir, 0700));
    TEST_CHECK(DM_OK == dm_fs_write_atomic(acRoFile, "safe", 4u, 0600));
    memset(&stReq, 0, sizeof(stReq));
    TEST_CHECK(0 == dm_fs_chmod(NULL, &stReq, acRoDir, 0500, NULL));
    dm_fs_req_cleanup(&stReq);
    TEST_CHECK(DM_OK != dm_fs_write_atomic(acRoFile, "evil", 4u, 0600));
    memset(&stReq, 0, sizeof(stReq));
    TEST_CHECK(0 == dm_fs_chmod(NULL, &stReq, acRoDir, 0700, NULL));
    dm_fs_req_cleanup(&stReq);
    TEST_CHECK(DM_OK == dm_fs_read_file(acRoFile, 0u, &pcBuf, &uLen));
    TEST_CHECK((4u == uLen) && (NULL != pcBuf) && (0 == strcmp(pcBuf, "safe")));
    dm_free(pcBuf);
    TEST_CHECK(0 == test__count_tmp_leftovers(acRoDir));
  }
#endif

  /* TC-FSU-09: write_atomic 并发读不撕裂 (200 次读，mutex 保护消除 TSan data race) */
  {
    test_atomic_race_st stRace;
    dm_thread_t stWriter;
    int iReadOk = 0;
    int iTorn = 0;

    (void)snprintf(acPath, sizeof(acPath), "%s/race_atomic.bin", pcDir);
    {
      uint8 *pu8Init = (uint8 *)dm_malloc(65536u);
      TEST_CHECK(NULL != pu8Init);
      memset(pu8Init, 'A', 65536u);
      TEST_CHECK(DM_OK == dm_fs_write_atomic(acPath, pu8Init, 65536u, 0600));
      dm_free(pu8Init);
    }
    memset(&stRace, 0, sizeof(stRace));
    stRace.pcPath = acPath;
    TEST_CHECK(0 == dm_mutex_init(&stRace.stLock));
    TEST_CHECK(0 == dm_thread_create(&stWriter, test__atomic_writer_thread, &stRace));

    while (iReadOk < 200)
    {
      int iRdRc = dm_fs_read_file(acPath, 0u, &pcBuf, &uLen);
      if (DM_OK == iRdRc)
      {
        char cFirst = (uLen > 0u) ? pcBuf[0] : '\0';
        size_t uI = 0u;
        if ((65536u != uLen) || (('A' != cFirst) && ('B' != cFirst)))
        {
          iTorn++;
        }
        else
        {
          for (uI = 1u; uI < uLen; uI++)
          {
            if (pcBuf[uI] != cFirst)
            {
              iTorn++;
              break;
            }
          }
        }
        dm_free(pcBuf);
        iReadOk++;
      }
      else
      {
        dm_sleep(1u);
      }
    }
    dm_mutex_lock(&stRace.stLock);
    stRace.iStop = 1;
    dm_mutex_unlock(&stRace.stLock);
    (void)dm_thread_join(&stWriter);
    dm_mutex_destroy(&stRace.stLock);
    TEST_CHECK((0 == iTorn) && (0 == stRace.iWriteFail));
  }

  /* 核验目录无任何 .dm-tmp 残留 */
  TEST_CHECK(0 == test__count_tmp_leftovers(pcDir));

  /* TC-FSU-10 & 11: append_line 断电半行兜底 + 超长行向量写 + 防行注入 */
  (void)snprintf(acPath, sizeof(acPath), "%s/audit.jsonl", pcDir);
  TEST_CHECK(DM_OK == dm_fs_write_atomic(acPath, "half_corrupted", 14u, 0644));
  TEST_CHECK(DM_INVALID == dm_fs_append_line(acPath, "a\nb", 3u));
  TEST_CHECK(DM_INVALID == dm_fs_append_line(acPath, "a\rb", 3u));
  TEST_CHECK(DM_OK == dm_fs_append_line(acPath, "{\"ok\":1}", 8u));
  TEST_CHECK(DM_OK == dm_fs_read_file(acPath, 0u, &pcBuf, &uLen));
  TEST_CHECK((24u == uLen) && (NULL != pcBuf) &&
             (0 == strcmp(pcBuf, "half_corrupted\n{\"ok\":1}\n")));
  dm_free(pcBuf);
  {
    char acBigLine[5000];
    memset(acBigLine, 'L', sizeof(acBigLine));
    TEST_CHECK(DM_OK == dm_fs_append_line(acPath, acBigLine, sizeof(acBigLine)));
    TEST_CHECK(DM_OK == dm_fs_read_file(acPath, 0u, &pcBuf, &uLen));
    TEST_CHECK((24u + sizeof(acBigLine) + 1u == uLen) && (NULL != pcBuf) &&
               ('\n' == pcBuf[uLen - 1u]) &&
               (0 == memcmp(pcBuf + 24u, acBigLine, sizeof(acBigLine))));
    dm_free(pcBuf);
  }

  /* TC-FSU-12: 4096 字节超长路径防御 */
  memset(acLong, 'x', sizeof(acLong) - 1u);
  acLong[sizeof(acLong) - 1u] = '\0';
  TEST_CHECK((DM_OVERFLOW == dm_fs_write_atomic(acLong, "a", 1u, 0644)) ||
             (DM_INVALID == dm_fs_write_atomic(acLong, "a", 1u, 0644)));
  TEST_CHECK((DM_OVERFLOW == dm_fs_mkdir_p(acLong, 0755)) ||
             (DM_INVALID == dm_fs_mkdir_p(acLong, 0755)));
  return;
}

#if defined(_WIN32)
static bool_t test__win_check_owner_only_dacl(dm_in const char *pcPath, dm_out bool_t *pbProtected,
                                              dm_out DWORD *pdwAceCount)
{
  wchar_t awcPath[1024];
  PSECURITY_DESCRIPTOR pSd = NULL;
  PACL pDacl = NULL;
  SECURITY_DESCRIPTOR_CONTROL wCtrl = 0u;
  DWORD dwRev = 0u;
  ACL_SIZE_INFORMATION stAclInfo;
  HANDLE hTok = NULL;
  union
  {
    TOKEN_USER stUser;
    uint8 au8Raw[512];
  } uTok;
  DWORD dwNeed = 0u;
  BOOL bTokOk = FALSE;
  uint8 au8WorldSid[SECURITY_MAX_SID_SIZE];
  uint8 au8UsersSid[SECURITY_MAX_SID_SIZE];
  DWORD dwWorldLen = sizeof(au8WorldSid);
  DWORD dwUsersLen = sizeof(au8UsersSid);
  bool_t bOk = DM_FALSE;

  *pbProtected = DM_FALSE;
  *pdwAceCount = 0u;
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, pcPath, -1, awcPath, 1024) <= 0)
  {
    return DM_FALSE;
  }
  if (ERROR_SUCCESS != GetNamedSecurityInfoW(awcPath, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                             NULL, NULL, &pDacl, NULL, &pSd))
  {
    return DM_FALSE;
  }
  if ((NULL == pSd) || (NULL == pDacl) || (0 == GetSecurityDescriptorControl(pSd, &wCtrl, &dwRev)))
  {
    if (NULL != pSd)
    {
      (void)LocalFree(pSd);
    }
    return DM_FALSE;
  }
  *pbProtected = (0u != (wCtrl & SE_DACL_PROTECTED)) ? DM_TRUE : DM_FALSE;
  memset(&stAclInfo, 0, sizeof(stAclInfo));
  if (0 == GetAclInformation(pDacl, &stAclInfo, (DWORD)sizeof(stAclInfo), AclSizeInformation))
  {
    (void)LocalFree(pSd);
    return DM_FALSE;
  }
  *pdwAceCount = stAclInfo.AceCount;

  memset(&uTok, 0, sizeof(uTok));
  if (0 != OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok))
  {
    bTokOk = GetTokenInformation(hTok, TokenUser, uTok.au8Raw, (DWORD)sizeof(uTok.au8Raw), &dwNeed);
    (void)CloseHandle(hTok);
  }
  if ((0 != bTokOk) && (NULL != uTok.stUser.User.Sid) && (1u == stAclInfo.AceCount) &&
      (DM_TRUE == *pbProtected))
  {
    LPVOID pAce = NULL;
    if ((0 != GetAce(pDacl, 0u, &pAce)) && (NULL != pAce))
    {
      ACCESS_ALLOWED_ACE *pstAllow = (ACCESS_ALLOWED_ACE *)pAce;
      PSID pAceSid = (PSID)&pstAllow->SidStart;
      BOOL bHasWorld = CreateWellKnownSid(WinWorldSid, NULL, au8WorldSid, &dwWorldLen);
      BOOL bHasUsers = CreateWellKnownSid(WinBuiltinUsersSid, NULL, au8UsersSid, &dwUsersLen);
      if ((ACCESS_ALLOWED_ACE_TYPE == pstAllow->Header.AceType) &&
          (0 != EqualSid(pAceSid, uTok.stUser.User.Sid)) &&
          ((0 == bHasWorld) || (0 == EqualSid(pAceSid, au8WorldSid))) &&
          ((0 == bHasUsers) || (0 == EqualSid(pAceSid, au8UsersSid))))
      {
        bOk = DM_TRUE;
      }
    }
  }
  (void)LocalFree(pSd);
  return bOk;
}
#endif

static void test_fs_util_private_permissions(dm_in const char *pcDir)
{
  char acParent[384];
  char acMid[384];
  char acLeaf[384];
  char acPrivFile[384];
  char acPubFile[384];
  char acPubDir[384];
  char acTighten[384];

  TEST_CASE("TC-FSU-13: private 0700/0600 permissions & Win32 SDDL owner-only protected DACL");
  (void)snprintf(acParent, sizeof(acParent), "%s/existing_parent", pcDir);
  (void)snprintf(acMid, sizeof(acMid), "%s/existing_parent/priv_mid", pcDir);
  (void)snprintf(acLeaf, sizeof(acLeaf), "%s/existing_parent/priv_mid/priv_leaf", pcDir);
  (void)snprintf(acPrivFile, sizeof(acPrivFile), "%s/existing_parent/priv_mid/priv_leaf/secret.key",
                 pcDir);
  (void)snprintf(acPubFile, sizeof(acPubFile), "%s/existing_parent/public.txt", pcDir);
  (void)snprintf(acPubDir, sizeof(acPubDir), "%s/existing_parent/pub_dir", pcDir);
  (void)snprintf(acTighten, sizeof(acTighten), "%s/existing_parent/tighten_dir", pcDir);

  TEST_CHECK(DM_OK == dm_fs_mkdir_p(acParent, 0755));
  TEST_CHECK(DM_OK == dm_fs_mkdir_p(acLeaf, 0700));
  TEST_CHECK(DM_OK == dm_fs_write_atomic(acPrivFile, "secret-v1", 9u, 0600));
  TEST_CHECK(DM_OK == dm_fs_write_atomic(acPubFile, "public-v1", 9u, 0644));
  TEST_CHECK(DM_OK == dm_fs_mkdir_p(acPubDir, 0755));
  TEST_CHECK(DM_OK == dm_fs_mkdir_p(acTighten, 0755));
  TEST_CHECK(DM_OK == dm_fs_mkdir_p(acTighten, 0700));

#if defined(_WIN32)
  {
    bool_t bProt = DM_FALSE;
    DWORD dwCnt = 0u;

    /* 1) 新建中间目录与末级目标目录：SE_DACL_PROTECTED + 唯一 TokenUser ACE */
    TEST_CHECK(DM_TRUE == test__win_check_owner_only_dacl(acMid, &bProt, &dwCnt));
    TEST_CHECK(DM_TRUE == test__win_check_owner_only_dacl(acLeaf, &bProt, &dwCnt));

    /* 2) 私有文件 0600：SE_DACL_PROTECTED + 唯一 TokenUser ACE（覆盖写后仍保持） */
    TEST_CHECK(DM_TRUE == test__win_check_owner_only_dacl(acPrivFile, &bProt, &dwCnt));
    TEST_CHECK(DM_OK == dm_fs_write_atomic(acPrivFile, "secret-v2", 9u, 0600));
    TEST_CHECK(DM_TRUE == test__win_check_owner_only_dacl(acPrivFile, &bProt, &dwCnt));

    /* 3) 幂等收紧已存在的末级目录 */
    TEST_CHECK(DM_TRUE == test__win_check_owner_only_dacl(acTighten, &bProt, &dwCnt));

    /* 4) 非私有 0644/0755 与已有父目录未被强改写为 owner-only 受保护 DACL */
    TEST_CHECK(DM_FALSE == test__win_check_owner_only_dacl(acParent, &bProt, &dwCnt));
    TEST_CHECK(DM_FALSE == bProt);
    TEST_CHECK(DM_FALSE == test__win_check_owner_only_dacl(acPubFile, &bProt, &dwCnt));
    TEST_CHECK(DM_FALSE == bProt);
    TEST_CHECK(DM_FALSE == test__win_check_owner_only_dacl(acPubDir, &bProt, &dwCnt));
    TEST_CHECK(DM_FALSE == bProt);
  }
#else
  {
    dm_fs_st stReq;

    memset(&stReq, 0, sizeof(stReq));
    TEST_CHECK(0 == dm_fs_stat(NULL, &stReq, acLeaf, NULL));
    TEST_CHECK(0700u == (stReq.statbuf.st_mode & 0777u));
    dm_fs_req_cleanup(&stReq);

    memset(&stReq, 0, sizeof(stReq));
    TEST_CHECK(0 == dm_fs_stat(NULL, &stReq, acPrivFile, NULL));
    TEST_CHECK(0600u == (stReq.statbuf.st_mode & 0777u));
    dm_fs_req_cleanup(&stReq);
  }
#endif
  return;
}

int main(void)
{
  char acTmp[256] = {0};
  char acWork[320] = {0};
  size_t uTmpLen = sizeof(acTmp);
  size_t uMemBase = 0u;
  uint64 u64BadBase = 0u;

  setvbuf(stdout, NULL, _IONBF, 0);
  printf("==== DM v3.4.0-core Layer-2 infra tests (flock / sha256 / fs_util) ====\n");

  dm_mem_tag_init();
  uMemBase = dm_mem_tag_count();
  u64BadBase = dm_mem_bad_free_count();

  TEST_CHECK(0 == dm_os_tmpdir(acTmp, &uTmpLen));
  (void)snprintf(acWork, sizeof(acWork), "%s/dm_v34_test_%d", acTmp, (int)dm_os_getpid());
  TEST_CHECK(DM_OK == dm_fs_rm_rf(acWork));
  TEST_CHECK(DM_OK == dm_fs_mkdir_p(acWork, 0755));

  test_flock_basic_and_args(acWork);
  test_flock_multiprocess(acWork);
  test_flock_cloexec_and_info(acWork);
  test_sha256_all(acWork);
  test_fs_util_dir_and_rm(acWork);
  test_fs_util_rw_and_append(acWork);
  test_fs_util_private_permissions(acWork);

  TEST_CHECK(DM_OK == dm_fs_rm_rf(acWork));
  dm_mem_trim();

  /* TC-SYS-04: SLUB 0 泄漏、0 Double-Free 验收 */
  TEST_CHECK(uMemBase == dm_mem_tag_count());
  TEST_CHECK(u64BadBase == dm_mem_bad_free_count());
  if ((uMemBase != dm_mem_tag_count()) || (u64BadBase != dm_mem_bad_free_count()))
  {
    dm_mem_dump();
  }

  printf("==== %d passed, %d failed ====\n", g_iPass, g_iFail);
  return (0 == g_iFail) ? 0 : 1;
}
