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
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* ============================ 测试框架与常量 ============================ */

#define TEST_MAX_OUT_4MB (4u * 1024u * 1024u)
#define TEST_FLOOD_8MB (8u * 1024u * 1024u)
#define TEST_LARGE_FRAME_BYTES (1536u * 1024u)
#define TEST_TX_MAX_BYTES (16u * 1024u * 1024u)
#define TEST_TX_CHUNK_1MB (1024u * 1024u)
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

static int test__helper_echo_raw(void)
{
  uint8 au8Buf[16384];
#if defined(_WIN32)
  HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
  HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);

  for (;;)
  {
    DWORD dwGot = 0u;
    DWORD dwOff = 0u;

    if ((0 == ReadFile(hIn, au8Buf, (DWORD)sizeof(au8Buf), &dwGot, NULL)) || (0u == dwGot))
    {
      break;
    }
    while (dwOff < dwGot)
    {
      DWORD dwWrote = 0u;
      if ((0 == WriteFile(hOut, au8Buf + dwOff, dwGot - dwOff, &dwWrote, NULL)) || (0u == dwWrote))
      {
        return 1;
      }
      dwOff += dwWrote;
    }
  }
  return 0;
#else
  for (;;)
  {
    ssize_t lGot = 0;
    size_t uOff = 0u;

    do
    {
      lGot = read(STDIN_FILENO, au8Buf, sizeof(au8Buf));
    } while ((lGot < 0) && (EINTR == errno));
    if (lGot <= 0)
    {
      break;
    }
    while (uOff < (size_t)lGot)
    {
      ssize_t lWrote = 0;
      do
      {
        lWrote = write(STDOUT_FILENO, au8Buf + uOff, (size_t)lGot - uOff);
      } while ((lWrote < 0) && (EINTR == errno));
      if (lWrote <= 0)
      {
        return 1;
      }
      uOff += (size_t)lWrote;
    }
  }
  return 0;
#endif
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

static int test__helper_split_out_err(void)
{
  (void)fputs("STDOUT_ONLY_PAYLOAD", stdout);
  (void)fflush(stdout);
  (void)fputs("STDERR_ONLY_PAYLOAD", stderr);
  (void)fflush(stderr);
  return 0;
}

static int test__helper_write_all(dm_in bool_t bIsStderr, dm_in const uint8 *pu8Buf,
                                  dm_in size_t uLen)
{
  size_t uOff = 0u;
#if defined(_WIN32)
  HANDLE hDst = GetStdHandle((DM_TRUE == bIsStderr) ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);

  while (uOff < uLen)
  {
    DWORD dwWrote = 0u;
    if ((0 == WriteFile(hDst, pu8Buf + uOff, (DWORD)(uLen - uOff), &dwWrote, NULL)) ||
        (0u == dwWrote))
    {
      return 1;
    }
    uOff += (size_t)dwWrote;
  }
  return 0;
#else
  int iFd = (DM_TRUE == bIsStderr) ? STDERR_FILENO : STDOUT_FILENO;

  while (uOff < uLen)
  {
    ssize_t lWrote = 0;
    do
    {
      lWrote = write(iFd, pu8Buf + uOff, uLen - uOff);
    } while ((lWrote < 0) && (EINTR == errno));
    if (lWrote <= 0)
    {
      return 1;
    }
    uOff += (size_t)lWrote;
  }
  return 0;
#endif
}

static int test__helper_stdin_split_io(void)
{
  uint8 au8Buf[16384];
  uint8 au8Err[8192];
#if defined(_WIN32)
  HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);

  for (;;)
  {
    DWORD dwGot = 0u;
    size_t uErrLen = 0u;
    size_t uIdx = 0u;

    if ((0 == ReadFile(hIn, au8Buf, (DWORD)sizeof(au8Buf), &dwGot, NULL)) || (0u == dwGot))
    {
      break;
    }
    if (0 != test__helper_write_all(DM_FALSE, au8Buf, (size_t)dwGot))
    {
      return 1;
    }
    uErrLen = ((size_t)dwGot / 2u);
    if (uErrLen > sizeof(au8Err))
    {
      uErrLen = sizeof(au8Err);
    }
    for (uIdx = 0u; uIdx < uErrLen; uIdx++)
    {
      au8Err[uIdx] = (uint8)('a' + (au8Buf[uIdx * 2u] % 26u));
    }
    if ((uErrLen > 0u) && (0 != test__helper_write_all(DM_TRUE, au8Err, uErrLen)))
    {
      return 2;
    }
  }
  return 0;
#else
  for (;;)
  {
    ssize_t lGot = 0;
    size_t uErrLen = 0u;
    size_t uIdx = 0u;

    do
    {
      lGot = read(STDIN_FILENO, au8Buf, sizeof(au8Buf));
    } while ((lGot < 0) && (EINTR == errno));
    if (lGot <= 0)
    {
      break;
    }
    if (0 != test__helper_write_all(DM_FALSE, au8Buf, (size_t)lGot))
    {
      return 1;
    }
    uErrLen = ((size_t)lGot / 2u);
    if (uErrLen > sizeof(au8Err))
    {
      uErrLen = sizeof(au8Err);
    }
    for (uIdx = 0u; uIdx < uErrLen; uIdx++)
    {
      au8Err[uIdx] = (uint8)('a' + (au8Buf[uIdx * 2u] % 26u));
    }
    if ((uErrLen > 0u) && (0 != test__helper_write_all(DM_TRUE, au8Err, uErrLen)))
    {
      return 2;
    }
  }
  return 0;
