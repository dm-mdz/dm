/**
 ******************************************************************************
 * @file    proc_plat.c
 * @brief   DM 高级子进程扩展 POSIX 平台实现（macOS / Linux：独立进程组、FD 隔离与整树强杀）。
 ******************************************************************************
 */

#define DM_LOG_MOD "proc_plat"
#include "posix_common.h"
#include <dm/proc_ext.h>
#include <dm.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <libproc.h>
#include <sys/proc.h>
#endif

/* ============================ 常量与内部结构 ============================ */

#define DM__POSIX_NS_PER_MS 1000000ull
#define DM__POSIX_POLL_SLICE_MS 20u
#define DM__POSIX_MAX_KILL_DEPTH 8u
#define DM__POSIX_CHILD_PID_CAP 128
#define DM__POSIX_STDIN_CHUNK_BYTES 65536u

typedef struct dm__posix_proc
{
  pid_t tPid;        /* 子进程 PID（同时是进程组 ID） */
  int iInFd;         /* 父进程持有的 stdin 写端（-1 表示无） */
  int iOutFd;        /* 父进程持有的 stdout 读端（-1 表示已关） */
  bool_t bExited;    /* 是否已完成 waitpid 回收 */
  bool_t bPgidAlive; /* 进程组内是否仍有存活子孙（POSIX 保证组存活期 PGID 不被复用） */
} dm__posix_proc_st;

typedef struct dm__posix_drain_ctx
{
  char *pcOut;
  size_t uSaveCap;
  size_t uOutLen;
  bool_t bTruncated;
} dm__posix_drain_ctx_st;

typedef struct dm__posix_spawn_cfg
{
  const dm_proc_opt_st *pstOpt;
  bool_t bWithStdin;
  bool_t bCaptureStderr;
  bool_t bSearchPath;
  bool_t bInheritEnv;
} dm__posix_spawn_cfg_st;

typedef struct dm__posix_spawn_out
{
  pid_t tPid;
  int iInFd;
  int iOutFd;
  int iErrFd;
} dm__posix_spawn_out_st;

typedef struct dm__posix_io_loop
{
  int iInFd;
  int iOutFd;
  int iErrFd;
  const uint8 *pu8Stdin;
  size_t uStdinLen;
  size_t uStdinOff;
  bool_t bOutEof;
  bool_t bErrEof;
  dm__posix_drain_ctx_st stOut;
  dm__posix_drain_ctx_st stErr;
} dm__posix_io_loop_st;

/* ============================ 通用 POSIX 辅助 ============================ */

#if !defined(F_SETNOSIGPIPE)
static dm_once_t g_stPosixSigpipeOnce = DM_ONCE_INIT;

static void dm__posix_ignore_sigpipe_once(void)
{
  struct sigaction stOld;
  struct sigaction stAct;

  memset(&stOld, 0, sizeof(stOld));
  if ((0 == sigaction(SIGPIPE, NULL, &stOld)) && (SIG_DFL == stOld.sa_handler))
  {
    memset(&stAct, 0, sizeof(stAct));
    stAct.sa_handler = SIG_IGN;
    (void)sigaction(SIGPIPE, &stAct, NULL);
  }
  return;
}
#endif

static void dm__posix_ensure_nosigpipe(dm_in int iFd)
{
#if defined(F_SETNOSIGPIPE)
  if (iFd >= 0)
  {
    (void)fcntl(iFd, F_SETNOSIGPIPE, 1);
  }
#else
  (void)iFd;
  dm_once(&g_stPosixSigpipeOnce, dm__posix_ignore_sigpipe_once);
#endif
  return;
}

static bool_t dm__posix_is_exec_file(dm_in const char *pcPath)
{
  struct stat stSb;

  if (0 != stat(pcPath, &stSb))
  {
    return DM_FALSE;
  }
  if (!S_ISREG(stSb.st_mode))
  {
    return DM_FALSE;
  }
  return (0 == access(pcPath, X_OK)) ? DM_TRUE : DM_FALSE;
}

static int dm__posix_resolve_path(dm_in const char *pcExe, dm_in bool_t bSearchPath,
                                  dm_out char **ppcOwnedOut, dm_out const char **ppcExecOut)
{
  const char *pcPath = NULL;
  const char *pcCur = NULL;
  size_t uExeLen = 0u;

  *ppcOwnedOut = NULL;
  *ppcExecOut = pcExe;
  if ((DM_FALSE == bSearchPath) || (NULL != strchr(pcExe, '/')))
  {
    return DM_OK;
  }

  pcPath = getenv("PATH");
  if (NULL == pcPath)
  {
    pcPath = "/usr/bin:/bin";
  }
  if ('\0' == pcPath[0])
  {
    return DM_NOT_FOUND;
  }

  uExeLen = strlen(pcExe);
  pcCur = pcPath;
  while ('\0' != *pcCur)
  {
    const char *pcEnd = pcCur;
    char cLast = '\0';
    size_t uDirLen = 0u;

    while (('\0' != *pcEnd) && (':' != *pcEnd))
    {
      cLast = *pcEnd;
      pcEnd++;
    }
    uDirLen = (size_t)(pcEnd - pcCur);
    if (uDirLen > 0u)
    {
      size_t uSlash = ('/' == cLast) ? 0u : 1u;
      if ((uDirLen <= (SIZE_MAX - uSlash - 1u)) &&
          ((uDirLen + uSlash + 1u) <= (SIZE_MAX - uExeLen)))
      {
        size_t uNeed = uDirLen + uSlash + uExeLen + 1u;
        char *pcCand = (char *)dm_malloc_tag(uNeed, DM_MEM_TAG_PROC_EXT);
        if (NULL == pcCand)
        {
          return DM_ALLOC;
        }
        memcpy(pcCand, pcCur, uDirLen);
        if (1u == uSlash)
        {
          pcCand[uDirLen] = '/';
        }
        memcpy(pcCand + uDirLen + uSlash, pcExe, uExeLen);
        pcCand[uDirLen + uSlash + uExeLen] = '\0';
        if (DM_TRUE == dm__posix_is_exec_file(pcCand))
        {
          *ppcOwnedOut = pcCand;
          *ppcExecOut = pcCand;
          return DM_OK;
        }
        dm_free_tag(pcCand);
      }
    }
    if ('\0' == *pcEnd)
    {
      break;
    }
    pcCur = pcEnd + 1;
  }
  return DM_NOT_FOUND;
}

