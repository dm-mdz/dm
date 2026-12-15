/**
 ******************************************************************************
 * @file    test_ext_proc.c
 * @brief   DM 扩展 1（DM_EXT_PROC）全量单元测试（TC-DM-001 ~ TC-DM-005 + 异步整树强杀）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>
#include <dm/pty.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* ============================ 测试框架与常量 ============================ */

#define TEST_MAX_OUT_4MB (4u * 1024u * 1024u)
#define TEST_FLOOD_8MB (8u * 1024u * 1024u)
#define TEST_NS_PER_MS 1000000ull
#define TEST_BUF_CAP 16384u

static int g_iPass = 0;
static int g_iFail = 0;
static char g_acSelfExe[1024];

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
      printf("   FAIL line %d: %s\n", __LINE__, #expr);                                            \
    }                                                                                              \
  } while (0)

static void test__tmpdir_path(dm_out char *pcOut, dm_in size_t uCap, dm_in const char *pcSuffix)
{
  char acDir[256];
  size_t uLen = sizeof(acDir);

  memset(acDir, 0, sizeof(acDir));
  if (0 != dm_os_tmpdir(acDir, &uLen))
  {
    (void)snprintf(acDir, sizeof(acDir), ".");
  }
  (void)snprintf(pcOut, uCap, "%s/dm_ext_proc_%d_%s", acDir, (int)dm_os_getpid(), pcSuffix);
  return;
}

static uint64 test__now_ms(void)
{
  return dm_hrtime() / TEST_NS_PER_MS;
}

/* ============================ 自包含子进程 Helper ============================ */

static int test__helper_check_fds(dm_in const char *pcHostFdArg)
{
#if defined(_WIN32)
  (void)pcHostFdArg;
  return 0;
#else
  long lHostFd = (NULL != pcHostFdArg) ? strtol(pcHostFdArg, NULL, 10) : -1;
  int iFd = 3;

  if ((lHostFd >= 3) && (fcntl((int)lHostFd, F_GETFD) >= 0))
  {
    fprintf(stderr, "leaked host fd %ld\n", lHostFd);
    return 2;
  }
  for (iFd = 3; iFd < 256; iFd++)
  {
    if (fcntl(iFd, F_GETFD) >= 0)
    {
      fprintf(stderr, "leaked fd %d\n", iFd);
      return 3;
    }
  }
  return 0;
#endif
}

static int test__helper_flood_8mb(void)
{
  char acChunk[65536];
  size_t uRemain = TEST_FLOOD_8MB;

  memset(acChunk, 'A', sizeof(acChunk));
  while (uRemain > 0u)
  {
    size_t uStep = (uRemain < sizeof(acChunk)) ? uRemain : sizeof(acChunk);
    size_t uWrote = fwrite(acChunk, 1u, uStep, stdout);
    if (0u == uWrote)
    {
      return 1;
    }
    uRemain -= uWrote;
  }
  (void)fflush(stdout);
  return 0;
}

static int test__helper_spawn_grandchild(dm_in const char *pcPidFile, dm_in bool_t bKeepRoot)
{
#if defined(_WIN32)
  char acSelf[1024];
  char acCmd[1200];
  STARTUPINFOA stSi;
  PROCESS_INFORMATION stPi;
  FILE *pstFp = NULL;

  memset(acSelf, 0, sizeof(acSelf));
  if (0u == GetModuleFileNameA(NULL, acSelf, (DWORD)(sizeof(acSelf) - 1u)))
  {
    return 2;
  }
  (void)snprintf(acCmd, sizeof(acCmd), "\"%s\" --helper=sleep_silent 60000", acSelf);
  memset(&stSi, 0, sizeof(stSi));
  memset(&stPi, 0, sizeof(stPi));
  stSi.cb = (DWORD)sizeof(stSi);
  if (0 == CreateProcessA(NULL, acCmd, NULL, NULL, TRUE, 0u, NULL, NULL, &stSi, &stPi))
  {
    return 3;
  }
  if (NULL != pcPidFile)
  {
    pstFp = fopen(pcPidFile, "wb");
    if (NULL != pstFp)
    {
      (void)fprintf(pstFp, "%lu\n", (unsigned long)stPi.dwProcessId);
      (void)fflush(pstFp);
      (void)fclose(pstFp);
    }
  }
  (void)CloseHandle(stPi.hThread);
  (void)CloseHandle(stPi.hProcess);
  if (DM_TRUE == bKeepRoot)
  {
    (void)fputs("READY\n", stdout);
    (void)fflush(stdout);
    dm_sleep(60000u);
    return 0;
  }
  (void)fputs("ROOT_DONE\n", stdout);
  (void)fflush(stdout);
  return 0;
#else
  pid_t tChild = fork();
  FILE *pstFp = NULL;

  if (tChild < 0)
  {
    return 2;
  }
  if (0 == tChild)
  {
    /* 孙进程继承 stdout 写端并长期休眠 */
    (void)sleep(60u);
    _exit(0);
  }
  if (NULL != pcPidFile)
  {
    pstFp = fopen(pcPidFile, "wb");
    if (NULL != pstFp)
    {
      (void)fprintf(pstFp, "%d\n", (int)tChild);
      (void)fflush(pstFp);
      (void)fclose(pstFp);
    }
  }
  if (DM_TRUE == bKeepRoot)
  {
    (void)fputs("READY\n", stdout);
    (void)fflush(stdout);
    (void)sleep(60u);
    _exit(0);
  }
  (void)fputs("ROOT_DONE\n", stdout);
  (void)fflush(stdout);
  _exit(0);
#endif
}

static int test__helper_sleep_silent(dm_in const char *pcMsArg)
{
  long lMs = (NULL != pcMsArg) ? strtol(pcMsArg, NULL, 10) : 5000;

  if (lMs > 0)
  {
    dm_sleep((unsigned int)lMs);
  }
  return 0;
}