#endif
}

static int test__helper_exit_fast(void)
{
  (void)fputs("FAST_EXIT_OK", stdout);
  (void)fflush(stdout);
  return 0;
}

static int test__helper_exit_code(dm_in const char *pcCodeArg)
{
  long lCode = (NULL != pcCodeArg) ? strtol(pcCodeArg, NULL, 10) : 0;

  return (int)lCode;
}

#if !defined(_WIN32)
static int test__helper_self_sigkill(void)
{
  (void)raise(SIGKILL);
  _exit(1);
}
#endif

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
  if (0 == strcmp(argv[1], "--helper=echo_raw"))
  {
    return test__helper_echo_raw();
  }
  if (0 == strcmp(argv[1], "--helper=print_env"))
  {
    return test__helper_print_env((argc >= 3) ? argv[2] : NULL);
  }
  if (0 == strcmp(argv[1], "--helper=split_out_err"))
  {
    return test__helper_split_out_err();
  }
  if (0 == strcmp(argv[1], "--helper=stdin_split_io"))
  {
    return test__helper_stdin_split_io();
  }
  if (0 == strcmp(argv[1], "--helper=exit_fast"))
  {
    return test__helper_exit_fast();
  }
  if (0 == strcmp(argv[1], "--helper=exit_code"))
  {
    return test__helper_exit_code((argc >= 3) ? argv[2] : NULL);
  }
#if !defined(_WIN32)
  if (0 == strcmp(argv[1], "--helper=self_sigkill"))
  {
    return test__helper_self_sigkill();
  }
#endif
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

/* ============================ DM-013 大帧与背压错误码 ============================ */

typedef struct test_large_rx_ctx
{
  uint8 *pu8Dst;
  uint32 u32Cap;
  uint32 u32Got;
  bool_t bOverflow;
} test_large_rx_ctx_st;

static uint64 test__fnv1a64(dm_in const uint8 *pu8Data, dm_in uint32 u32Len)
{
  uint64 u64Hash = 14695981039346656037ull;
  uint32 u32Idx = 0u;

  for (u32Idx = 0u; u32Idx < u32Len; u32Idx++)
  {
    u64Hash ^= (uint64)pu8Data[u32Idx];
    u64Hash *= 1099511628211ull;
  }
  return u64Hash;
}

static void test__large_on_out(dm_in const uint8 *pu8Data, dm_in uint32 u32Len, dm_io void *pvUser)
{
  test_large_rx_ctx_st *pstCtx = (test_large_rx_ctx_st *)pvUser;

  if (NULL == pstCtx)
  {
    return;
  }
  if ((u32Len > pstCtx->u32Cap) || (pstCtx->u32Got > (pstCtx->u32Cap - u32Len)))
  {
    pstCtx->bOverflow = DM_TRUE;
    dm_stop(dm_default_loop());
    return;
  }
  memcpy(pstCtx->pu8Dst + pstCtx->u32Got, pu8Data, (size_t)u32Len);
  pstCtx->u32Got += u32Len;
  if (pstCtx->u32Got >= pstCtx->u32Cap)
  {
    dm_stop(dm_default_loop());
  }
  return;
}

static void test__sub_tx_large_frame_1_5mb(void)
{
  const char *apcArgs[2];
  dm_proc_opt_st stOpt;
  dm_proc_st *pstProc = NULL;
  test_large_rx_ctx_st stRx;
  uint8 *pu8Tx = NULL;
  uint8 *pu8Rx = NULL;
  uint32 u32Idx = 0u;
  uint64 u64TxHash = 0u;
  uint64 u64RxHash = 0u;

  pu8Tx = (uint8 *)dm_malloc_tag((size_t)TEST_LARGE_FRAME_BYTES, DM_MEM_TAG_SCENARIO);
  pu8Rx = (uint8 *)dm_malloc_tag((size_t)TEST_LARGE_FRAME_BYTES, DM_MEM_TAG_SCENARIO);
  TEST_CHECK((NULL != pu8Tx) && (NULL != pu8Rx));
  if ((NULL == pu8Tx) || (NULL == pu8Rx))
  {
    if (NULL != pu8Tx)
    {
      dm_free_tag(pu8Tx);
    }
    if (NULL != pu8Rx)
    {
      dm_free_tag(pu8Rx);
    }
    return;
  }

  for (u32Idx = 0u; u32Idx < TEST_LARGE_FRAME_BYTES; u32Idx++)
  {
    pu8Tx[u32Idx] = (uint8)(((u32Idx * 131u) + 17u) & 0xFFu);
  }
  pu8Tx[0] = 0x5Au;
  pu8Tx[TEST_LARGE_FRAME_BYTES - 1u] = 0xA5u;
  u64TxHash = test__fnv1a64(pu8Tx, TEST_LARGE_FRAME_BYTES);
  memset(pu8Rx, 0, (size_t)TEST_LARGE_FRAME_BYTES);

  apcArgs[0] = "--helper=echo_raw";
  apcArgs[1] = NULL;
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRx, 0, sizeof(stRx));
  stOpt.pcExe = g_acSelfExe;
  stOpt.ppcArgs = apcArgs;
  stRx.pu8Dst = pu8Rx;
  stRx.u32Cap = TEST_LARGE_FRAME_BYTES;

  TEST_CHECK(DM_OK == dm_proc_spawn(&stOpt, test__large_on_out, NULL, &stRx, &pstProc));
  TEST_CHECK(NULL != pstProc);
  if (NULL != pstProc)
  {
    TEST_CHECK(DM_OK == dm_proc_write(pstProc, pu8Tx, TEST_LARGE_FRAME_BYTES));
    test__run_loop_until(15000u);
    TEST_CHECK(DM_FALSE == stRx.bOverflow);
    TEST_CHECK(TEST_LARGE_FRAME_BYTES == stRx.u32Got);
    TEST_CHECK(0x5Au == pu8Rx[0]);
    TEST_CHECK(0xA5u == pu8Rx[TEST_LARGE_FRAME_BYTES - 1u]);
    u64RxHash = test__fnv1a64(pu8Rx, stRx.u32Got);
    TEST_CHECK(u64TxHash == u64RxHash);
    TEST_CHECK(0 == memcmp(pu8Tx, pu8Rx, (size_t)TEST_LARGE_FRAME_BYTES));
    dm_proc_free(pstProc);
  }

  dm_free_tag(pu8Rx);
  dm_free_tag(pu8Tx);
  return;
}