static uint64 dm__posix_now_ms(void)
{
  return dm_hrtime() / DM__POSIX_NS_PER_MS;
}

static char **dm__posix_build_argv(dm_in const char *pcExe, dm_in const char *const *ppcArgs)
{
  size_t uCount = 1u;
  size_t uIdx = 0u;
  char **ppcArgv = NULL;

  if (NULL != ppcArgs)
  {
    while (NULL != ppcArgs[uIdx])
    {
      uCount++;
      uIdx++;
    }
  }
  ppcArgv = (char **)dm_calloc_tag(uCount + 1u, sizeof(char *), DM_MEM_TAG_PROC_EXT);
  if (NULL == ppcArgv)
  {
    return NULL;
  }
  ppcArgv[0] = (char *)(uintptr_t)pcExe;
  if (NULL != ppcArgs)
  {
    for (uIdx = 0u; NULL != ppcArgs[uIdx]; uIdx++)
    {
      ppcArgv[uIdx + 1u] = (char *)(uintptr_t)ppcArgs[uIdx];
    }
  }
  ppcArgv[uCount] = NULL;
  return ppcArgv;
}

/* ============================ 进程探测与整树强杀 ============================ */

bool_t dm__plat_proc_is_alive(dm_in int iPid)
{
  if (iPid <= 0)
  {
    return DM_FALSE;
  }
#if defined(__APPLE__)
  {
    struct proc_bsdinfo stBsd;
    int iRet = 0;

    memset(&stBsd, 0, sizeof(stBsd));
    iRet = proc_pidinfo(iPid, PROC_PIDTBSDINFO, 0u, &stBsd, (int)sizeof(stBsd));
    if (iRet > 0)
    {
      return (SZOMB == stBsd.pbi_status) ? DM_FALSE : DM_TRUE;
    }
    if ((0 == kill((pid_t)iPid, 0)) || (EPERM == errno))
    {
      return DM_TRUE;
    }
    return DM_FALSE;
  }
#elif defined(__linux__)
  {
    char acPath[64];
    char acBuf[512];
    int iFd = -1;
    ssize_t lRead = 0;
    const char *pcRparen = NULL;

    (void)snprintf(acPath, sizeof(acPath), "/proc/%d/stat", iPid);
    iFd = open(acPath, O_RDONLY | O_CLOEXEC);
    if (iFd < 0)
    {
      if ((ENOENT == errno) || (ESRCH == errno))
      {
        return DM_FALSE;
      }
      return ((0 == kill((pid_t)iPid, 0)) || (EPERM == errno)) ? DM_TRUE : DM_FALSE;
    }
    lRead = read(iFd, acBuf, sizeof(acBuf) - 1u);
    (void)close(iFd);
    if (lRead <= 0)
    {
      return DM_FALSE;
    }
    acBuf[lRead] = '\0';
    pcRparen = strrchr(acBuf, ')');
    if ((NULL != pcRparen) && (' ' == pcRparen[1]))
    {
      char cState = pcRparen[2];
      if (('Z' == cState) || ('X' == cState))
      {
        return DM_FALSE;
      }
    }
    return DM_TRUE;
  }
#else
  return ((0 == kill((pid_t)iPid, 0)) || (EPERM == errno)) ? DM_TRUE : DM_FALSE;
#endif
}

#if defined(__linux__)
static uint64 dm__linux_boot_time_sec(void)
{
  FILE *pstFp = fopen("/proc/stat", "r");
  char acLine[256];
  uint64 u64Boot = 0u;

  if (NULL == pstFp)
  {
    return 0u;
  }
  while (NULL != fgets(acLine, (int)sizeof(acLine), pstFp))
  {
    if (0 == strncmp(acLine, "btime ", 6u))
    {
      u64Boot = (uint64)strtoull(acLine + 6, NULL, 10);
      break;
    }
  }
  (void)fclose(pstFp);
  return u64Boot;
}
#endif

int dm__plat_proc_start_ms(dm_in int iPid, dm_out uint64 *pu64StartMsOut)
{
#if defined(__APPLE__)
  struct proc_bsdinfo stBsd;
  int iRet = 0;
  uint64 u64Ms = 0u;

  memset(&stBsd, 0, sizeof(stBsd));
  iRet = proc_pidinfo(iPid, PROC_PIDTBSDINFO, 0u, &stBsd, (int)sizeof(stBsd));
  if (iRet <= 0)
  {
    if (EPERM == errno)
    {
      return DM_PERM;
    }
    return DM_NOT_FOUND;
  }
  if (SZOMB == stBsd.pbi_status)
  {
    return DM_NOT_FOUND;
  }
  u64Ms = ((uint64)stBsd.pbi_start_tvsec * 1000ull) + ((uint64)stBsd.pbi_start_tvusec / 1000ull);
  *pu64StartMsOut = (0u == u64Ms) ? 1u : u64Ms;
  return DM_OK;
#elif defined(__linux__)
  char acPath[64];
  char acBuf[1024];
  int iFd = -1;
  ssize_t lRead = 0;
  const char *pcCur = NULL;
  uint32 u32Field = 0u;
  uint64 u64Ticks = 0u;
  long lClkTck = sysconf(_SC_CLK_TCK);
  uint64 u64BootSec = 0u;
  uint64 u64Ms = 0u;

  (void)snprintf(acPath, sizeof(acPath), "/proc/%d/stat", iPid);
  iFd = open(acPath, O_RDONLY | O_CLOEXEC);
  if (iFd < 0)
  {
    return (EACCES == errno) ? DM_PERM : DM_NOT_FOUND;
  }
  lRead = read(iFd, acBuf, sizeof(acBuf) - 1u);
  (void)close(iFd);
  if (lRead <= 0)
  {
    return DM_NOT_FOUND;
  }
  acBuf[lRead] = '\0';
  pcCur = strrchr(acBuf, ')');
  if ((NULL == pcCur) || (' ' != pcCur[1]))
  {
    return DM_IO;
  }
  if (('Z' == pcCur[2]) || ('X' == pcCur[2]))
  {
    return DM_NOT_FOUND;
  }
  pcCur += 2;
  /* 字段 3 是状态字符，starttime 是第 22 字段，需跳过 19 个空白分隔字段 */
  for (u32Field = 3u; u32Field < 22u; u32Field++)
  {
    pcCur = strchr(pcCur, ' ');
    if (NULL == pcCur)
    {
      return DM_IO;
    }
    while (' ' == *pcCur)
    {
      pcCur++;
    }
  }
  u64Ticks = (uint64)strtoull(pcCur, NULL, 10);
  if (lClkTck <= 0)
  {
    lClkTck = 100;
  }
  u64BootSec = dm__linux_boot_time_sec();
  u64Ms = (u64BootSec * 1000ull) + ((u64Ticks * 1000ull) / (uint64)lClkTck);
  *pu64StartMsOut = (0u == u64Ms) ? 1u : u64Ms;
  return DM_OK;
#else
  (void)iPid;
  (void)pu64StartMsOut;
  return DM_UNSUPPORTED;
#endif
}