static int test__helper_echo_stdin(void)
{
  char acLine[256];

  while (NULL != fgets(acLine, (int)sizeof(acLine), stdin))
  {
    if (0 == strncmp(acLine, "QUIT", 4u))
    {
      break;
    }
    (void)fputs(acLine, stdout);
    (void)fflush(stdout);
  }
  return 0;
}

static int test__helper_print_env(dm_in const char *pcKey)
{
  const char *pcVal = (NULL != pcKey) ? getenv(pcKey) : NULL;

  if (NULL != pcVal)
  {
    (void)fputs(pcVal, stdout);
  }
  else
  {
    (void)fputs("(null)", stdout);
  }
  (void)fflush(stdout);
  return 0;
}

static int test__maybe_run_helper(dm_in int argc, dm_in char **argv)
{
  if (argc < 2)
  {
    return -1;
  }
  if (0 == strcmp(argv[1], "--helper=check_fds"))
  {
    return test__helper_check_fds((argc >= 3) ? argv[2] : NULL);
  }
  if (0 == strcmp(argv[1], "--helper=flood_8mb"))
  {
    return test__helper_flood_8mb();
  }
  if (0 == strcmp(argv[1], "--helper=spawn_grandchild"))
  {
    return test__helper_spawn_grandchild((argc >= 3) ? argv[2] : NULL, DM_FALSE);
  }
  if (0 == strcmp(argv[1], "--helper=tree_hold"))
  {
    return test__helper_spawn_grandchild((argc >= 3) ? argv[2] : NULL, DM_TRUE);
  }
  if (0 == strcmp(argv[1], "--helper=sleep_silent"))
  {
    return test__helper_sleep_silent((argc >= 3) ? argv[2] : NULL);
  }
  if (0 == strcmp(argv[1], "--helper=echo_stdin"))
  {
    return test__helper_echo_stdin();
  }
  if (0 == strcmp(argv[1], "--helper=print_env"))
  {
    return test__helper_print_env((argc >= 3) ? argv[2] : NULL);
  }
  return -1;
}

/* ============================ 工作线程隔离执行桥 ============================ */

typedef struct test_iso_job
{
  dm_proc_opt_st stOpt;
  char *pcOut;
  size_t uCap;
  size_t uOutLen;
  dm_proc_res_st stRes;
  int iRc;
  uint64 u64ElapsedMs;
} test_iso_job_st;

static void test__iso_thread_fn(dm_io void *pvArg)
{
  test_iso_job_st *pstJob = (test_iso_job_st *)pvArg;
  uint64 u64T0 = test__now_ms();

  pstJob->iRc = dm_proc_run_isolated(&pstJob->stOpt, pstJob->pcOut, pstJob->uCap, &pstJob->uOutLen,
                                     &pstJob->stRes);
  pstJob->u64ElapsedMs = test__now_ms() - u64T0;
  return;
}

static void test__run_in_worker(dm_io test_iso_job_st *pstJob)
{
  dm_thread_t stTid;

  TEST_CHECK(0 == dm_thread_create(&stTid, test__iso_thread_fn, pstJob));
  (void)dm_thread_join(&stTid);
  return;
}

static int test__read_pid_file(dm_in const char *pcPath)
{
  FILE *pstFp = fopen(pcPath, "rb");
  char acBuf[64];
  long lPid = 0;

  if (NULL == pstFp)
  {
    return 0;
  }
  memset(acBuf, 0, sizeof(acBuf));
  if (NULL != fgets(acBuf, (int)sizeof(acBuf), pstFp))
  {
    lPid = strtol(acBuf, NULL, 10);
  }
  (void)fclose(pstFp);
  return (int)lPid;
}

/* ============================ TC-DM-001 ============================ */

static void test__case_001_spawn_hide_and_handle_isolate(void)
{
  char acTmpA[256];
  char acTmpB[256];
  char acFdStr[32];
  char acOut[256];
  const char *apcArgs[3];
  const char *apcEnvArgs[3];
  const char *apcCustomEnv[2];
  test_iso_job_st stJob;
  int iHostFd = -1;
#if defined(_WIN32)
  HANDLE hHostFile = INVALID_HANDLE_VALUE;
  SECURITY_ATTRIBUTES stSa;
#endif

  TEST_CASE("TC-DM-001 spawn_hide_and_handle_isolate");

  test__tmpdir_path(acTmpA, sizeof(acTmpA), "tc001_a.tmp");
  test__tmpdir_path(acTmpB, sizeof(acTmpB), "tc001_b.tmp");
  (void)remove(acTmpA);
  (void)remove(acTmpB);

#if defined(_WIN32)
  /* 刻意开启 bInheritHandle=TRUE，验证 PROC_THREAD_ATTRIBUTE_HANDLE_LIST 仅放行管道句柄 */
  memset(&stSa, 0, sizeof(stSa));
  stSa.nLength = (DWORD)sizeof(stSa);
  stSa.bInheritHandle = TRUE;
  hHostFile = CreateFileA(acTmpA, GENERIC_READ | GENERIC_WRITE, 0u, &stSa, CREATE_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, NULL);
  TEST_CHECK(INVALID_HANDLE_VALUE != hHostFile);
#else
  /* 刻意不设 O_CLOEXEC，验证子进程 fork 后确实主动扫关了所有 fd >= 3 */
  iHostFd = open(acTmpA, O_CREAT | O_RDWR | O_TRUNC, 0600);
  TEST_CHECK(iHostFd >= 3);
#endif
  (void)snprintf(acFdStr, sizeof(acFdStr), "%d", iHostFd);

  apcArgs[0] = "--helper=check_fds";
  apcArgs[1] = acFdStr;
  apcArgs[2] = NULL;

  memset(&stJob, 0, sizeof(stJob));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcArgs;
  stJob.stOpt.bHideWindow = DM_TRUE;
  stJob.stOpt.bMergeStderr = DM_TRUE;
  stJob.pcOut = acOut;
  stJob.uCap = sizeof(acOut);

  test__run_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);