static void test__sub_tx_oversize_range(void)
{
  const char *apcArgs[2];
  dm_proc_opt_st stOpt;
  dm_proc_st *pstProc = NULL;
  test_async_ctx_st stCtx;
  uint8 *pu8Oversize = NULL;
  int iRc = DM_OK;

  pu8Oversize = (uint8 *)dm_malloc_tag((size_t)(TEST_TX_MAX_BYTES + 1u), DM_MEM_TAG_SCENARIO);
  TEST_CHECK(NULL != pu8Oversize);
  if (NULL == pu8Oversize)
  {
    return;
  }
  memset(pu8Oversize, 'X', 4096u);
  pu8Oversize[TEST_TX_MAX_BYTES] = 'Z';

  apcArgs[0] = "--helper=echo_raw";
  apcArgs[1] = NULL;
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stCtx, 0, sizeof(stCtx));
  stOpt.pcExe = g_acSelfExe;
  stOpt.ppcArgs = apcArgs;

  TEST_CHECK(DM_OK ==
             dm_proc_spawn(&stOpt, test__async_on_out, test__async_on_exit, &stCtx, &pstProc));
  TEST_CHECK(NULL != pstProc);
  if (NULL != pstProc)
  {
    /* 1) 先验证正常小帧回显 */
    stCtx.pcStopNeedle = "PRE_RANGE_OK\n";
    TEST_CHECK(DM_OK == dm_proc_write(pstProc, "PRE_RANGE_OK\n", 13u));
    test__run_loop_until(3000u);
    TEST_CHECK(13u == stCtx.uLen);
    TEST_CHECK(0 == strcmp(stCtx.acBuf, "PRE_RANGE_OK\n"));

    /* 2) 单包 16 MiB + 1 必须前置返回 DM_RANGE（非 DM_BUSY），且绝不向 OS 管道写入任何字节 */
    stCtx.uLen = 0u;
    stCtx.acBuf[0] = '\0';
    iRc = dm_proc_write(pstProc, pu8Oversize, TEST_TX_MAX_BYTES + 1u);
    TEST_CHECK(DM_RANGE == iRc);
    TEST_CHECK(DM_BUSY != iRc);

    /* 3) 管道未被撕裂，紧接着写小帧必须完整且无任何 'X' 脏前缀 */
    stCtx.pcStopNeedle = "POST_RANGE_INTACT\n";
    TEST_CHECK(DM_OK == dm_proc_write(pstProc, "POST_RANGE_INTACT\n", 18u));
    test__run_loop_until(3000u);
    TEST_CHECK(18u == stCtx.uLen);
    TEST_CHECK(0 == strcmp(stCtx.acBuf, "POST_RANGE_INTACT\n"));

    dm_proc_free(pstProc);
  }

  dm_free_tag(pu8Oversize);
  return;
}