#if defined(__APPLE__)
static void dm__posix_kill_descendants(dm_in pid_t tPid, dm_in uint32 u32Depth)
{
  pid_t atChildren[DM__POSIX_CHILD_PID_CAP];
  int iBytes = 0;
  int iCount = 0;
  int iIdx = 0;

  if ((u32Depth >= DM__POSIX_MAX_KILL_DEPTH) || (tPid <= 0))
  {
    return;
  }
  iBytes = proc_listchildpids(tPid, atChildren, (int)sizeof(atChildren));
  if (iBytes <= 0)
  {
    return;
  }
  iCount = iBytes / (int)sizeof(pid_t);
  for (iIdx = 0; iIdx < iCount; iIdx++)
  {
    if ((atChildren[iIdx] > 1) && (atChildren[iIdx] != getpid()))
    {
      dm__posix_kill_descendants(atChildren[iIdx], u32Depth + 1u);
      (void)kill(atChildren[iIdx], SIGKILL);
    }
  }
  return;
}
#endif

int dm__plat_proc_kill_tree(dm_in int iPid)
{
  pid_t tPid = (pid_t)iPid;
  pid_t tPgid = -1;
  pid_t tSelfPgid = getpgrp();
  int iGroupRc = -1;
  int iSelfRc = -1;

  if ((tPid <= 1) || (tPid == getpid()))
  {
    return DM_INVALID;
  }
#if defined(__APPLE__)
  dm__posix_kill_descendants(tPid, 0u);
#endif
  tPgid = getpgid(tPid);
  if ((tPgid > 1) && (tPgid != tSelfPgid))
  {
    iGroupRc = kill(-tPgid, SIGKILL);
  }
  iSelfRc = kill(tPid, SIGKILL);
  if ((0 != iGroupRc) && (0 != iSelfRc))
  {
    if (ESRCH == errno)
    {
      return DM_NOT_FOUND;
    }
    return DM_PERM;
  }
  return DM_OK;
}

/* ============================ fork / exec 核心 ============================ */

typedef struct dm__posix_spawn_fds
{
  int iInRead;
  int iOutWrite;
  int iStderrWrite;
  int iErrWrite;
  bool_t bMergeStderr;
} dm__posix_spawn_fds_st;

typedef struct dm__posix_fork_res
{
  int aiInPipe[2];
  int aiOutPipe[2];
  int aiStderrPipe[2];
  int aiErrPipe[2];
  dm__posix_env_st stEnv;
  char **ppcArgv;
  char *pcOwnedExe;
} dm__posix_fork_res_st;

static void dm__posix_fork_res_init(dm_out dm__posix_fork_res_st *pstRes)
{
  memset(pstRes, 0, sizeof(*pstRes));
  pstRes->aiInPipe[0] = -1;
  pstRes->aiInPipe[1] = -1;
  pstRes->aiOutPipe[0] = -1;
  pstRes->aiOutPipe[1] = -1;
  pstRes->aiStderrPipe[0] = -1;
  pstRes->aiStderrPipe[1] = -1;
  pstRes->aiErrPipe[0] = -1;
  pstRes->aiErrPipe[1] = -1;
  return;
}

static void dm__posix_fork_res_free(dm_io dm__posix_fork_res_st *pstRes)
{
  dm__posix_close_fd(&pstRes->aiInPipe[0]);
  dm__posix_close_fd(&pstRes->aiInPipe[1]);
  dm__posix_close_fd(&pstRes->aiOutPipe[0]);
  dm__posix_close_fd(&pstRes->aiOutPipe[1]);
  dm__posix_close_fd(&pstRes->aiStderrPipe[0]);
  dm__posix_close_fd(&pstRes->aiStderrPipe[1]);
  dm__posix_close_fd(&pstRes->aiErrPipe[0]);
  dm__posix_close_fd(&pstRes->aiErrPipe[1]);
  dm__posix_free_env(&pstRes->stEnv);
  if (NULL != pstRes->ppcArgv)
  {
    dm_free_tag((void *)pstRes->ppcArgv);
    pstRes->ppcArgv = NULL;
  }
  if (NULL != pstRes->pcOwnedExe)
  {
    dm_free_tag(pstRes->pcOwnedExe);
    pstRes->pcOwnedExe = NULL;
  }
  return;
}

static void dm__posix_bind_std_fd(dm_in int iSrcFd, dm_in int iTargetFd, dm_in int iNullFlags)
{
  if (iSrcFd >= 0)
  {
    (void)dup2(iSrcFd, iTargetFd);
    dm__posix_clear_cloexec(iTargetFd);
    return;
  }
  {
    int iDevNull = open("/dev/null", iNullFlags);
    if (iDevNull >= 0)
    {
      if (iDevNull != iTargetFd)
      {
        (void)dup2(iDevNull, iTargetFd);
        (void)close(iDevNull);
      }
      dm__posix_clear_cloexec(iTargetFd);
    }
  }
  return;
}