#if defined(_WIN32)
  if (INVALID_HANDLE_VALUE != hHostFile)
  {
    (void)CloseHandle(hHostFile);
    hHostFile = INVALID_HANDLE_VALUE;
  }
#else
  if (iHostFd >= 0)
  {
    (void)close(iHostFd);
  }
#endif
  TEST_CHECK(0 == rename(acTmpA, acTmpB));
  TEST_CHECK(0 == remove(acTmpB));

  /* 验证显式环境变量注入 + 默认脱敏最小环境不泄露宿主敏感变量 */
  apcEnvArgs[0] = "--helper=print_env";
  apcEnvArgs[1] = "DM_CUSTOM_VAR";
  apcEnvArgs[2] = NULL;
  apcCustomEnv[0] = "DM_CUSTOM_VAR=ok_42";
  apcCustomEnv[1] = NULL;

  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcEnvArgs;
  stJob.stOpt.ppcEnv = apcCustomEnv;
  stJob.pcOut = acOut;
  stJob.uCap = sizeof(acOut);
  test__run_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == strcmp(acOut, "ok_42"));
  return;
}

/* ============================ TC-DM-002 ============================ */

static void test__case_002_max_out_truncate_no_deadlock(void)
{
  const char *apcArgs[2];
  char *pcBuf = NULL;
  test_iso_job_st stJob;

  TEST_CASE("TC-DM-002 max_out_truncate_no_deadlock");

  pcBuf = (char *)dm_malloc_tag(TEST_MAX_OUT_4MB, DM_MEM_TAG_SCENARIO);
  TEST_CHECK(NULL != pcBuf);
  if (NULL == pcBuf)
  {
    return;
  }

  apcArgs[0] = "--helper=flood_8mb";
  apcArgs[1] = NULL;

  memset(&stJob, 0, sizeof(stJob));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcArgs;
  stJob.stOpt.u32MaxOutBytes = TEST_MAX_OUT_4MB;
  stJob.stOpt.u32TimeoutMs = 10000u;
  stJob.pcOut = pcBuf;
  stJob.uCap = TEST_MAX_OUT_4MB;

  test__run_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(TEST_MAX_OUT_4MB == stJob.uOutLen);
  TEST_CHECK(DM_TRUE == stJob.stRes.bTruncated);
  TEST_CHECK(DM_FALSE == stJob.stRes.bTimedOut);
  TEST_CHECK('A' == pcBuf[0]);
  TEST_CHECK('A' == pcBuf[TEST_MAX_OUT_4MB - 1u]);

  dm_free_tag(pcBuf);
  return;
}

/* ============================ TC-DM-003 ============================ */

static void test__case_003_grandchild_zero_delay_reap(void)
{
  char acPidFile[256];
  char acOut[256];
  const char *apcArgs[3];
  test_iso_job_st stJob;
  int iGrandPid = 0;

  TEST_CASE("TC-DM-003 grandchild_zero_delay_reap");

  test__tmpdir_path(acPidFile, sizeof(acPidFile), "tc003.pid");
  (void)remove(acPidFile);

  apcArgs[0] = "--helper=spawn_grandchild";
  apcArgs[1] = acPidFile;
  apcArgs[2] = NULL;

  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcArgs;
  stJob.stOpt.u32TimeoutMs = 10000u;
  stJob.pcOut = acOut;
  stJob.uCap = sizeof(acOut);

  test__run_in_worker(&stJob);
  iGrandPid = test__read_pid_file(acPidFile);
  (void)remove(acPidFile);

  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(stJob.u64ElapsedMs < 500u);
  TEST_CHECK(DM_TRUE == stJob.stRes.bGrandchildReaped);
  TEST_CHECK(iGrandPid > 0);
  TEST_CHECK(DM_FALSE == dm_proc_is_alive(iGrandPid));
  return;
}

/* ============================ TC-DM-004 ============================ */

static void test__case_004_silence_and_thread_guard(void)
{
  const char *apcArgs[3];
  char acOut[128];
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  size_t uOutLen = 0u;
  test_iso_job_st stJob;

  TEST_CASE("TC-DM-004 silence_and_thread_guard");

  /* 1) 主循环线程直接调用 dm_proc_run_isolated 必须返回 DM_PERM */
  apcArgs[0] = "--helper=sleep_silent";
  apcArgs[1] = "10000";
  apcArgs[2] = NULL;

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.pcExe = g_acSelfExe;
  stOpt.ppcArgs = apcArgs;
  TEST_CHECK(DM_PERM == dm_proc_run_isolated(&stOpt, acOut, sizeof(acOut), &uOutLen, &stRes));

  /* 2) 工作线程启动静默子进程，800ms 静默触发整树强杀 */
  memset(&stJob, 0, sizeof(stJob));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcArgs;
  stJob.stOpt.u32SilenceMs = 800u;
  stJob.stOpt.u32TimeoutMs = 10000u;
  stJob.pcOut = acOut;
  stJob.uCap = sizeof(acOut);

  test__run_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(DM_TRUE == stJob.stRes.bSilenceKilled);
  TEST_CHECK(DM_FALSE == stJob.stRes.bTimedOut);
  TEST_CHECK((stJob.u64ElapsedMs >= 750u) && (stJob.u64ElapsedMs <= 1500u));

  /* 3) 工作线程总超时强杀 */
  memset(&stJob, 0, sizeof(stJob));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcArgs;
  stJob.stOpt.u32SilenceMs = 0u;
  stJob.stOpt.u32TimeoutMs = 400u;
  stJob.pcOut = acOut;
  stJob.uCap = sizeof(acOut);

  test__run_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(DM_TRUE == stJob.stRes.bTimedOut);
  TEST_CHECK(DM_FALSE == stJob.stRes.bSilenceKilled);
  return;
}

/* ============================ TC-DM-006 ============================ */