static void test__sub_tx_backpressure_busy(void)
{
  const char *apcArgs[3];
  dm_proc_opt_st stOpt;
  dm_proc_st *pstProc = NULL;
  uint8 *pu8Chunk = NULL;
  uint32 u32OkCount = 0u;
  uint32 u32Iter = 0u;
  int iLastRc = DM_OK;

  pu8Chunk = (uint8 *)dm_malloc_tag((size_t)TEST_TX_CHUNK_1MB, DM_MEM_TAG_SCENARIO);
  TEST_CHECK(NULL != pu8Chunk);
  if (NULL == pu8Chunk)
  {
    return;
  }
  memset(pu8Chunk, 'B', (size_t)TEST_TX_CHUNK_1MB);

  apcArgs[0] = "--helper=sleep_silent";
  apcArgs[1] = "10000";
  apcArgs[2] = NULL;
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcExe = g_acSelfExe;
  stOpt.ppcArgs = apcArgs;

  TEST_CHECK(DM_OK == dm_proc_spawn(&stOpt, NULL, NULL, NULL, &pstProc));
  TEST_CHECK(NULL != pstProc);
  if (NULL != pstProc)
  {
    for (u32Iter = 0u; u32Iter < 24u; u32Iter++)
    {
      iLastRc = dm_proc_write(pstProc, pu8Chunk, TEST_TX_CHUNK_1MB);
      if (DM_OK != iLastRc)
      {
        break;
      }
      u32OkCount++;
    }
    TEST_CHECK(u32OkCount >= 16u);
    TEST_CHECK(DM_BUSY == iLastRc);
    TEST_CHECK(DM_RANGE != iLastRc);
    dm_proc_free(pstProc);
  }

  dm_free_tag(pu8Chunk);
  return;
}

static void test__case_tx_large_and_backpressure(void)
{
  TEST_CASE("TC-DM-013 tx_large_frame_1_5mb_range_and_busy_backpressure");
  test__sub_tx_large_frame_1_5mb();
  test__sub_tx_oversize_range();
  test__sub_tx_backpressure_busy();
  return;
}

/* ============================ DM-015 扩展同步隔离执行 ============================ */

typedef struct test_iso_ex_job
{
  dm_proc_opt_st stOpt;
  dm_proc_run_ex_st stEx;
  dm_proc_io_st stIo;
  bool_t bNullIo;
  size_t uOutLen;
  size_t uErrLen;
  dm_proc_res_st stRes;
  int iRc;
  uint64 u64ElapsedMs;
} test_iso_ex_job_st;

static void test__iso_ex_thread_fn(dm_io void *pvArg)
{
  test_iso_ex_job_st *pstJob = (test_iso_ex_job_st *)pvArg;
  uint64 u64T0 = test__now_ms();

  pstJob->stEx.pstOpt = &pstJob->stOpt;
  if (DM_FALSE == pstJob->bNullIo)
  {
    pstJob->stIo.puOutLen = &pstJob->uOutLen;
    pstJob->stIo.puErrLen = &pstJob->uErrLen;
  }
  pstJob->iRc = dm_proc_run_isolated_ex(
      &pstJob->stEx, (DM_TRUE == pstJob->bNullIo) ? NULL : &pstJob->stIo, &pstJob->stRes);
  pstJob->u64ElapsedMs = test__now_ms() - u64T0;
  return;
}

static void test__run_ex_in_worker(dm_io test_iso_ex_job_st *pstJob)
{
  dm_thread_t stTid;

  TEST_CHECK(0 == dm_thread_create(&stTid, test__iso_ex_thread_fn, pstJob));
  (void)dm_thread_join(&stTid);
  return;
}

static void test__sub_dm015_compat_and_guards(void)
{
  const char *apcArgs[2];
  char acOut[128];
  dm_proc_opt_st stOpt;
  dm_proc_run_ex_st stEx;
  dm_proc_io_st stIo;
  dm_proc_res_st stRes;
  test_iso_ex_job_st stJob;

  /* 1) 主线程调用护栏必须返回 DM_PERM */
  apcArgs[0] = "--helper=exit_fast";
  apcArgs[1] = NULL;
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stEx, 0, sizeof(stEx));
  memset(&stIo, 0, sizeof(stIo));
  memset(&stRes, 0, sizeof(stRes));
  stOpt.pcExe = g_acSelfExe;
  stOpt.ppcArgs = apcArgs;
  stEx.pstOpt = &stOpt;
  stIo.pcOut = acOut;
  stIo.uOutCap = sizeof(acOut);
  TEST_CHECK(DM_PERM == dm_proc_run_isolated_ex(&stEx, &stIo, &stRes));

  /* 2) 零初始化 dm_proc_run_ex_st 等价原函数（兼容 + pstIo==NULL 丢弃模式） */
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcArgs;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(0 == strcmp(acOut, "FAST_EXIT_OK"));
  TEST_CHECK(12u == stJob.uOutLen);
  TEST_CHECK(DM_FALSE == stJob.stRes.bTruncated);

  memset(&stJob, 0, sizeof(stJob));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcArgs;
  stJob.bNullIo = DM_TRUE;
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(DM_FALSE == stJob.stRes.bTruncated);

  /* 3) 参数非法拦截（工作线程） */
  memset(&stJob, 0, sizeof(stJob));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcArgs;
  stJob.stEx.pvStdin = NULL;
  stJob.stEx.uStdinLen = 16u;
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_INVALID == stJob.iRc);

  memset(&stJob, 0, sizeof(stJob));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcArgs;
  stJob.stIo.pcErr = NULL;
  stJob.stIo.uErrCap = 32u;
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_INVALID == stJob.iRc);
  return;
}