static void dm__posix_child_exec(dm_in const char *pcExecPath, dm_in const char *pcCwd,
                                 dm_in char *const *ppcArgv, dm_in char *const *ppcEnv,
                                 dm_in const dm__posix_spawn_fds_st *pstFds)
{
  dm__posix_spawn_fds_st stLocal = *pstFds;
  int iErr = 0;

  if (setsid() < 0)
  {
    (void)setpgid(0, 0);
  }

  /* 重定向 0/1/2 前先把所有 <= 2 的源描述符迁至 >= 3，避免互相覆盖及 dup2(x,x) 残留 CLOEXEC */
  dm__posix_lift_fd(&stLocal.iInRead);
  dm__posix_lift_fd(&stLocal.iOutWrite);
  dm__posix_lift_fd(&stLocal.iStderrWrite);
  dm__posix_lift_fd(&stLocal.iErrWrite);

  dm__posix_bind_std_fd(stLocal.iInRead, STDIN_FILENO, O_RDWR);
  dm__posix_bind_std_fd(stLocal.iOutWrite, STDOUT_FILENO, O_WRONLY);
  if (DM_TRUE == stLocal.bMergeStderr)
  {
    dm__posix_bind_std_fd(stLocal.iOutWrite, STDERR_FILENO, O_WRONLY);
  }
  else
  {
    dm__posix_bind_std_fd(stLocal.iStderrWrite, STDERR_FILENO, O_WRONLY);
  }

  dm__posix_close_extra_fds(stLocal.iErrWrite);

  if ((NULL != pcCwd) && ('\0' != pcCwd[0]))
  {
    if (0 != chdir(pcCwd))
    {
      iErr = errno;
      if (write(stLocal.iErrWrite, &iErr, sizeof(iErr)) < 0)
      {
        _exit(127);
      }
      _exit(127);
    }
  }

  (void)execve(pcExecPath, ppcArgv, ppcEnv);
  iErr = errno;
  if (write(stLocal.iErrWrite, &iErr, sizeof(iErr)) < 0)
  {
    _exit(127);
  }
  _exit(127);
}

static int dm__posix_setup_fork_pipes(dm_in const dm__posix_spawn_cfg_st *pstCfg,
                                      dm_io dm__posix_fork_res_st *pstRes)
{
  if ((DM_TRUE == pstCfg->bWithStdin) && (DM_OK != dm__posix_pipe_cloexec(pstRes->aiInPipe)))
  {
    return DM_IO;
  }
  if ((DM_OK != dm__posix_pipe_cloexec(pstRes->aiOutPipe)) ||
      (DM_OK != dm__posix_pipe_cloexec(pstRes->aiErrPipe)))
  {
    return DM_IO;
  }
  if ((DM_FALSE == pstCfg->pstOpt->bMergeStderr) && (DM_TRUE == pstCfg->bCaptureStderr))
  {
    if (DM_OK != dm__posix_pipe_cloexec(pstRes->aiStderrPipe))
    {
      return DM_IO;
    }
  }
  return DM_OK;
}

static int dm__posix_fork_common(dm_in const dm__posix_spawn_cfg_st *pstCfg,
                                 dm_out dm__posix_spawn_out_st *pstOut)
{
  static char *s_apcEmptyEnv[1] = {NULL};
  const dm_proc_opt_st *pstOpt = pstCfg->pstOpt;
  dm__posix_fork_res_st stRes;
  const char *pcExecPath = NULL;
  char *const *ppcChildEnv = NULL;
  bool_t bUseInheritEnv = DM_FALSE;
  pid_t tPid = -1;
  int iRc = DM_FAILD;

  dm__posix_fork_res_init(&stRes);
  pstOut->tPid = -1;
  pstOut->iInFd = -1;
  pstOut->iOutFd = -1;
  pstOut->iErrFd = -1;

  iRc = dm__posix_resolve_path(pstOpt->pcExe, pstCfg->bSearchPath, &stRes.pcOwnedExe, &pcExecPath);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  stRes.ppcArgv = dm__posix_build_argv(pcExecPath, pstOpt->ppcArgs);
  if (NULL == stRes.ppcArgv)
  {
    dm__posix_fork_res_free(&stRes);
    return DM_ALLOC;
  }

  bUseInheritEnv =
      ((DM_TRUE == pstCfg->bInheritEnv) && (NULL == pstOpt->ppcEnv)) ? DM_TRUE : DM_FALSE;
  if (DM_TRUE == bUseInheritEnv)
  {
    char **ppcHost = dm__posix_host_environ();
    ppcChildEnv = (NULL != ppcHost) ? ppcHost : s_apcEmptyEnv;
  }
  else
  {
    iRc = dm__posix_build_env(pstOpt->ppcEnv, DM_FALSE, DM_MEM_TAG_PROC_EXT, &stRes.stEnv);
    if (DM_OK != iRc)
    {
      dm__posix_fork_res_free(&stRes);
      return iRc;
    }
    ppcChildEnv = stRes.stEnv.ppcEnv;
  }

  iRc = dm__posix_setup_fork_pipes(pstCfg, &stRes);
  if (DM_OK != iRc)
  {
    dm__posix_fork_res_free(&stRes);
    return iRc;
  }

  tPid = fork();
  if (tPid < 0)
  {
    dm__posix_fork_res_free(&stRes);
    return DM_IO;
  }
  if (0 == tPid)
  {
    dm__posix_spawn_fds_st stFds;
    stFds.iInRead = stRes.aiInPipe[0];
    stFds.iOutWrite = stRes.aiOutPipe[1];
    stFds.iStderrWrite = stRes.aiStderrPipe[1];
    stFds.iErrWrite = stRes.aiErrPipe[1];
    stFds.bMergeStderr = pstOpt->bMergeStderr;
    dm__posix_child_exec(pcExecPath, pstOpt->pcCwd, stRes.ppcArgv, ppcChildEnv, &stFds);
  }

  dm__posix_close_fd(&stRes.aiInPipe[0]);
  dm__posix_close_fd(&stRes.aiOutPipe[1]);
  dm__posix_close_fd(&stRes.aiStderrPipe[1]);
  dm__posix_close_fd(&stRes.aiErrPipe[1]);

  iRc = dm__posix_read_errpipe(stRes.aiErrPipe[0]);
  dm__posix_close_fd(&stRes.aiErrPipe[0]);
  if (DM_OK != iRc)
  {
    dm__posix_wait_blocking(tPid, NULL, NULL);
    dm__posix_fork_res_free(&stRes);
    return iRc;
  }

  if ((DM_OK != dm__posix_set_nonblock(stRes.aiOutPipe[0])) ||
      ((DM_TRUE == pstCfg->bWithStdin) && (DM_OK != dm__posix_set_nonblock(stRes.aiInPipe[1]))) ||
      ((stRes.aiStderrPipe[0] >= 0) && (DM_OK != dm__posix_set_nonblock(stRes.aiStderrPipe[0]))))
  {
    (void)dm__plat_proc_kill_tree((int)tPid);
    dm__posix_wait_blocking(tPid, NULL, NULL);
    dm__posix_fork_res_free(&stRes);
    return DM_IO;
  }
  if (DM_TRUE == pstCfg->bWithStdin)
  {
    dm__posix_ensure_nosigpipe(stRes.aiInPipe[1]);
  }

  pstOut->tPid = tPid;
  pstOut->iOutFd = stRes.aiOutPipe[0];
  pstOut->iInFd = stRes.aiInPipe[1];
  pstOut->iErrFd = stRes.aiStderrPipe[0];
  stRes.aiOutPipe[0] = -1;
  stRes.aiInPipe[1] = -1;
  stRes.aiStderrPipe[0] = -1;
  dm__posix_fork_res_free(&stRes);
  return DM_OK;
}