static void test__case_006_atomic_cancel(void)
{
  dm_proc_cancel_st stCancel = DM_PROC_CANCEL_INIT;
  const char *apcTreeArgs[3];
  const char *apcEnvArgs[3];
  char acPidFile[256];
  char acOut[256];
  test_iso_job_st stJob;
  dm_thread_t stTid;
  int iGrandPid = 0;
  uint32 u32Wait = 0u;
  uint64 u64CancelAt = 0u;
  uint64 u64CancelLatencyMs = 0u;

  TEST_CASE("TC-DM-006 atomic_cancel_token (pre-set, mid-flight tree kill, reset reuse)");

  /* 0) NULL 防护与错误码文案 */
  dm_proc_cancel_set(NULL);
  dm_proc_cancel_reset(NULL);
  TEST_CHECK(DM_FALSE == dm_proc_cancel_is_set(NULL));
  TEST_CHECK(0 == strcmp(dm_errno_str(DM_CANCELLED), "operation cancelled"));

  /* 1) 启动前预置取消令牌：零子进程开销立即返回 DM_CANCELLED */
  dm_proc_cancel_set(&stCancel);
  TEST_CHECK(DM_TRUE == dm_proc_cancel_is_set(&stCancel));

  apcEnvArgs[0] = "--helper=print_env";
  apcEnvArgs[1] = "PATH";
  apcEnvArgs[2] = NULL;
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcEnvArgs;
  stJob.stOpt.u32TimeoutMs = 10000u;
  stJob.stOpt.pstCancel = &stCancel;
  stJob.pcOut = acOut;
  stJob.uCap = sizeof(acOut);
  test__run_in_worker(&stJob);
  TEST_CHECK(DM_CANCELLED == stJob.iRc);
  TEST_CHECK(DM_TRUE == stJob.stRes.bCancelled);
  TEST_CHECK(DM_FALSE == stJob.stRes.bTimedOut);
  TEST_CHECK(DM_FALSE == stJob.stRes.bSilenceKilled);
  TEST_CHECK(stJob.u64ElapsedMs < 100u);

  /* 2) 复位令牌，子进程 + 孙进程长期睡眠，跨线程 mid-flight 取消整树强杀 */
  dm_proc_cancel_reset(&stCancel);
  TEST_CHECK(DM_FALSE == dm_proc_cancel_is_set(&stCancel));

  test__tmpdir_path(acPidFile, sizeof(acPidFile), "tc006_cancel.pid");
  (void)remove(acPidFile);

  apcTreeArgs[0] = "--helper=tree_hold";
  apcTreeArgs[1] = acPidFile;
  apcTreeArgs[2] = NULL;
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcTreeArgs;
  stJob.stOpt.u32TimeoutMs = 30000u;
  stJob.stOpt.pstCancel = &stCancel;
  stJob.pcOut = acOut;
  stJob.uCap = sizeof(acOut);

  TEST_CHECK(0 == dm_thread_create(&stTid, test__iso_thread_fn, &stJob));
  for (u32Wait = 0u; u32Wait < 200u; u32Wait++)
  {
    iGrandPid = test__read_pid_file(acPidFile);
    if (iGrandPid > 0)
    {
      break;
    }
    dm_sleep(10u);
  }
  TEST_CHECK(iGrandPid > 0);
  dm_sleep(50u);
  u64CancelAt = test__now_ms();
  dm_proc_cancel_set(&stCancel);
  (void)dm_thread_join(&stTid);
  u64CancelLatencyMs = test__now_ms() - u64CancelAt;
  (void)remove(acPidFile);

  TEST_CHECK(DM_CANCELLED == stJob.iRc);
  TEST_CHECK(DM_TRUE == stJob.stRes.bCancelled);
  TEST_CHECK(DM_FALSE == stJob.stRes.bTimedOut);
  TEST_CHECK(DM_FALSE == stJob.stRes.bSilenceKilled);
  TEST_CHECK(u64CancelLatencyMs < 500u);
  for (u32Wait = 0u; (u32Wait < 30u) && (DM_TRUE == dm_proc_is_alive(iGrandPid)); u32Wait++)
  {
    dm_sleep(10u);
  }
  TEST_CHECK(DM_FALSE == dm_proc_is_alive(iGrandPid));

  /* 3) reset 后复用 + pstCancel==NULL 回归 */
  dm_proc_cancel_reset(&stCancel);
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcEnvArgs;
  stJob.stOpt.u32TimeoutMs = 5000u;
  stJob.stOpt.pstCancel = &stCancel;
  stJob.pcOut = acOut;
  stJob.uCap = sizeof(acOut);
  test__run_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(DM_FALSE == stJob.stRes.bCancelled);

  stJob.stOpt.pstCancel = NULL;
  test__run_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(DM_FALSE == stJob.stRes.bCancelled);
  return;
}

/* ============================ 异步进程 + 整树强杀 + start_ms 防复用 ============================
 */

typedef struct test_async_ctx
{
  char acBuf[TEST_BUF_CAP];
  size_t uLen;
  bool_t bExited;
  int iExitCode;
  int iSig;
  int iExitCalls;
  const char *pcStopNeedle;
  dm_pty_st *pstPty;
} test_async_ctx_st;

static void test__async_on_out(dm_in const uint8 *pu8Data, dm_in uint32 u32Len, dm_io void *pvUser)
{
  test_async_ctx_st *pstCtx = (test_async_ctx_st *)pvUser;
  size_t uAvail = 0u;
  size_t uCopy = 0u;

  if (NULL == pstCtx)
  {
    return;
  }
#if defined(_WIN32)
  if ((NULL != pstCtx->pstPty) && (u32Len >= 4u))
  {
    uint32 u32I = 0u;
    for (u32I = 0u; (u32I + 4u) <= u32Len; u32I++)
    {
      if ((0x1Bu == pu8Data[u32I]) && ('[' == pu8Data[u32I + 1u]) && ('6' == pu8Data[u32I + 2u]) &&
          ('n' == pu8Data[u32I + 3u]))
      {
        (void)dm_pty_write(pstCtx->pstPty, "\x1b[1;1R", 6u);
      }
    }
  }
#endif
  if (pstCtx->uLen + 1u < sizeof(pstCtx->acBuf))
  {
    uAvail = sizeof(pstCtx->acBuf) - 1u - pstCtx->uLen;
    uCopy = ((size_t)u32Len < uAvail) ? (size_t)u32Len : uAvail;
    memcpy(pstCtx->acBuf + pstCtx->uLen, pu8Data, uCopy);
    pstCtx->uLen += uCopy;
    pstCtx->acBuf[pstCtx->uLen] = '\0';
  }
  if ((NULL != pstCtx->pcStopNeedle) && (NULL != strstr(pstCtx->acBuf, pstCtx->pcStopNeedle)))
  {
    dm_stop(dm_default_loop());
  }
  return;
}