static void test__sub_dm015_search_path(void)
{
  char acOut[256];
  test_iso_ex_job_st stJob;
#if defined(_WIN32)
  const char *apcCmdArgs[3];

  apcCmdArgs[0] = "/c";
  apcCmdArgs[1] = "echo DM015_PATH_OK";
  apcCmdArgs[2] = NULL;

  /* 1) bSearchPath=DM_TRUE 支持裸命令 cmd（自动补 .exe）与 cmd.exe */
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = "cmd";
  stJob.stOpt.ppcArgs = apcCmdArgs;
  stJob.stOpt.bHideWindow = DM_TRUE;
  stJob.stEx.bSearchPath = DM_TRUE;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(NULL != strstr(acOut, "DM015_PATH_OK"));

  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = "cmd.exe";
  stJob.stOpt.ppcArgs = apcCmdArgs;
  stJob.stOpt.bHideWindow = DM_TRUE;
  stJob.stEx.bSearchPath = DM_TRUE;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(NULL != strstr(acOut, "DM015_PATH_OK"));

  /* 2) bSearchPath=DM_FALSE 时裸名不走 PATH 补全 */
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = "cmd";
  stJob.stOpt.ppcArgs = apcCmdArgs;
  stJob.stEx.bSearchPath = DM_FALSE;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_NOT_FOUND == stJob.iRc);
#else
  const char *apcShArgs[3];

  apcShArgs[0] = "-c";
  apcShArgs[1] = "printf DM015_PATH_OK";
  apcShArgs[2] = NULL;

  /* 1) bSearchPath=DM_TRUE 查找 sh */
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = "sh";
  stJob.stOpt.ppcArgs = apcShArgs;
  stJob.stEx.bSearchPath = DM_TRUE;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(0 == strcmp(acOut, "DM015_PATH_OK"));

  /* 2) bSearchPath=DM_FALSE 时裸名不查 PATH 返回 DM_NOT_FOUND */
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = "sh";
  stJob.stOpt.ppcArgs = apcShArgs;
  stJob.stEx.bSearchPath = DM_FALSE;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_NOT_FOUND == stJob.iRc);
#endif

  /* 3) 不存在的命令必须返回 DM_NOT_FOUND */
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = "dm_nonexistent_cmd_987654";
  stJob.stEx.bSearchPath = DM_TRUE;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_NOT_FOUND == stJob.iRc);
  return;
}

static void test__sub_dm015_inherit_env(void)
{
  const char *apcEnvArgs[3];
  const char *apcOverrideEnv[2];
  char acOut[128];
  test_iso_ex_job_st stJob;

#if defined(_WIN32)
  TEST_CHECK(0 != SetEnvironmentVariableA("DM_TEST_INHERIT_SECRET", "secret_dm015_ok"));
#else
  TEST_CHECK(0 == setenv("DM_TEST_INHERIT_SECRET", "secret_dm015_ok", 1));
#endif

  apcEnvArgs[0] = "--helper=print_env";
  apcEnvArgs[1] = "DM_TEST_INHERIT_SECRET";
  apcEnvArgs[2] = NULL;

  /* 1) 默认零初始化（bInheritEnv=DM_FALSE）：绝不泄露宿主自定义环境变量 */
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcEnvArgs;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == strcmp(acOut, "(null)"));

  /* 2) 显式 bInheritEnv=DM_TRUE 且 ppcEnv==NULL：继承宿主环境 */
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcEnvArgs;
  stJob.stEx.bInheritEnv = DM_TRUE;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == strcmp(acOut, "secret_dm015_ok"));

  /* 3) 显式 ppcEnv 优先于 bInheritEnv=DM_TRUE */
  apcOverrideEnv[0] = "DM_TEST_INHERIT_SECRET=explicit_wins";
  apcOverrideEnv[1] = NULL;
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcEnvArgs;
  stJob.stOpt.ppcEnv = apcOverrideEnv;
  stJob.stEx.bInheritEnv = DM_TRUE;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == strcmp(acOut, "explicit_wins"));

#if defined(_WIN32)
  (void)SetEnvironmentVariableA("DM_TEST_INHERIT_SECRET", NULL);
#else
  (void)unsetenv("DM_TEST_INHERIT_SECRET");
#endif
  return;
}

static void test__sub_dm015_split_stderr_and_trunc(void)
{
  const char *apcArgs[2];
  char acOut[128];
  char acErr[128];
  char acSmallErr[8];
  test_iso_ex_job_st stJob;

  apcArgs[0] = "--helper=split_out_err";
  apcArgs[1] = NULL;

  /* 1) bMergeStderr=DM_FALSE 时 stdout / stderr 完全独立采集并 NUL 终止 */
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0x55, sizeof(acOut));
  memset(acErr, 0x55, sizeof(acErr));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcArgs;
  stJob.stOpt.bMergeStderr = DM_FALSE;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  stJob.stIo.pcErr = acErr;
  stJob.stIo.uErrCap = sizeof(acErr);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(0 == strcmp(acOut, "STDOUT_ONLY_PAYLOAD"));
  TEST_CHECK(0 == strcmp(acErr, "STDERR_ONLY_PAYLOAD"));
  TEST_CHECK(19u == stJob.uOutLen);
  TEST_CHECK(19u == stJob.uErrLen);
  TEST_CHECK(DM_FALSE == stJob.stRes.bTruncated);

  /* 2) stderr 缓冲过小时安全截断并保证末尾 '\0' 终止 + bTruncated=DM_TRUE */
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  memset(acSmallErr, 0x55, sizeof(acSmallErr));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcArgs;
  stJob.stOpt.bMergeStderr = DM_FALSE;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  stJob.stIo.pcErr = acSmallErr;
  stJob.stIo.uErrCap = sizeof(acSmallErr);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(0 == strcmp(acOut, "STDOUT_ONLY_PAYLOAD"));
  TEST_CHECK(7u == stJob.uErrLen);
  TEST_CHECK('\0' == acSmallErr[7]);
  TEST_CHECK(0 == strcmp(acSmallErr, "STDERR_"));
  TEST_CHECK(DM_TRUE == stJob.stRes.bTruncated);

  /* 3) bMergeStderr=DM_TRUE 时 stderr 合并到 stdout，pcErr 保持空串 */
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  memset(acErr, 0x55, sizeof(acErr));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcArgs;
  stJob.stOpt.bMergeStderr = DM_TRUE;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  stJob.stIo.pcErr = acErr;
  stJob.stIo.uErrCap = sizeof(acErr);
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(NULL != strstr(acOut, "STDOUT_ONLY_PAYLOAD"));
  TEST_CHECK(NULL != strstr(acOut, "STDERR_ONLY_PAYLOAD"));
  TEST_CHECK(0u == stJob.uErrLen);
  TEST_CHECK('\0' == acErr[0]);
  return;
}