/* ============================ 短命令隔离执行 ============================ */

static size_t dm__posix_calc_save_cap(dm_in const char *pcBuf, dm_in size_t uCap,
                                      dm_in uint32 u32MaxOutBytes, dm_in bool_t bReserveNul)
{
  size_t uUsable = 0u;

  if ((NULL == pcBuf) || (0u == uCap))
  {
    return 0u;
  }
  uUsable = (DM_TRUE == bReserveNul) ? (uCap - 1u) : uCap;
  return (uUsable < (size_t)u32MaxOutBytes) ? uUsable : (size_t)u32MaxOutBytes;
}

static bool_t dm__posix_drain_fd(dm_in int iFd, dm_io dm__posix_drain_ctx_st *pstCtx,
                                 dm_out bool_t *pbGotBytes)
{
  uint8 au8Chunk[DM_PROC_READ_CHUNK_BYTES];

  *pbGotBytes = DM_FALSE;
  if (iFd < 0)
  {
    return DM_TRUE;
  }
  for (;;)
  {
    ssize_t lN = read(iFd, au8Chunk, sizeof(au8Chunk));
    if (lN > 0)
    {
      size_t uRead = (size_t)lN;
      *pbGotBytes = DM_TRUE;
      if (NULL == pstCtx->pcOut)
      {
        continue;
      }
      if (pstCtx->uOutLen < pstCtx->uSaveCap)
      {
        size_t uAvail = pstCtx->uSaveCap - pstCtx->uOutLen;
        size_t uCopy = (uRead < uAvail) ? uRead : uAvail;
        memcpy(pstCtx->pcOut + pstCtx->uOutLen, au8Chunk, uCopy);
        pstCtx->uOutLen += uCopy;
        if (uRead > uCopy)
        {
          pstCtx->bTruncated = DM_TRUE;
        }
      }
      else
      {
        pstCtx->bTruncated = DM_TRUE;
      }
      continue;
    }
    if (0 == lN)
    {
      return DM_TRUE; /* EOF */
    }
    if (EINTR == errno)
    {
      continue;
    }
    if ((EAGAIN == errno) || (EWOULDBLOCK == errno))
    {
      return DM_FALSE;
    }
    return DM_TRUE;
  }
}

static void dm__posix_stdin_step(dm_io dm__posix_io_loop_st *pstLoop)
{
  size_t uBudget = DM__POSIX_STDIN_CHUNK_BYTES;

  while ((pstLoop->iInFd >= 0) && (NULL != pstLoop->pu8Stdin) &&
         (pstLoop->uStdinOff < pstLoop->uStdinLen) && (uBudget > 0u))
  {
    size_t uRem = pstLoop->uStdinLen - pstLoop->uStdinOff;
    size_t uStep = (uRem < uBudget) ? uRem : uBudget;
    ssize_t lWrote = 0;

    do
    {
      lWrote = write(pstLoop->iInFd, pstLoop->pu8Stdin + pstLoop->uStdinOff, uStep);
    } while ((lWrote < 0) && (EINTR == errno));

    if (lWrote > 0)
    {
      pstLoop->uStdinOff += (size_t)lWrote;
      uBudget -= (size_t)lWrote;
      if (pstLoop->uStdinOff >= pstLoop->uStdinLen)
      {
        dm__posix_close_fd(&pstLoop->iInFd);
      }
      continue;
    }
    if ((lWrote < 0) && ((EAGAIN == errno) || (EWOULDBLOCK == errno)))
    {
      break;
    }
    dm__posix_close_fd(&pstLoop->iInFd);
    break;
  }
  return;
}

static int dm__posix_calc_poll_ms(dm_in uint64 u64Now, dm_in uint64 u64StartMs,
                                  dm_in uint64 u64LastOutMs, dm_in uint32 u32TimeoutMs,
                                  dm_in uint32 u32SilenceMs)
{
  uint64 u64Rem = DM__POSIX_POLL_SLICE_MS;
  uint64 u64Elapsed = u64Now - u64StartMs;

  if (u64Elapsed >= (uint64)u32TimeoutMs)
  {
    return 0;
  }
  if (((uint64)u32TimeoutMs - u64Elapsed) < u64Rem)
  {
    u64Rem = (uint64)u32TimeoutMs - u64Elapsed;
  }
  if (u32SilenceMs > 0u)
  {
    uint64 u64Idle = u64Now - u64LastOutMs;
    if (u64Idle >= (uint64)u32SilenceMs)
    {
      return 0;
    }
    if (((uint64)u32SilenceMs - u64Idle) < u64Rem)
    {
      u64Rem = (uint64)u32SilenceMs - u64Idle;
    }
  }
  return (u64Rem == 0u) ? 1 : (int)u64Rem;
}