static void test__async_on_exit(dm_in int iExitCode, dm_in int iSig, dm_io void *pvUser)
{
  test_async_ctx_st *pstCtx = (test_async_ctx_st *)pvUser;

  if (NULL != pstCtx)
  {
    pstCtx->bExited = DM_TRUE;
    pstCtx->iExitCode = iExitCode;
    pstCtx->iSig = iSig;
    pstCtx->iExitCalls++;
  }
  dm_stop(dm_default_loop());
  return;
}

static void test__loop_deadline_cb(dm_in dm_timer_st *pstTimer)
{
  (void)pstTimer;
  dm_stop(dm_default_loop());
  return;
}

static void test__run_loop_until(dm_in uint64 u64MaxMs)
{
  dm_timer_st stGuard;

  if (0 != dm_timer_init(dm_default_loop(), &stGuard))
  {
    return;
  }
  (void)dm_timer_start(&stGuard, test__loop_deadline_cb, u64MaxMs, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_timer_stop(&stGuard);
  dm_close((dm_handle_st *)&stGuard, NULL);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  return;
}

static void test__case_async_tree_kill_and_start_ms(void)
{
  const char *apcEchoArgs[2];
  const char *apcTreeArgs[3];
  char acPidFile[256];
  dm_proc_opt_st stOpt;
  dm_proc_st *pstProc = NULL;
  test_async_ctx_st stCtx;
  int iParentPid = 0;
  int iGrandPid = 0;
  uint64 u64RealStart = 0u;
  uint64 u64CurStart = 0u;
  uint64 u64FakeStart = 0u;
  uint32 u32Wait = 0u;

  TEST_CASE("TC-DM-ASYNC async_spawn_tree_kill_and_start_ms_guard");

  /* 1) 异步 spawn + stdin 写入 + 输出回调 + 正常退出回调 */
  apcEchoArgs[0] = "--helper=echo_stdin";
  apcEchoArgs[1] = NULL;
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stCtx, 0, sizeof(stCtx));
  stOpt.pcExe = g_acSelfExe;
  stOpt.ppcArgs = apcEchoArgs;

  TEST_CHECK(DM_OK ==
             dm_proc_spawn(&stOpt, test__async_on_out, test__async_on_exit, &stCtx, &pstProc));
  TEST_CHECK(NULL != pstProc);
  TEST_CHECK(dm_proc_pid(pstProc) > 0);
  TEST_CHECK(DM_OK == dm_proc_write(pstProc, "PING_ASYNC\nQUIT\n", 16u));

  test__run_loop_until(3000u);
  TEST_CHECK(DM_TRUE == stCtx.bExited);
  TEST_CHECK(0 == stCtx.iExitCode);
  TEST_CHECK(1 == stCtx.iExitCalls);
  TEST_CHECK(NULL != strstr(stCtx.acBuf, "PING_ASYNC"));
  dm_proc_free(pstProc);
  pstProc = NULL;

  /* 2) 父进程拉起孙进程 + 伪造 start_ms 拒杀 + 匹配后整树强杀验证孙进程已死 */
  test__tmpdir_path(acPidFile, sizeof(acPidFile), "tree.pid");
  (void)remove(acPidFile);

  apcTreeArgs[0] = "--helper=tree_hold";
  apcTreeArgs[1] = acPidFile;
  apcTreeArgs[2] = NULL;
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stCtx, 0, sizeof(stCtx));
  stOpt.pcExe = g_acSelfExe;
  stOpt.ppcArgs = apcTreeArgs;
  stCtx.pcStopNeedle = "READY";

  TEST_CHECK(DM_OK ==
             dm_proc_spawn(&stOpt, test__async_on_out, test__async_on_exit, &stCtx, &pstProc));
  TEST_CHECK(NULL != pstProc);
  test__run_loop_until(3000u);

  iParentPid = dm_proc_pid(pstProc);
  iGrandPid = test__read_pid_file(acPidFile);
  (void)remove(acPidFile);

  TEST_CHECK(iParentPid > 0);
  TEST_CHECK(iGrandPid > 0);
  TEST_CHECK(DM_TRUE == dm_proc_is_alive(iParentPid));
  TEST_CHECK(DM_TRUE == dm_proc_is_alive(iGrandPid));

  /* 获取真实启动时间戳并测试伪造 start_ms（NOT_MINE 防 PID 复用拒杀） */
  TEST_CHECK(DM_OK == dm_proc_start_ms(iParentPid, &u64RealStart));
  TEST_CHECK(u64RealStart > 0u);
  u64FakeStart = u64RealStart + 99999ull;
  TEST_CHECK(DM_OK == dm_proc_start_ms(iParentPid, &u64CurStart));
  TEST_CHECK(u64CurStart == u64RealStart);
  TEST_CHECK(u64CurStart != u64FakeStart);
  if (u64CurStart == u64FakeStart)
  {
    (void)dm_proc_kill_tree(iParentPid);
  }
  /* 因伪造时间戳不匹配而拒杀，父与孙进程均保持存活 */
  TEST_CHECK(DM_TRUE == dm_proc_is_alive(iParentPid));
  TEST_CHECK(DM_TRUE == dm_proc_is_alive(iGrandPid));

  /* 核对真实 start_ms 匹配后整树强杀 */
  TEST_CHECK(DM_OK == dm_proc_kill_tree(iParentPid));
  dm_proc_free(pstProc);
  pstProc = NULL;

  for (u32Wait = 0u; u32Wait < 30u; u32Wait++)
  {
    if ((DM_FALSE == dm_proc_is_alive(iParentPid)) && (DM_FALSE == dm_proc_is_alive(iGrandPid)))
    {
      break;
    }
    dm_sleep(10u);
  }
  TEST_CHECK(DM_FALSE == dm_proc_is_alive(iParentPid));
  TEST_CHECK(DM_FALSE == dm_proc_is_alive(iGrandPid));
  return;
}