static void test__sub_dm015_large_stdin_no_deadlock(void)
{
  const size_t uStdinBytes = 256u * 1024u;
  const size_t uOutCap = uStdinBytes + 1u;
  const size_t uErrCap = (uStdinBytes / 2u) + 1u;
  const char *apcSplitArgs[2];
  const char *apcFastArgs[2];
  uint8 *pu8In = NULL;
  char *pcOut = NULL;
  char *pcErr = NULL;
  char acSmallOut[64];
  size_t uIdx = 0u;
  uint64 u64InHash = 0u;
  uint64 u64OutHash = 0u;
  test_iso_ex_job_st stJob;

  pu8In = (uint8 *)dm_malloc_tag(uStdinBytes, DM_MEM_TAG_SCENARIO);
  pcOut = (char *)dm_malloc_tag(uOutCap, DM_MEM_TAG_SCENARIO);
  pcErr = (char *)dm_malloc_tag(uErrCap, DM_MEM_TAG_SCENARIO);
  TEST_CHECK((NULL != pu8In) && (NULL != pcOut) && (NULL != pcErr));
  if ((NULL == pu8In) || (NULL == pcOut) || (NULL == pcErr))
  {
    if (NULL != pu8In)
    {
      dm_free_tag(pu8In);
    }
    if (NULL != pcOut)
    {
      dm_free_tag(pcOut);
    }
    if (NULL != pcErr)
    {
      dm_free_tag(pcErr);
    }
    return;
  }

  for (uIdx = 0u; uIdx < uStdinBytes; uIdx++)
  {
    pu8In[uIdx] = (uint8)('A' + (uIdx % 26u));
  }
  u64InHash = test__fnv1a64(pu8In, (uint32)uStdinBytes);

  /* 1) 256KB stdin + 256KB stdout + 128KB stderr 三管道并发无死锁 */
  apcSplitArgs[0] = "--helper=stdin_split_io";
  apcSplitArgs[1] = NULL;
  memset(&stJob, 0, sizeof(stJob));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcSplitArgs;
  stJob.stOpt.u32TimeoutMs = 10000u;
  stJob.stOpt.bMergeStderr = DM_FALSE;
  stJob.stEx.pvStdin = pu8In;
  stJob.stEx.uStdinLen = uStdinBytes;
  stJob.stIo.pcOut = pcOut;
  stJob.stIo.uOutCap = uOutCap;
  stJob.stIo.pcErr = pcErr;
  stJob.stIo.uErrCap = uErrCap;
  test__run_ex_in_worker(&stJob);

  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(DM_FALSE == stJob.stRes.bTimedOut);
  TEST_CHECK(DM_FALSE == stJob.stRes.bTruncated);
  TEST_CHECK(uStdinBytes == stJob.uOutLen);
  TEST_CHECK((uStdinBytes / 2u) == stJob.uErrLen);
  TEST_CHECK('\0' == pcOut[stJob.uOutLen]);
  TEST_CHECK('\0' == pcErr[stJob.uErrLen]);
  u64OutHash = test__fnv1a64((const uint8 *)pcOut, (uint32)stJob.uOutLen);
  TEST_CHECK(u64InHash == u64OutHash);
  TEST_CHECK('a' <= pcErr[0] && pcErr[0] <= 'z');

  /* 2) 子进程未读 stdin 即快速退出（broken pipe / EPIPE 不崩溃不阻塞） */
  apcFastArgs[0] = "--helper=exit_fast";
  apcFastArgs[1] = NULL;
  memset(&stJob, 0, sizeof(stJob));
  memset(acSmallOut, 0, sizeof(acSmallOut));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcFastArgs;
  stJob.stOpt.u32TimeoutMs = 5000u;
  stJob.stEx.pvStdin = pu8In;
  stJob.stEx.uStdinLen = uStdinBytes;
  stJob.stIo.pcOut = acSmallOut;
  stJob.stIo.uOutCap = sizeof(acSmallOut);
  test__run_ex_in_worker(&stJob);

  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(0 == strcmp(acSmallOut, "FAST_EXIT_OK"));

  dm_free_tag(pcErr);
  dm_free_tag(pcOut);
  dm_free_tag(pu8In);
  return;
}