static void dm__posix_kill_and_reap(dm_in pid_t tPid, dm_out int *piExitCode, dm_out int *piTermSig)
{
  int iSig = 0;

  (void)dm__plat_proc_kill_tree((int)tPid);
  dm__posix_wait_blocking(tPid, piExitCode, &iSig);
  dm__posix_wait_pgid_gone(tPid);
  if (NULL != piTermSig)
  {
    *piTermSig = (iSig > 0) ? iSig : SIGKILL;
  }
  return;
}

static bool_t dm__posix_poll_io_step(dm_io dm__posix_io_loop_st *pstLoop, dm_in int iPollMs,
                                     dm_out bool_t *pbGotAnyOut)
{
  struct pollfd astPfds[3];
  nfds_t uNfds = 0u;
  int iInIdx = -1;
  bool_t bGotOut = DM_FALSE;
  bool_t bGotErr = DM_FALSE;

  *pbGotAnyOut = DM_FALSE;
  if ((pstLoop->iOutFd >= 0) && (DM_FALSE == pstLoop->bOutEof))
  {
    astPfds[uNfds].fd = pstLoop->iOutFd;
    astPfds[uNfds].events = POLLIN | POLLHUP;
    astPfds[uNfds].revents = 0;
    uNfds++;
  }
  if ((pstLoop->iErrFd >= 0) && (DM_FALSE == pstLoop->bErrEof))
  {
    astPfds[uNfds].fd = pstLoop->iErrFd;
    astPfds[uNfds].events = POLLIN | POLLHUP;
    astPfds[uNfds].revents = 0;
    uNfds++;
  }
  if (pstLoop->iInFd >= 0)
  {
    iInIdx = (int)uNfds;
    astPfds[uNfds].fd = pstLoop->iInFd;
    astPfds[uNfds].events = POLLOUT;
    astPfds[uNfds].revents = 0;
    uNfds++;
  }

  if (iPollMs > 0)
  {
    int iPr = poll((uNfds > 0u) ? astPfds : NULL, uNfds, iPollMs);
    if ((iPr < 0) && (EINTR == errno))
    {
      return DM_FALSE;
    }
  }

  if (iInIdx >= 0)
  {
    uint32 u32Rev = (uint32)(uint16)astPfds[iInIdx].revents;
    uint32 u32ErrMask = (uint32)POLLERR | (uint32)POLLHUP | (uint32)POLLNVAL;

    if (0u != (u32Rev & u32ErrMask))
    {
      dm__posix_close_fd(&pstLoop->iInFd);
    }
    else if (0u != (u32Rev & (uint32)POLLOUT))
    {
      dm__posix_stdin_step(pstLoop);
    }
  }
  if ((pstLoop->iOutFd >= 0) && (DM_FALSE == pstLoop->bOutEof))
  {
    pstLoop->bOutEof = dm__posix_drain_fd(pstLoop->iOutFd, &pstLoop->stOut, &bGotOut);
  }
  if ((pstLoop->iErrFd >= 0) && (DM_FALSE == pstLoop->bErrEof))
  {
    pstLoop->bErrEof = dm__posix_drain_fd(pstLoop->iErrFd, &pstLoop->stErr, &bGotErr);
  }
  *pbGotAnyOut = ((DM_TRUE == bGotOut) || (DM_TRUE == bGotErr)) ? DM_TRUE : DM_FALSE;
  return DM_TRUE;
}

static bool_t dm__posix_try_reap_child(dm_in pid_t tPid, dm_io dm__posix_io_loop_st *pstLoop,
                                       dm_io dm_proc_res_st *pstRes, dm_out int *piTermSig)
{
  siginfo_t stSi;
  bool_t bGotOut = DM_FALSE;
  bool_t bGotErr = DM_FALSE;
  int iTermSig = 0;

  memset(&stSi, 0, sizeof(stSi));
  if ((0 != waitid(P_PID, (id_t)tPid, &stSi, WEXITED | WNOHANG | WNOWAIT)) || (stSi.si_pid != tPid))
  {
    return DM_FALSE;
  }

  /* 此时用 WNOWAIT 锁住根进程 PID 未回收，确保清场孙进程时绝不会发生 PID 复用误杀 */
  dm__posix_close_fd(&pstLoop->iInFd);
  if ((pstLoop->iOutFd >= 0) && (DM_FALSE == pstLoop->bOutEof))
  {
    pstLoop->bOutEof = dm__posix_drain_fd(pstLoop->iOutFd, &pstLoop->stOut, &bGotOut);
  }
  if ((pstLoop->iErrFd >= 0) && (DM_FALSE == pstLoop->bErrEof))
  {
    pstLoop->bErrEof = dm__posix_drain_fd(pstLoop->iErrFd, &pstLoop->stErr, &bGotErr);
  }
  if (((DM_FALSE == pstLoop->bOutEof) || (DM_FALSE == pstLoop->bErrEof)) && (tPid > 1))
  {
    (void)kill(-tPid, SIGKILL);
    pstRes->bGrandchildReaped = DM_TRUE;
  }
  dm__posix_wait_blocking(tPid, &pstRes->iExitCode, &iTermSig);
  if (NULL != piTermSig)
  {
    *piTermSig = (iTermSig > 0) ? iTermSig : 0;
  }
  if (DM_TRUE == pstRes->bGrandchildReaped)
  {
    dm__posix_wait_pgid_gone(tPid);
  }
  return DM_TRUE;
}

static void dm__posix_finalize_io(dm_io dm_proc_io_st *pstIo,
                                  dm_in const dm__posix_io_loop_st *pstLoop, dm_in int iTermSig,
                                  dm_io dm_proc_res_st *pstRes)
{
  pstRes->bTruncated =
      ((DM_TRUE == pstLoop->stOut.bTruncated) || (DM_TRUE == pstLoop->stErr.bTruncated)) ? DM_TRUE
                                                                                         : DM_FALSE;
  if (NULL == pstIo)
  {
    return;
  }
  if (NULL != pstIo->puOutLen)
  {
    *pstIo->puOutLen = pstLoop->stOut.uOutLen;
  }
  if ((NULL != pstIo->pcOut) && (pstLoop->stOut.uOutLen < pstIo->uOutCap))
  {
    pstIo->pcOut[pstLoop->stOut.uOutLen] = '\0';
  }
  if (NULL != pstIo->puErrLen)
  {
    *pstIo->puErrLen = pstLoop->stErr.uOutLen;
  }
  if ((NULL != pstIo->pcErr) && (pstLoop->stErr.uOutLen < pstIo->uErrCap))
  {
    pstIo->pcErr[pstLoop->stErr.uOutLen] = '\0';
  }
  if (NULL != pstIo->piTermSignal)
  {
    *pstIo->piTermSignal = iTermSig;
  }
  return;
}