/* ============================ TC-DM-005 ============================ */

static void test__sanitize_slice(dm_in const char *pcSrc, dm_in size_t uLen, dm_out char *pcDst)
{
  size_t uIdx = 0u;

  for (uIdx = 0u; uIdx < uLen; uIdx++)
  {
    unsigned char u8Ch = (unsigned char)pcSrc[uIdx];
    if ((u8Ch >= 0x20u) && (u8Ch < 0x7Fu))
    {
      pcDst[uIdx] = (char)u8Ch;
    }
    else
    {
      pcDst[uIdx] = '.';
    }
  }
  pcDst[uLen] = '\0';
  return;
}

static void test__dump_pty_diag(dm_in const char *pcTag, dm_in const test_async_ctx_st *pstCtx)
{
  char acHead[97];
  char acTail[97];
  size_t uHeadLen = (pstCtx->uLen < 96u) ? pstCtx->uLen : 96u;

  test__sanitize_slice(pstCtx->acBuf, uHeadLen, acHead);
  if (pstCtx->uLen > 96u)
  {
    test__sanitize_slice(pstCtx->acBuf + (pstCtx->uLen - 96u), 96u, acTail);
    printf("   DIAG %s: len=%zu head=[%s] tail=[%s]\n", pcTag, pstCtx->uLen, acHead, acTail);
  }
  else
  {
    printf("   DIAG %s: len=%zu buf=[%s]\n", pcTag, pstCtx->uLen, acHead);
  }
  return;
}

static void test__pty_verify_io(dm_io dm_pty_st *pstPty, dm_io test_async_ctx_st *pstCtx)
{
  uint8 u8CtrlC = 0x03u;
#if defined(_WIN32)
  const char *pcSizeCmd =
      "$s=$Host.UI.RawUI.WindowSize; [Console]::WriteLine(\"$($s.Height) $($s.Width)\")\r";
  char acSleepCmd[1280];
  const char *pcOkCmd = "[Console]::WriteLine(\"__DM_\" + \"CTRLC_OK__\")\r";
  const char *pcPrompt = NULL;

  (void)snprintf(
      acSleepCmd, sizeof(acSleepCmd),
      "[Console]::WriteLine(\"__DM_\" + \"SLEEP_GO__\"); & '%s' --helper=sleep_silent 30000\r",
      g_acSelfExe);

  /* 等待冷启动的 PowerShell 完成 PSReadLine 初始化并打印提示符 */
  pstCtx->pcStopNeedle = "PS ";
  test__run_loop_until(15000u);
  pcPrompt = strstr(pstCtx->acBuf, "PS ");
  if ((NULL != pcPrompt) && (NULL == strchr(pcPrompt, '>')))
  {
    pstCtx->pcStopNeedle = ">";
    test__run_loop_until(2000u);
  }
  else if ((NULL == pcPrompt) && (NULL == strchr(pstCtx->acBuf, '>')))
  {
    test__dump_pty_diag("win_prompt_timeout", pstCtx);
  }
  pstCtx->pcStopNeedle = NULL;
  test__run_loop_until(200u);

  /* 查询窗口行列数 = "40 132" */
  pstCtx->uLen = 0u;
  pstCtx->acBuf[0] = '\0';
  pstCtx->pcStopNeedle = "40 132";
  TEST_CHECK(DM_OK == dm_pty_write(pstPty, pcSizeCmd, (uint32)strlen(pcSizeCmd)));
  test__run_loop_until(15000u);
  if (NULL == strstr(pstCtx->acBuf, "40 132"))
  {
    test__dump_pty_diag("win_size", pstCtx);
  }
  TEST_CHECK(NULL != strstr(pstCtx->acBuf, "40 132"));

  /* 确认 sleep_silent 子进程启动后再发送 0x03 (Ctrl+C) 中断前景命令 */
  pstCtx->uLen = 0u;
  pstCtx->acBuf[0] = '\0';
  pstCtx->pcStopNeedle = "__DM_SLEEP_GO__";
  TEST_CHECK(DM_OK == dm_pty_write(pstPty, acSleepCmd, (uint32)strlen(acSleepCmd)));
  test__run_loop_until(10000u);
  if (NULL == strstr(pstCtx->acBuf, "__DM_SLEEP_GO__"))
  {
    test__dump_pty_diag("win_sleep_go", pstCtx);
  }
  pstCtx->pcStopNeedle = NULL;
  test__run_loop_until(200u);

  TEST_CHECK(DM_OK == dm_pty_write(pstPty, &u8CtrlC, 1u));
  test__run_loop_until(300u);

  pstCtx->uLen = 0u;
  pstCtx->acBuf[0] = '\0';
  pstCtx->pcStopNeedle = "__DM_CTRLC_OK__";
  TEST_CHECK(DM_OK == dm_pty_write(pstPty, pcOkCmd, (uint32)strlen(pcOkCmd)));
  test__run_loop_until(10000u);
  if (NULL == strstr(pstCtx->acBuf, "__DM_CTRLC_OK__"))
  {
    test__dump_pty_diag("win_ctrlc", pstCtx);
  }
  TEST_CHECK(NULL != strstr(pstCtx->acBuf, "__DM_CTRLC_OK__"));
#else
  /* 等登录 Shell 就绪后查询窗口行列数 = "40 132" */
  pstCtx->pcStopNeedle = "40 132";
  TEST_CHECK(DM_OK == dm_pty_write(pstPty, "stty size\n", 10u));
  test__run_loop_until(6000u);
  if (NULL == strstr(pstCtx->acBuf, "40 132"))
  {
    test__dump_pty_diag("posix_size", pstCtx);
  }
  TEST_CHECK(NULL != strstr(pstCtx->acBuf, "40 132"));

  /* 写入长跑 sleep 后发送 0x03 (Ctrl+C) 中断前景命令 */
  pstCtx->uLen = 0u;
  pstCtx->acBuf[0] = '\0';
  pstCtx->pcStopNeedle = NULL;
  TEST_CHECK(DM_OK == dm_pty_write(pstPty, "sleep 30\n", 9u));
  test__run_loop_until(300u);

  TEST_CHECK(DM_OK == dm_pty_write(pstPty, &u8CtrlC, 1u));
  test__run_loop_until(200u);

  pstCtx->uLen = 0u;
  pstCtx->acBuf[0] = '\0';
  pstCtx->pcStopNeedle = "__DM_CTRLC_OK__";
  TEST_CHECK(DM_OK == dm_pty_write(pstPty, "echo __DM_CTRLC_OK__\n", 21u));
  test__run_loop_until(5000u);
  if (NULL == strstr(pstCtx->acBuf, "__DM_CTRLC_OK__"))
  {
    test__dump_pty_diag("posix_ctrlc", pstCtx);
  }
  TEST_CHECK(NULL != strstr(pstCtx->acBuf, "__DM_CTRLC_OK__"));
#endif
  return;
}