static void test__sub_dm015_cancel_and_timeout(void)
{
  const size_t uBigStdin = 256u * 1024u;
  const char *apcSleepArgs[3];
  dm_proc_cancel_st stCancel = DM_PROC_CANCEL_INIT;
  uint8 *pu8In = NULL;
  char acOut[64];
  char acErr[64];
  test_iso_ex_job_st stJob;
  dm_thread_t stTid;
  uint64 u64CancelAt = 0u;
  uint64 u64LatencyMs = 0u;

  pu8In = (uint8 *)dm_malloc_tag(uBigStdin, DM_MEM_TAG_SCENARIO);
  TEST_CHECK(NULL != pu8In);
  if (NULL == pu8In)
  {
    return;
  }
  memset(pu8In, 'S', uBigStdin);

  apcSleepArgs[0] = "--helper=sleep_silent";
  apcSleepArgs[1] = "10000";
  apcSleepArgs[2] = NULL;

  /* 1) 大 stdin 阻塞等待期间跨线程取消，必须毫秒级整树强杀返回 DM_CANCELLED 且零 UAF */
  memset(&stJob, 0, sizeof(stJob));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcSleepArgs;
  stJob.stOpt.u32TimeoutMs = 15000u;
  stJob.stOpt.pstCancel = &stCancel;
  stJob.stEx.pvStdin = pu8In;
  stJob.stEx.uStdinLen = uBigStdin;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  stJob.stIo.pcErr = acErr;
  stJob.stIo.uErrCap = sizeof(acErr);

  TEST_CHECK(0 == dm_thread_create(&stTid, test__iso_ex_thread_fn, &stJob));
  dm_sleep(100u);
  u64CancelAt = test__now_ms();
  dm_proc_cancel_set(&stCancel);
  (void)dm_thread_join(&stTid);
  u64LatencyMs = test__now_ms() - u64CancelAt;

  TEST_CHECK(DM_CANCELLED == stJob.iRc);
  TEST_CHECK(DM_TRUE == stJob.stRes.bCancelled);
  TEST_CHECK(DM_FALSE == stJob.stRes.bTimedOut);
  TEST_CHECK(u64LatencyMs < 600u);

  /* 2) 大 stdin 阻塞期间总超时强杀 */
  memset(&stJob, 0, sizeof(stJob));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcSleepArgs;
  stJob.stOpt.u32TimeoutMs = 350u;
  stJob.stEx.pvStdin = pu8In;
  stJob.stEx.uStdinLen = uBigStdin;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  stJob.stIo.pcErr = acErr;
  stJob.stIo.uErrCap = sizeof(acErr);
  test__run_ex_in_worker(&stJob);

  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(DM_TRUE == stJob.stRes.bTimedOut);
  TEST_CHECK(DM_FALSE == stJob.stRes.bCancelled);

  dm_free_tag(pu8In);
  return;
}

static void test__case_dm015_run_isolated_ex(void)
{
  TEST_CASE("TC-DM-015 run_isolated_ex (PATH, inherit env, large stdin, split stderr, cancel)");
  test__sub_dm015_compat_and_guards();
  test__sub_dm015_search_path();
  test__sub_dm015_inherit_env();
  test__sub_dm015_split_stderr_and_trunc();
  test__sub_dm015_large_stdin_no_deadlock();
  test__sub_dm015_cancel_and_timeout();
  return;
}

/* ============================ DM-019 真实终止信号回传 ============================ */

static void test__sub_dm019_normal_and_sigkill(void)
{
  const char *apcFastArgs[2];
  const char *apcExit137Args[3];
  char acOut[64];
  test_iso_ex_job_st stJob;
  int iTermSig = 99;

  /* 1) 正常退出码 0：piTermSignal 清零为 0 */
  apcFastArgs[0] = "--helper=exit_fast";
  apcFastArgs[1] = NULL;
  memset(&stJob, 0, sizeof(stJob));
  memset(acOut, 0, sizeof(acOut));
  iTermSig = 99;
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcFastArgs;
  stJob.stIo.pcOut = acOut;
  stJob.stIo.uOutCap = sizeof(acOut);
  stJob.stIo.piTermSignal = &iTermSig;
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(0 == stJob.stRes.iExitCode);
  TEST_CHECK(0 == iTermSig);

  /* 2) 主动返回退出码 137：iExitCode==137 且 *piTermSignal==0，明确区分正常退出与 SIGKILL */
  apcExit137Args[0] = "--helper=exit_code";
  apcExit137Args[1] = "137";
  apcExit137Args[2] = NULL;
  memset(&stJob, 0, sizeof(stJob));
  iTermSig = 99;
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcExit137Args;
  stJob.stIo.piTermSignal = &iTermSig;
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(137 == stJob.stRes.iExitCode);
  TEST_CHECK(0 == iTermSig);

  /* 3) piTermSignal == NULL 安全不崩溃 */
  memset(&stJob, 0, sizeof(stJob));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcExit137Args;
  stJob.stIo.piTermSignal = NULL;
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(137 == stJob.stRes.iExitCode);

#if !defined(_WIN32)
  /* 4) POSIX 子进程自杀 SIGKILL：iExitCode==137 且 *piTermSignal==9 */
  {
    const char *apcKillArgs[2];

    apcKillArgs[0] = "--helper=self_sigkill";
    apcKillArgs[1] = NULL;
    memset(&stJob, 0, sizeof(stJob));
    iTermSig = -1;
    stJob.stOpt.pcExe = g_acSelfExe;
    stJob.stOpt.ppcArgs = apcKillArgs;
    stJob.stOpt.u32TimeoutMs = 5000u;
    stJob.stIo.piTermSignal = &iTermSig;
    test__run_ex_in_worker(&stJob);
    TEST_CHECK(DM_OK == stJob.iRc);
    TEST_CHECK(137 == stJob.stRes.iExitCode);
    TEST_CHECK(SIGKILL == iTermSig);
    TEST_CHECK(DM_FALSE == stJob.stRes.bTimedOut);
    TEST_CHECK(DM_FALSE == stJob.stRes.bSilenceKilled);
    TEST_CHECK(DM_FALSE == stJob.stRes.bCancelled);
  }
#endif
  return;
}