int dm__plat_proc_run_isolated_ex(dm_in const dm_proc_run_ex_st *pstEx, dm_io dm_proc_io_st *pstIo,
                                  dm_in bool_t bReserveNul, dm_out dm_proc_res_st *pstRes)
{
  const dm_proc_opt_st *pstOpt = pstEx->pstOpt;
  dm__posix_spawn_cfg_st stCfg;
  dm__posix_spawn_out_st stSpawn;
  dm__posix_io_loop_st stLoop;
  uint64 u64StartMs = 0u;
  uint64 u64LastOutMs = 0u;
  int iRc = DM_FAILD;
  int iRetRc = DM_OK;
  int iTermSig = 0;

  memset(&stCfg, 0, sizeof(stCfg));
  memset(&stSpawn, 0, sizeof(stSpawn));
  memset(&stLoop, 0, sizeof(stLoop));

  stCfg.pstOpt = pstOpt;
  stCfg.bWithStdin = ((NULL != pstEx->pvStdin) && (pstEx->uStdinLen > 0u)) ? DM_TRUE : DM_FALSE;
  stCfg.bCaptureStderr = ((DM_FALSE == pstOpt->bMergeStderr) && (NULL != pstIo) &&
                          (NULL != pstIo->pcErr) && (pstIo->uErrCap > 0u))
                             ? DM_TRUE
                             : DM_FALSE;
  stCfg.bSearchPath = pstEx->bSearchPath;
  stCfg.bInheritEnv = pstEx->bInheritEnv;

  if (NULL != pstIo)
  {
    if (NULL != pstIo->piTermSignal)
    {
      *pstIo->piTermSignal = 0;
    }
    stLoop.stOut.pcOut = pstIo->pcOut;
    stLoop.stOut.uSaveCap =
        dm__posix_calc_save_cap(pstIo->pcOut, pstIo->uOutCap, pstOpt->u32MaxOutBytes, bReserveNul);
    if (DM_TRUE == stCfg.bCaptureStderr)
    {
      stLoop.stErr.pcOut = pstIo->pcErr;
      stLoop.stErr.uSaveCap = dm__posix_calc_save_cap(pstIo->pcErr, pstIo->uErrCap,
                                                      pstOpt->u32MaxOutBytes, bReserveNul);
    }
  }

  iRc = dm__posix_fork_common(&stCfg, &stSpawn);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  stLoop.iInFd = stSpawn.iInFd;
  stLoop.iOutFd = stSpawn.iOutFd;
  stLoop.iErrFd = stSpawn.iErrFd;
  stLoop.pu8Stdin = (const uint8 *)pstEx->pvStdin;
  stLoop.uStdinLen = pstEx->uStdinLen;
  stLoop.bOutEof = (stLoop.iOutFd < 0) ? DM_TRUE : DM_FALSE;
  stLoop.bErrEof = (stLoop.iErrFd < 0) ? DM_TRUE : DM_FALSE;

  u64StartMs = dm__posix_now_ms();
  u64LastOutMs = u64StartMs;

  for (;;)
  {
    uint64 u64Now = dm__posix_now_ms();
    int iPollMs = dm__posix_calc_poll_ms(u64Now, u64StartMs, u64LastOutMs, pstOpt->u32TimeoutMs,
                                         pstOpt->u32SilenceMs);
    bool_t bGotAny = DM_FALSE;

    if (DM_TRUE == dm_proc_cancel_is_set(pstOpt->pstCancel))
    {
      dm__posix_kill_and_reap(stSpawn.tPid, &pstRes->iExitCode, &iTermSig);
      pstRes->bCancelled = DM_TRUE;
      iRetRc = DM_CANCELLED;
      break;
    }
    if (DM_FALSE == dm__posix_poll_io_step(&stLoop, iPollMs, &bGotAny))
    {
      continue;
    }
    if (DM_TRUE == bGotAny)
    {
      u64LastOutMs = dm__posix_now_ms();
    }
    if (DM_TRUE == dm_proc_cancel_is_set(pstOpt->pstCancel))
    {
      dm__posix_kill_and_reap(stSpawn.tPid, &pstRes->iExitCode, &iTermSig);
      pstRes->bCancelled = DM_TRUE;
      iRetRc = DM_CANCELLED;
      break;
    }
    if (DM_TRUE == dm__posix_try_reap_child(stSpawn.tPid, &stLoop, pstRes, &iTermSig))
    {
      break;
    }

    u64Now = dm__posix_now_ms();
    if ((pstOpt->u32SilenceMs > 0u) && ((u64Now - u64LastOutMs) >= (uint64)pstOpt->u32SilenceMs))
    {
      dm__posix_kill_and_reap(stSpawn.tPid, &pstRes->iExitCode, &iTermSig);
      pstRes->bSilenceKilled = DM_TRUE;
      break;
    }
    if ((u64Now - u64StartMs) >= (uint64)pstOpt->u32TimeoutMs)
    {
      dm__posix_kill_and_reap(stSpawn.tPid, &pstRes->iExitCode, &iTermSig);
      pstRes->bTimedOut = DM_TRUE;
      break;
    }
  }

  dm__posix_close_fd(&stLoop.iInFd);
  dm__posix_close_fd(&stLoop.iOutFd);
  dm__posix_close_fd(&stLoop.iErrFd);
  dm__posix_finalize_io(pstIo, &stLoop, iTermSig, pstRes);
  return iRetRc;
}

/* ============================ 异步进程平台接口 ============================ */