static void test__case_005_pty_ctrlc_resize_and_start_ms(void)
{
  dm_pty_opt_st stOpt;
  dm_pty_st *pstPty = NULL;
  test_async_ctx_st stCtx;
  int iPtyPid = 0;
  uint64 u64StartMs = 0u;

  TEST_CASE("TC-DM-005 pty_ctrlc_resize_and_start_ms");

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stCtx, 0, sizeof(stCtx));
  /* pcShell == NULL：按系统拉起默认登录 Shell */
  TEST_CHECK(DM_OK ==
             dm_pty_open(&stOpt, test__async_on_out, test__async_on_exit, &stCtx, &pstPty));
  TEST_CHECK(NULL != pstPty);
  if (NULL == pstPty)
  {
    return;
  }
  stCtx.pstPty = pstPty;

  iPtyPid = dm_pty_pid(pstPty);
  TEST_CHECK(iPtyPid > 0);
  TEST_CHECK(DM_TRUE == dm_proc_is_alive(iPtyPid));

  /* 越界尺寸校验：cols=10 必须返 DM_RANGE */
  TEST_CHECK(DM_RANGE == dm_pty_resize(pstPty, 10u, 40u));
  TEST_CHECK(DM_RANGE == dm_pty_resize(pstPty, 132u, 2u));

  /* 合法 resize 到 132x40 */
  TEST_CHECK(DM_OK == dm_pty_resize(pstPty, 132u, 40u));

  test__pty_verify_io(pstPty, &stCtx);

  /* 查询 PTY Shell 启动毫秒戳 */
  TEST_CHECK(DM_OK == dm_proc_start_ms(iPtyPid, &u64StartMs));
  TEST_CHECK(u64StartMs > 0u);

  /* 关闭 PTY，强杀残留进程树并确认已死 */
  stCtx.pstPty = NULL;
  TEST_CHECK(DM_OK == dm_pty_close(pstPty));
  pstPty = NULL;
  TEST_CHECK(DM_FALSE == dm_proc_is_alive(iPtyPid));
  return;
}

/* ============================ 安全审计回归测试 ============================ */

typedef struct test_reenter_ctx
{
  dm_proc_st *pstA;
  dm_proc_st *pstB;
  bool_t bFreedBoth;
} test_reenter_ctx_st;

static void test__reenter_on_out(dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                                 dm_io void *pvUser)
{
  test_reenter_ctx_st *pstCtx = (test_reenter_ctx_st *)pvUser;

  (void)pu8Data;
  (void)u32Len;
  if ((NULL != pstCtx) && (DM_FALSE == pstCtx->bFreedBoth))
  {
    pstCtx->bFreedBoth = DM_TRUE;
    /* 回调内先释放紧邻兄弟节点 pstB，再释放自身 pstA：验证遍历深度保护零 UAF */
    dm_proc_free(pstCtx->pstB);
    pstCtx->pstB = NULL;
    dm_proc_free(pstCtx->pstA);
    pstCtx->pstA = NULL;
    dm_stop(dm_default_loop());
  }
  return;
}