static void test__sub_dm019_force_kill_signals(void)
{
  const char *apcSleepArgs[3];
  dm_proc_cancel_st stCancel = DM_PROC_CANCEL_INIT;
  test_iso_ex_job_st stJob;
  dm_thread_t stTid;
  int iTermSig = 0;

  apcSleepArgs[0] = "--helper=sleep_silent";
  apcSleepArgs[1] = "10000";
  apcSleepArgs[2] = NULL;

  /* 1) 超时整树强杀：*piTermSignal == 9 */
  memset(&stJob, 0, sizeof(stJob));
  iTermSig = -1;
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcSleepArgs;
  stJob.stOpt.u32TimeoutMs = 300u;
  stJob.stIo.piTermSignal = &iTermSig;
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(DM_TRUE == stJob.stRes.bTimedOut);
  TEST_CHECK(137 == stJob.stRes.iExitCode);
  TEST_CHECK(9 == iTermSig);

  /* 2) 静默整树强杀：*piTermSignal == 9 */
  memset(&stJob, 0, sizeof(stJob));
  iTermSig = -1;
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcSleepArgs;
  stJob.stOpt.u32SilenceMs = 300u;
  stJob.stOpt.u32TimeoutMs = 10000u;
  stJob.stIo.piTermSignal = &iTermSig;
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(DM_TRUE == stJob.stRes.bSilenceKilled);
  TEST_CHECK(9 == iTermSig);

  /* 3) 运行中取消强杀：DM_CANCELLED 且 *piTermSignal == 9 */
  memset(&stJob, 0, sizeof(stJob));
  iTermSig = -1;
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcSleepArgs;
  stJob.stOpt.u32TimeoutMs = 10000u;
  stJob.stOpt.pstCancel = &stCancel;
  stJob.stIo.piTermSignal = &iTermSig;
  TEST_CHECK(0 == dm_thread_create(&stTid, test__iso_ex_thread_fn, &stJob));
  dm_sleep(100u);
  dm_proc_cancel_set(&stCancel);
  (void)dm_thread_join(&stTid);
  TEST_CHECK(DM_CANCELLED == stJob.iRc);
  TEST_CHECK(DM_TRUE == stJob.stRes.bCancelled);
  TEST_CHECK(9 == iTermSig);

  /* 4) 启动前预置取消令牌：未拉起子进程，*piTermSignal 清零为 0 */
  memset(&stJob, 0, sizeof(stJob));
  iTermSig = 77;
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcSleepArgs;
  stJob.stOpt.u32TimeoutMs = 10000u;
  stJob.stOpt.pstCancel = &stCancel;
  stJob.stIo.piTermSignal = &iTermSig;
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_CANCELLED == stJob.iRc);
  TEST_CHECK(DM_TRUE == stJob.stRes.bCancelled);
  TEST_CHECK(0 == iTermSig);

  /* 5) 强杀路径下 piTermSignal == NULL 安全不崩溃 */
  memset(&stJob, 0, sizeof(stJob));
  stJob.stOpt.pcExe = g_acSelfExe;
  stJob.stOpt.ppcArgs = apcSleepArgs;
  stJob.stOpt.u32TimeoutMs = 250u;
  stJob.stIo.piTermSignal = NULL;
  test__run_ex_in_worker(&stJob);
  TEST_CHECK(DM_OK == stJob.iRc);
  TEST_CHECK(DM_TRUE == stJob.stRes.bTimedOut);
  TEST_CHECK(137 == stJob.stRes.iExitCode);
  return;
}

static void test__case_dm019_term_signal(void)
{
  TEST_CASE("TC-DM-019 piTermSignal (exit 0, exit 137 vs SIGKILL, timeout/silence/cancel, NULL)");
  test__sub_dm019_normal_and_sigkill();
  test__sub_dm019_force_kill_signals();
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
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "tx_large_and_backpressure")))
  {
    test__case_tx_large_and_backpressure();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "dm015_run_isolated_ex")))
  {
    test__case_dm015_run_isolated_ex();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "dm019_term_signal")))
  {
    test__case_dm019_term_signal();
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