int dm__plat_proc_spawn(dm_in const dm_proc_opt_st *pstOpt, dm_out void **ppvHandle,
                        dm_out int *piPidOut)
{
  dm__posix_proc_st *pstH = NULL;
  dm__posix_spawn_cfg_st stCfg;
  dm__posix_spawn_out_st stSpawn;
  int iRc = DM_FAILD;

  pstH = (dm__posix_proc_st *)dm_calloc_tag(1u, sizeof(dm__posix_proc_st), DM_MEM_TAG_PROC_EXT);
  if (NULL == pstH)
  {
    return DM_ALLOC;
  }

  memset(&stCfg, 0, sizeof(stCfg));
  memset(&stSpawn, 0, sizeof(stSpawn));
  stCfg.pstOpt = pstOpt;
  stCfg.bWithStdin = DM_TRUE;
  iRc = dm__posix_fork_common(&stCfg, &stSpawn);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstH);
    return iRc;
  }

  pstH->tPid = stSpawn.tPid;
  pstH->iInFd = stSpawn.iInFd;
  pstH->iOutFd = stSpawn.iOutFd;
  pstH->bExited = DM_FALSE;
  pstH->bPgidAlive = (stSpawn.tPid > 1) ? DM_TRUE : DM_FALSE;

  *ppvHandle = pstH;
  *piPidOut = (int)stSpawn.tPid;
  return DM_OK;
}

int dm__plat_proc_read(dm_io void *pvHandle, dm_out uint8 *pu8Buf, dm_in uint32 u32Cap,
                       dm_out uint32 *pu32ReadOut, dm_out bool_t *pbEofOut)
{
  dm__posix_proc_st *pstH = (dm__posix_proc_st *)pvHandle;

  return dm__posix_fd_read((NULL != pstH) ? pstH->iOutFd : -1, pu8Buf, u32Cap, pu32ReadOut,
                           pbEofOut);
}

int dm__plat_proc_write(dm_io void *pvHandle, dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                        dm_out uint32 *pu32WrittenOut)
{
  dm__posix_proc_st *pstH = (dm__posix_proc_st *)pvHandle;

  return dm__posix_fd_write((NULL != pstH) ? pstH->iInFd : -1, pu8Data, u32Len, pu32WrittenOut);
}

int dm__plat_proc_try_wait(dm_io void *pvHandle, dm_out bool_t *pbExitedOut,
                           dm_out int *piExitCodeOut, dm_out int *piSigOut)
{
  dm__posix_proc_st *pstH = (dm__posix_proc_st *)pvHandle;
  int iStatus = 0;
  pid_t tRet = 0;

  *pbExitedOut = DM_FALSE;
  *piExitCodeOut = 0;
  *piSigOut = 0;
  if (NULL == pstH)
  {
    return DM_INVALID;
  }
  if (DM_TRUE == pstH->bExited)
  {
    *pbExitedOut = DM_TRUE;
    return DM_OK;
  }

  do
  {
    tRet = waitpid(pstH->tPid, &iStatus, WNOHANG);
  } while ((tRet < 0) && (EINTR == errno));

  if (tRet == pstH->tPid)
  {
    pstH->bExited = DM_TRUE;
    if ((pstH->tPid <= 1) || (0 != kill(-pstH->tPid, 0)))
    {
      pstH->bPgidAlive = DM_FALSE;
    }
    *pbExitedOut = DM_TRUE;
    dm__posix_parse_wait_status(iStatus, piExitCodeOut, piSigOut);
    return DM_OK;
  }
  if ((tRet < 0) && (ECHILD == errno))
  {
    pstH->bExited = DM_TRUE;
    if ((pstH->tPid <= 1) || (0 != kill(-pstH->tPid, 0)))
    {
      pstH->bPgidAlive = DM_FALSE;
    }
    *pbExitedOut = DM_TRUE;
    return DM_OK;
  }
  return DM_OK;
}

int dm__plat_proc_term(dm_io void *pvHandle)
{
  dm__posix_proc_st *pstH = (dm__posix_proc_st *)pvHandle;

  if ((NULL == pstH) || (pstH->tPid <= 1))
  {
    return DM_INVALID;
  }
  if (DM_TRUE == pstH->bExited)
  {
    return DM_OK;
  }
  (void)kill(-pstH->tPid, SIGTERM);
  (void)kill(pstH->tPid, SIGTERM);
  return DM_OK;
}

int dm__plat_proc_kill(dm_io void *pvHandle)
{
  dm__posix_proc_st *pstH = (dm__posix_proc_st *)pvHandle;

  if ((NULL == pstH) || (pstH->tPid <= 1))
  {
    return DM_INVALID;
  }
  if (DM_FALSE == pstH->bExited)
  {
    (void)dm__plat_proc_kill_tree((int)pstH->tPid);
    return DM_OK;
  }
  if (DM_TRUE == pstH->bPgidAlive)
  {
    (void)kill(-pstH->tPid, SIGKILL);
    dm__posix_wait_pgid_gone(pstH->tPid);
    pstH->bPgidAlive = DM_FALSE;
  }
  return DM_OK;
}

void dm__plat_proc_close(dm_io void *pvHandle)
{
  dm__posix_proc_st *pstH = (dm__posix_proc_st *)pvHandle;

  if (NULL == pstH)
  {
    return;
  }
  /* 仅当首领尚未回收或进程组仍有存活子孙时清场；组空后置 bPgidAlive=DM_FALSE 严禁再发 kill */
  if ((DM_FALSE == pstH->bExited) && (pstH->tPid > 1))
  {
    (void)dm__plat_proc_kill_tree((int)pstH->tPid);
    dm__posix_wait_blocking(pstH->tPid, NULL, NULL);
    pstH->bExited = DM_TRUE;
    dm__posix_wait_pgid_gone(pstH->tPid);
    pstH->bPgidAlive = DM_FALSE;
  }
  else if ((DM_TRUE == pstH->bPgidAlive) && (pstH->tPid > 1))
  {
    (void)kill(-pstH->tPid, SIGKILL);
    dm__posix_wait_pgid_gone(pstH->tPid);
    pstH->bPgidAlive = DM_FALSE;
  }
  dm__posix_close_fd(&pstH->iInFd);
  dm__posix_close_fd(&pstH->iOutFd);
  dm_free_tag(pstH);
  return;
}