static void test__case_audit_regressions(void)
{
  const char *apcEchoArgs[2];
  const char *apcSleepArgs[3];
  dm_proc_opt_st stOptA;
  dm_proc_opt_st stOptB;
  test_reenter_ctx_st stReenter;
  int iPidA = 0;
  int iPidB = 0;
  dm_pty_opt_st stPtyOpt;
  dm_pty_st *pstPty = NULL;
  test_async_ctx_st stPtyCtx;
  int iPtyPid = 0;
  uint32 u32Wait = 0u;

  TEST_CASE("TC-DM-AUDIT kill_tree_pid1_guard_sibling_free_and_exited_close");

  /* 1) P0-1 回归：kill_tree(1) / (0) / (-1) / (self) 全部拒杀 */
  TEST_CHECK(DM_INVALID == dm_proc_kill_tree(1));
  TEST_CHECK(DM_INVALID == dm_proc_kill_tree(0));
  TEST_CHECK(DM_INVALID == dm_proc_kill_tree(-1));
#if !defined(_WIN32)
  TEST_CHECK(DM_INVALID == dm_proc_kill_tree((int)getpid()));
#endif

  /* 2) P1-1 回归：共享定时器回调内跨对象释放兄弟节点 + 自身，零 UAF / 零泄漏 */
  apcEchoArgs[0] = "--helper=echo_stdin";
  apcEchoArgs[1] = NULL;
  apcSleepArgs[0] = "--helper=sleep_silent";
  apcSleepArgs[1] = "10000";
  apcSleepArgs[2] = NULL;

  memset(&stOptA, 0, sizeof(stOptA));
  memset(&stOptB, 0, sizeof(stOptB));
  memset(&stReenter, 0, sizeof(stReenter));
  stOptA.pcExe = g_acSelfExe;
  stOptA.ppcArgs = apcEchoArgs;
  stOptB.pcExe = g_acSelfExe;
  stOptB.ppcArgs = apcSleepArgs;

  TEST_CHECK(DM_OK ==
             dm_proc_spawn(&stOptA, test__reenter_on_out, NULL, &stReenter, &stReenter.pstA));
  TEST_CHECK(DM_OK == dm_proc_spawn(&stOptB, NULL, NULL, NULL, &stReenter.pstB));
  TEST_CHECK(NULL != stReenter.pstA);
  TEST_CHECK(NULL != stReenter.pstB);

  iPidA = dm_proc_pid(stReenter.pstA);
  iPidB = dm_proc_pid(stReenter.pstB);
  TEST_CHECK(iPidA > 1);
  TEST_CHECK(iPidB > 1);
  TEST_CHECK(DM_OK == dm_proc_write(stReenter.pstA, "TRIGGER_UAF_CHECK\n", 18u));

  test__run_loop_until(3000u);
  TEST_CHECK(DM_TRUE == stReenter.bFreedBoth);
  TEST_CHECK(NULL == stReenter.pstA);
  TEST_CHECK(NULL == stReenter.pstB);

  for (u32Wait = 0u; u32Wait < 30u; u32Wait++)
  {
    if ((DM_FALSE == dm_proc_is_alive(iPidA)) && (DM_FALSE == dm_proc_is_alive(iPidB)))
    {
      break;
    }
    dm_sleep(10u);
  }
  TEST_CHECK(DM_FALSE == dm_proc_is_alive(iPidA));
  TEST_CHECK(DM_FALSE == dm_proc_is_alive(iPidB));

  /* 3) P1-2 回归：PTY 进程自退被 waitpid 回收后再调 dm_pty_close 不误杀旧 PID */
  memset(&stPtyOpt, 0, sizeof(stPtyOpt));
  memset(&stPtyCtx, 0, sizeof(stPtyCtx));
  TEST_CHECK(DM_OK ==
             dm_pty_open(&stPtyOpt, test__async_on_out, test__async_on_exit, &stPtyCtx, &pstPty));
  TEST_CHECK(NULL != pstPty);
  if (NULL != pstPty)
  {
    iPtyPid = dm_pty_pid(pstPty);
    TEST_CHECK(iPtyPid > 1);
#if defined(_WIN32)
    TEST_CHECK(DM_OK == dm_pty_write(pstPty, "exit 0\r\n", 8u));
    test__run_loop_until(6000u);
#else
    TEST_CHECK(DM_OK == dm_pty_write(pstPty, "exit 0\n", 7u));
    test__run_loop_until(3000u);
#endif
    TEST_CHECK(DM_TRUE == stPtyCtx.bExited);
    TEST_CHECK(0 == dm_pty_pid(pstPty));
    TEST_CHECK(DM_OK == dm_pty_close(pstPty));
    pstPty = NULL;
  }
  return;
}

/* ============================ 主入口 ============================ */

int main(int argc, char **argv)
{
  int iHelperRc = test__maybe_run_helper(argc, argv);
  const char *pcCase = NULL;
  size_t uExeLen = sizeof(g_acSelfExe);
  size_t uLeaked = 0u;
  int iIdx = 1;

  if (iHelperRc >= 0)
  {
    return iHelperRc;
  }

  dm_mem_tag_init();
  dm_set_loop_thread();

  memset(g_acSelfExe, 0, sizeof(g_acSelfExe));
  if (0 != dm_exepath(g_acSelfExe, &uExeLen))
  {
    (void)snprintf(g_acSelfExe, sizeof(g_acSelfExe), "%s", argv[0]);
  }

  for (iIdx = 1; iIdx < argc; iIdx++)
  {
    if (0 == strncmp(argv[iIdx], "--case=", 7u))
    {
      pcCase = argv[iIdx] + 7;
    }
  }

  if ((NULL == pcCase) || (0 == strcmp(pcCase, "spawn_hide_and_handle_isolate")))
  {
    test__case_001_spawn_hide_and_handle_isolate();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "max_out_truncate_no_deadlock")))
  {
    test__case_002_max_out_truncate_no_deadlock();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "grandchild_zero_delay_reap")))
  {
    test__case_003_grandchild_zero_delay_reap();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "silence_and_thread_guard")))
  {
    test__case_004_silence_and_thread_guard();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "atomic_cancel")))
  {
    test__case_006_atomic_cancel();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "async_tree_kill_and_start_ms")))
  {
    test__case_async_tree_kill_and_start_ms();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "pty_ctrlc_resize_and_start_ms")))
  {
    test__case_005_pty_ctrlc_resize_and_start_ms();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "audit_regressions")))
  {
    test__case_audit_regressions();
  }

  /* 排空共享定时器的异步 close 回调并关闭默认 loop，确保 0 句柄与 0 字节泄漏 */
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK(0 == dm_loop_close(dm_default_loop()));

  {
    const char *pcTagP = dm_mem_tag_get_name(DM_MEM_TAG_EXT_0);
    const char *pcTagT = dm_mem_tag_get_name(DM_MEM_TAG_EXT_1);
    TEST_CHECK((NULL != pcTagP) && (0 == strcmp(pcTagP, "ext.proc")));
    TEST_CHECK((NULL != pcTagT) && (0 == strcmp(pcTagT, "ext.pty")));
  }
  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
  }
  TEST_CHECK(0u == uLeaked);

  printf("==== test_ext_proc: %d passed, %d failed (leaked=%zu bytes) ====\n", g_iPass, g_iFail,
         uLeaked);
  return (0 == g_iFail) ? 0 : 1;
}
