/**
 ******************************************************************************
 * @file    proc_plat.c
 * @brief   DM 高级子进程扩展 Win32 平台实现（CREATE_NO_WINDOW、句柄白名单、JobObject 整树强杀）。
 ******************************************************************************
 */

#if defined(_WIN32)

#define DM_LOG_MOD "proc_plat"
#include "win_common.h"
#include <dm/proc_ext.h>
#include <dm.h>
#include <dm/log.h>
#include <dm/mem.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>

#include <stdio.h>
#include <string.h>
#include <wchar.h>

/* ============================ 常量与内部结构 ============================ */

#define DM__WIN_NS_PER_MS 1000000ull
#define DM__WIN_FILETIME_EPOCH_DIFF 116444736000000000ull
#define DM__WIN_POLL_SLICE_MS 10u
#define DM__WIN_MAX_KILL_DEPTH 8u
#define DM__WIN_KILL_TERM_SIGNAL 9

typedef struct dm__win_proc
{
  HANDLE hProc;
  HANDLE hJob;
  HANDLE hOutRead;
  HANDLE hErrRead;
  dm__win_tx_st stTx;
  DWORD dwPid;
  bool_t bExited;
} dm__win_proc_st;

typedef struct dm__win_drain_ctx
{
  char *pcOut;
  size_t uSaveCap;
  size_t uOutLen;
  bool_t bTruncated;
} dm__win_drain_ctx_st;

typedef struct dm__win_spawn_cfg
{
  const dm_proc_opt_st *pstOpt;
  bool_t bWithStdin;
  bool_t bCaptureStderr;
  bool_t bSearchPath;
  bool_t bInheritEnv;
} dm__win_spawn_cfg_st;

typedef struct dm__win_stdin_pump
{
  HANDLE hInWrite;
  HANDLE hEv;
  OVERLAPPED stOv;
  const uint8 *pu8Data;
  size_t uLen;
  size_t uOff;
  bool_t bPending;
  bool_t bClosed;
} dm__win_stdin_pump_st;

/* ============================ 通用 Win32 辅助 ============================ */

static uint64 dm__win_now_ms(void)
{
  return dm_hrtime() / DM__WIN_NS_PER_MS;
}

static bool_t dm__win_has_path_sep(dm_in const char *pcPath)
{
  size_t uIdx = 0u;

  for (uIdx = 0u; '\0' != pcPath[uIdx]; uIdx++)
  {
    if (('\\' == pcPath[uIdx]) || ('/' == pcPath[uIdx]) || (':' == pcPath[uIdx]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int dm__win_resolve_exe(dm_in const char *pcExe, dm_in bool_t bSearchPath,
                               dm_out wchar_t **ppwExeOut)
{
  wchar_t *pwRaw = NULL;
  wchar_t *pwRes = NULL;
  DWORD dwNeed = 0u;
  DWORD dwGot = 0u;
  DWORD dwAttr = INVALID_FILE_ATTRIBUTES;

  *ppwExeOut = NULL;
  pwRaw = dm__win_utf8_to_wide(pcExe, DM_MEM_TAG_PROC_EXT);
  if (NULL == pwRaw)
  {
    return DM_INVALID;
  }
  if ((DM_FALSE == bSearchPath) || (DM_TRUE == dm__win_has_path_sep(pcExe)))
  {
    *ppwExeOut = pwRaw;
    return DM_OK;
  }

  dwNeed = SearchPathW(NULL, pwRaw, L".exe", 0u, NULL, NULL);
  if (0u == dwNeed)
  {
    dm_free_tag(pwRaw);
    return DM_NOT_FOUND;
  }
  pwRes = (wchar_t *)dm_malloc_tag(((size_t)dwNeed + 1u) * sizeof(wchar_t), DM_MEM_TAG_PROC_EXT);
  if (NULL == pwRes)
  {
    dm_free_tag(pwRaw);
    return DM_ALLOC;
  }
  dwGot = SearchPathW(NULL, pwRaw, L".exe", dwNeed + 1u, pwRes, NULL);
  dm_free_tag(pwRaw);
  if ((0u == dwGot) || (dwGot > dwNeed))
  {
    dm_free_tag(pwRes);
    return DM_NOT_FOUND;
  }
  dwAttr = GetFileAttributesW(pwRes);
  if ((INVALID_FILE_ATTRIBUTES == dwAttr) || (0u != (dwAttr & FILE_ATTRIBUTE_DIRECTORY)))
  {
    dm_free_tag(pwRes);
    return DM_NOT_FOUND;
  }
  *ppwExeOut = pwRes;
  return DM_OK;
}

/* ============================ 进程拉起（白名单隔离 + Job） ============================ */

typedef struct dm__win_pipes
{
  HANDLE hInRead;
  HANDLE hInWrite;
  HANDLE hOutRead;
  HANDLE hOutWrite;
  HANDLE hErrRead;
  HANDLE hErrWrite;
} dm__win_pipes_st;

typedef struct dm__win_launch_ctx
{
  const wchar_t *pwExe;
  wchar_t *pwCmd;
  wchar_t *pwEnv;
  const wchar_t *pwCwd;
  DWORD dwFlags;
  const dm__win_pipes_st *pstPipes;
  HANDLE ahAllow[3];
  DWORD dwAllowCnt;
} dm__win_launch_ctx_st;

typedef struct dm__win_spawn_res
{
  dm__win_pipes_st stPipes;
  wchar_t *pwExe;
  wchar_t *pwCmd;
  wchar_t *pwCwd;
  wchar_t *pwEnv;
  size_t uEnvBytes;
} dm__win_spawn_res_st;

static void dm__win_pipes_close_all(dm_io dm__win_pipes_st *pstP)
{
  if ((NULL != pstP->hErrWrite) && (pstP->hErrWrite != pstP->hOutWrite))
  {
    dm__win_close_handle(&pstP->hErrWrite);
  }
  pstP->hErrWrite = NULL;
  dm__win_close_handle(&pstP->hInRead);
  dm__win_close_handle(&pstP->hInWrite);
  dm__win_close_handle(&pstP->hOutRead);
  dm__win_close_handle(&pstP->hOutWrite);
  dm__win_close_handle(&pstP->hErrRead);
  return;
}

static void dm__win_spawn_res_free(dm_io dm__win_spawn_res_st *pstRes)
{
  if (NULL != pstRes->pwEnv)
  {
    dm_mem_zeroize(pstRes->pwEnv, pstRes->uEnvBytes);
    dm_free_tag(pstRes->pwEnv);
    pstRes->pwEnv = NULL;
  }
  if (NULL != pstRes->pwCwd)
  {
    dm_free_tag(pstRes->pwCwd);
    pstRes->pwCwd = NULL;
  }
  if (NULL != pstRes->pwCmd)
  {
    dm_free_tag(pstRes->pwCmd);
    pstRes->pwCmd = NULL;
  }
  if (NULL != pstRes->pwExe)
  {
    dm_free_tag(pstRes->pwExe);
    pstRes->pwExe = NULL;
  }
  dm__win_pipes_close_all(&pstRes->stPipes);
  return;
}

static int dm__win_pipes_setup(dm_in const dm__win_spawn_cfg_st *pstCfg,
                               dm_out dm__win_pipes_st *pstP, dm_out HANDLE ahAllow[3],
                               dm_out DWORD *pdwAllowCnt)
{
  SECURITY_ATTRIBUTES stSa;
  DWORD dwCnt = 0u;

  memset(pstP, 0, sizeof(*pstP));
  memset(&stSa, 0, sizeof(stSa));
  stSa.nLength = (DWORD)sizeof(stSa);
  stSa.bInheritHandle = FALSE;

  if (DM_TRUE == pstCfg->bWithStdin)
  {
    if (DM_OK != dm__win_create_overlapped_pipe(&pstP->hInRead, &pstP->hInWrite))
    {
      return DM_IO;
    }
  }
  else
  {
    pstP->hInRead = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &stSa,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (INVALID_HANDLE_VALUE == pstP->hInRead)
    {
      pstP->hInRead = NULL;
      return DM_IO;
    }
  }
  if (0 == CreatePipe(&pstP->hOutRead, &pstP->hOutWrite, &stSa, 0u))
  {
    dm__win_pipes_close_all(pstP);
    return DM_IO;
  }
  if (DM_TRUE == pstCfg->pstOpt->bMergeStderr)
  {
    pstP->hErrWrite = pstP->hOutWrite;
  }
  else if (DM_TRUE == pstCfg->bCaptureStderr)
  {
    if (0 == CreatePipe(&pstP->hErrRead, &pstP->hErrWrite, &stSa, 0u))
    {
      dm__win_pipes_close_all(pstP);
      return DM_IO;
    }
  }
  else
  {
    pstP->hErrWrite = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &stSa,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (INVALID_HANDLE_VALUE == pstP->hErrWrite)
    {
      pstP->hErrWrite = NULL;
      dm__win_pipes_close_all(pstP);
      return DM_IO;
    }
  }

  (void)SetHandleInformation(pstP->hInRead, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
  (void)SetHandleInformation(pstP->hOutWrite, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
  ahAllow[dwCnt++] = pstP->hInRead;
  ahAllow[dwCnt++] = pstP->hOutWrite;
  if (pstP->hErrWrite != pstP->hOutWrite)
  {
    (void)SetHandleInformation(pstP->hErrWrite, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    ahAllow[dwCnt++] = pstP->hErrWrite;
  }
  *pdwAllowCnt = dwCnt;
  return DM_OK;
}

static int dm__win_create_proc_in_job(dm_in const dm__win_launch_ctx_st *pstLaunch,
                                      dm_out dm__win_proc_st *pstOut)
{
  SIZE_T uAttrSize = 0u;
  LPPROC_THREAD_ATTRIBUTE_LIST pAttr = NULL;
  STARTUPINFOEXW stSi;
  PROCESS_INFORMATION stPi;
  HANDLE hJob = NULL;

  memset(&stSi, 0, sizeof(stSi));
  memset(&stPi, 0, sizeof(stPi));
  (void)InitializeProcThreadAttributeList(NULL, 1u, 0u, &uAttrSize);
  pAttr = (LPPROC_THREAD_ATTRIBUTE_LIST)dm_malloc_tag((size_t)uAttrSize, DM_MEM_TAG_PROC_EXT);
  if (NULL == pAttr)
  {
    return DM_ALLOC;
  }
  if (0 == InitializeProcThreadAttributeList(pAttr, 1u, 0u, &uAttrSize))
  {
    dm_free_tag(pAttr);
    return DM_IO;
  }
  if (0 == UpdateProcThreadAttribute(pAttr, 0u, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                     (PVOID)(uintptr_t)pstLaunch->ahAllow,
                                     (SIZE_T)(pstLaunch->dwAllowCnt * sizeof(HANDLE)), NULL, NULL))
  {
    DeleteProcThreadAttributeList(pAttr);
    dm_free_tag(pAttr);
    return DM_IO;
  }

  stSi.StartupInfo.cb = (DWORD)sizeof(stSi);
  stSi.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  stSi.StartupInfo.hStdInput = pstLaunch->pstPipes->hInRead;
  stSi.StartupInfo.hStdOutput = pstLaunch->pstPipes->hOutWrite;
  stSi.StartupInfo.hStdError = pstLaunch->pstPipes->hErrWrite;
  stSi.lpAttributeList = pAttr;

  hJob = dm__win_create_job();
  if (NULL == hJob)
  {
    DeleteProcThreadAttributeList(pAttr);
    dm_free_tag(pAttr);
    return DM_IO;
  }

  if (0 == CreateProcessW(pstLaunch->pwExe, pstLaunch->pwCmd, NULL, NULL, TRUE, pstLaunch->dwFlags,
                          pstLaunch->pwEnv, pstLaunch->pwCwd, &stSi.StartupInfo, &stPi))
  {
    DWORD dwErr = GetLastError();
    DeleteProcThreadAttributeList(pAttr);
    dm_free_tag(pAttr);
    dm__win_close_handle(&hJob);
    return dm__win_map_err(dwErr);
  }
  DeleteProcThreadAttributeList(pAttr);
  dm_free_tag(pAttr);

  if (0 == AssignProcessToJobObject(hJob, stPi.hProcess))
  {
    (void)TerminateProcess(stPi.hProcess, DM__WIN_KILL_EXIT_CODE);
    (void)CloseHandle(stPi.hThread);
    (void)CloseHandle(stPi.hProcess);
    dm__win_close_handle(&hJob);
    return DM_IO;
  }
  (void)ResumeThread(stPi.hThread);
  (void)CloseHandle(stPi.hThread);

  pstOut->hProc = stPi.hProcess;
  pstOut->hJob = hJob;
  pstOut->dwPid = stPi.dwProcessId;
  pstOut->bExited = DM_FALSE;
  return DM_OK;
}

static int dm__win_spawn_common(dm_in const dm__win_spawn_cfg_st *pstCfg,
                                dm_out dm__win_proc_st *pstOut)
{
  const dm_proc_opt_st *pstOpt = pstCfg->pstOpt;
  dm__win_spawn_res_st stRes;
  dm__win_launch_ctx_st stLaunch;
  bool_t bUseInheritEnv = DM_FALSE;
  int iRc = DM_FAILD;

  memset(pstOut, 0, sizeof(*pstOut));
  memset(&stRes, 0, sizeof(stRes));
  memset(&stLaunch, 0, sizeof(stLaunch));

  iRc = dm__win_resolve_exe(pstOpt->pcExe, pstCfg->bSearchPath, &stRes.pwExe);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  stRes.pwCmd = dm__win_build_cmdline(stRes.pwExe, pstOpt->ppcArgs, DM_MEM_TAG_PROC_EXT);
  if (NULL == stRes.pwCmd)
  {
    dm__win_spawn_res_free(&stRes);
    return DM_ALLOC;
  }
  if ((NULL != pstOpt->pcCwd) && ('\0' != pstOpt->pcCwd[0]))
  {
    stRes.pwCwd = dm__win_utf8_to_wide(pstOpt->pcCwd, DM_MEM_TAG_PROC_EXT);
    if (NULL == stRes.pwCwd)
    {
      dm__win_spawn_res_free(&stRes);
      return DM_INVALID;
    }
  }

  stLaunch.dwFlags = EXTENDED_STARTUPINFO_PRESENT | CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED;
  bUseInheritEnv =
      ((DM_TRUE == pstCfg->bInheritEnv) && (NULL == pstOpt->ppcEnv)) ? DM_TRUE : DM_FALSE;
  if (DM_FALSE == bUseInheritEnv)
  {
    stRes.pwEnv =
        dm__win_build_env_block(pstOpt->ppcEnv, DM_FALSE, DM_MEM_TAG_PROC_EXT, &stRes.uEnvBytes);
    if (NULL == stRes.pwEnv)
    {
      dm__win_spawn_res_free(&stRes);
      return DM_ALLOC;
    }
    stLaunch.dwFlags |= CREATE_UNICODE_ENVIRONMENT;
  }
  if (DM_TRUE == pstOpt->bHideWindow)
  {
    stLaunch.dwFlags |= CREATE_NO_WINDOW;
  }

  iRc = dm__win_pipes_setup(pstCfg, &stRes.stPipes, stLaunch.ahAllow, &stLaunch.dwAllowCnt);
  if (DM_OK != iRc)
  {
    dm__win_spawn_res_free(&stRes);
    return iRc;
  }
  pstOut->stTx.iMemTag = DM_MEM_TAG_PROC_EXT;
  if (DM_TRUE == pstCfg->bWithStdin)
  {
    pstOut->stTx.hWriteEv = CreateEventW(NULL, TRUE, TRUE, NULL);
    if (NULL == pstOut->stTx.hWriteEv)
    {
      dm__win_spawn_res_free(&stRes);
      return DM_IO;
    }
  }

  stLaunch.pwExe = stRes.pwExe;
  stLaunch.pwCmd = stRes.pwCmd;
  stLaunch.pwEnv = stRes.pwEnv;
  stLaunch.pwCwd = stRes.pwCwd;
  stLaunch.pstPipes = &stRes.stPipes;
  iRc = dm__win_create_proc_in_job(&stLaunch, pstOut);
  if (DM_OK != iRc)
  {
    dm__win_close_handle(&pstOut->stTx.hWriteEv);
    dm__win_spawn_res_free(&stRes);
    return iRc;
  }
  pstOut->stTx.hInWrite = stRes.stPipes.hInWrite;
  pstOut->hOutRead = stRes.stPipes.hOutRead;
  pstOut->hErrRead = stRes.stPipes.hErrRead;
  stRes.stPipes.hInWrite = NULL;
  stRes.stPipes.hOutRead = NULL;
  stRes.stPipes.hErrRead = NULL;
  dm__win_spawn_res_free(&stRes);
  return DM_OK;
}

/* ============================ 进程探测与整树强杀 ============================ */

bool_t dm__plat_proc_is_alive(dm_in int iPid)
{
  HANDLE hProc = NULL;
  DWORD dwExit = 0u;

  if (iPid <= 0)
  {
    return DM_FALSE;
  }
  hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)iPid);
  if (NULL == hProc)
  {
    return (ERROR_ACCESS_DENIED == GetLastError()) ? DM_TRUE : DM_FALSE;
  }
  if (0 == GetExitCodeProcess(hProc, &dwExit))
  {
    (void)CloseHandle(hProc);
    return DM_FALSE;
  }
  (void)CloseHandle(hProc);
  return (STILL_ACTIVE == dwExit) ? DM_TRUE : DM_FALSE;
}

int dm__plat_proc_start_ms(dm_in int iPid, dm_out uint64 *pu64StartMsOut)
{
  HANDLE hProc = NULL;
  FILETIME stCreate;
  FILETIME stExit;
  FILETIME stKernel;
  FILETIME stUser;
  ULARGE_INTEGER uli;

  hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)iPid);
  if (NULL == hProc)
  {
    DWORD dwErr = GetLastError();
    return (ERROR_ACCESS_DENIED == dwErr) ? DM_PERM : DM_NOT_FOUND;
  }
  if (0 == GetProcessTimes(hProc, &stCreate, &stExit, &stKernel, &stUser))
  {
    (void)CloseHandle(hProc);
    return DM_IO;
  }
  (void)CloseHandle(hProc);
  uli.LowPart = stCreate.dwLowDateTime;
  uli.HighPart = stCreate.dwHighDateTime;
  if (uli.QuadPart <= DM__WIN_FILETIME_EPOCH_DIFF)
  {
    *pu64StartMsOut = 1u;
    return DM_OK;
  }
  *pu64StartMsOut = (uint64)((uli.QuadPart - DM__WIN_FILETIME_EPOCH_DIFF) / 10000ull);
  if (0u == *pu64StartMsOut)
  {
    *pu64StartMsOut = 1u;
  }
  return DM_OK;
}

static void dm__win_kill_children(dm_in DWORD dwParentPid, dm_in uint32 u32Depth)
{
  HANDLE hSnap = INVALID_HANDLE_VALUE;
  PROCESSENTRY32W stPe;

  if (u32Depth >= DM__WIN_MAX_KILL_DEPTH)
  {
    return;
  }
  hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0u);
  if (INVALID_HANDLE_VALUE == hSnap)
  {
    return;
  }
  memset(&stPe, 0, sizeof(stPe));
  stPe.dwSize = (DWORD)sizeof(stPe);
  if (0 != Process32FirstW(hSnap, &stPe))
  {
    do
    {
      if ((stPe.th32ParentProcessID == dwParentPid) &&
          (stPe.th32ProcessID != GetCurrentProcessId()))
      {
        HANDLE hChild = NULL;
        dm__win_kill_children(stPe.th32ProcessID, u32Depth + 1u);
        hChild = OpenProcess(PROCESS_TERMINATE, FALSE, stPe.th32ProcessID);
        if (NULL != hChild)
        {
          (void)TerminateProcess(hChild, DM__WIN_KILL_EXIT_CODE);
          (void)CloseHandle(hChild);
        }
      }
    } while (0 != Process32NextW(hSnap, &stPe));
  }
  (void)CloseHandle(hSnap);
  return;
}

int dm__plat_proc_kill_tree(dm_in int iPid)
{
  DWORD dwPid = (DWORD)iPid;
  HANDLE hProc = NULL;

  if ((iPid <= 0) || (dwPid == GetCurrentProcessId()))
  {
    return DM_INVALID;
  }
  dm__win_kill_children(dwPid, 0u);
  hProc = OpenProcess(PROCESS_TERMINATE, FALSE, dwPid);
  if (NULL == hProc)
  {
    DWORD dwErr = GetLastError();
    return (ERROR_ACCESS_DENIED == dwErr) ? DM_PERM : DM_NOT_FOUND;
  }
  (void)TerminateProcess(hProc, DM__WIN_KILL_EXIT_CODE);
  (void)CloseHandle(hProc);
  return DM_OK;
}

/* ============================ 短命令与异步接口 ============================ */

static size_t dm__win_calc_save_cap(dm_in const char *pcBuf, dm_in size_t uCap,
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

static bool_t dm__win_drain_pipe(dm_in HANDLE hRead, dm_io dm__win_drain_ctx_st *pstCtx,
                                 dm_out bool_t *pbGotBytes)
{
  uint8 au8Buf[DM_PROC_READ_CHUNK_BYTES];

  *pbGotBytes = DM_FALSE;
  if (NULL == hRead)
  {
    return DM_TRUE;
  }
  for (;;)
  {
    DWORD dwAvail = 0u;
    DWORD dwGot = 0u;

    if (0 == PeekNamedPipe(hRead, NULL, 0u, NULL, &dwAvail, NULL))
    {
      return DM_TRUE; /* 写端已关闭 */
    }
    if (0u == dwAvail)
    {
      return DM_FALSE;
    }
    if (dwAvail > (DWORD)sizeof(au8Buf))
    {
      dwAvail = (DWORD)sizeof(au8Buf);
    }
    if ((0 == ReadFile(hRead, au8Buf, dwAvail, &dwGot, NULL)) || (0u == dwGot))
    {
      return DM_TRUE;
    }
    *pbGotBytes = DM_TRUE;
    if (NULL == pstCtx->pcOut)
    {
      continue;
    }
    if (pstCtx->uOutLen < pstCtx->uSaveCap)
    {
      size_t uAvail = pstCtx->uSaveCap - pstCtx->uOutLen;
      size_t uCopy = ((size_t)dwGot < uAvail) ? (size_t)dwGot : uAvail;
      memcpy(pstCtx->pcOut + pstCtx->uOutLen, au8Buf, uCopy);
      pstCtx->uOutLen += uCopy;
      if ((size_t)dwGot > uCopy)
      {
        pstCtx->bTruncated = DM_TRUE;
      }
    }
    else
    {
      pstCtx->bTruncated = DM_TRUE;
    }
  }
}

static void dm__win_stdin_pump_close(dm_io dm__win_stdin_pump_st *pstPump)
{
  if ((DM_TRUE == pstPump->bPending) && (NULL != pstPump->hInWrite))
  {
    DWORD dwDone = 0u;
    (void)CancelIoEx(pstPump->hInWrite, &pstPump->stOv);
    (void)GetOverlappedResult(pstPump->hInWrite, &pstPump->stOv, &dwDone, TRUE);
    pstPump->bPending = DM_FALSE;
  }
  dm__win_close_handle(&pstPump->hInWrite);
  dm__win_close_handle(&pstPump->hEv);
  pstPump->bClosed = DM_TRUE;
  return;
}

static bool_t dm__win_stdin_pump_step(dm_io dm__win_stdin_pump_st *pstPump)
{
  bool_t bProgressed = DM_FALSE;

  if ((DM_TRUE == pstPump->bClosed) || (NULL == pstPump->hInWrite))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == pstPump->bPending)
  {
    DWORD dwDone = 0u;
    if (0 != GetOverlappedResult(pstPump->hInWrite, &pstPump->stOv, &dwDone, FALSE))
    {
      pstPump->bPending = DM_FALSE;
      pstPump->uOff += (size_t)dwDone;
      bProgressed = DM_TRUE;
    }
    else if (ERROR_IO_INCOMPLETE == GetLastError())
    {
      return DM_FALSE;
    }
    else
    {
      pstPump->bPending = DM_FALSE;
      dm__win_close_handle(&pstPump->hInWrite);
      pstPump->bClosed = DM_TRUE;
      return DM_FALSE;
    }
  }

  if (pstPump->uOff >= pstPump->uLen)
  {
    dm__win_close_handle(&pstPump->hInWrite);
    pstPump->bClosed = DM_TRUE;
    return bProgressed;
  }

  {
    size_t uRem = pstPump->uLen - pstPump->uOff;
    DWORD dwChunk = (uRem > DM__WIN_PIPE_BUF_BYTES) ? (DWORD)DM__WIN_PIPE_BUF_BYTES : (DWORD)uRem;
    DWORD dwWrote = 0u;

    memset(&pstPump->stOv, 0, sizeof(pstPump->stOv));
    (void)ResetEvent(pstPump->hEv);
    pstPump->stOv.hEvent = pstPump->hEv;
    if (0 != WriteFile(pstPump->hInWrite, pstPump->pu8Data + pstPump->uOff, dwChunk, &dwWrote,
                       &pstPump->stOv))
    {
      pstPump->uOff += (size_t)dwWrote;
      bProgressed = DM_TRUE;
      if (pstPump->uOff >= pstPump->uLen)
      {
        dm__win_close_handle(&pstPump->hInWrite);
        pstPump->bClosed = DM_TRUE;
      }
      return bProgressed;
    }
    if (ERROR_IO_PENDING == GetLastError())
    {
      pstPump->bPending = DM_TRUE;
      return bProgressed;
    }
    dm__win_close_handle(&pstPump->hInWrite);
    pstPump->bClosed = DM_TRUE;
  }
  return bProgressed;
}

static void dm__win_kill_job_and_wait(dm_in HANDLE hJob, dm_in HANDLE hProc, dm_out int *piExitCode,
                                      dm_out int *piTermSig)
{
  (void)TerminateJobObject(hJob, DM__WIN_KILL_EXIT_CODE);
  (void)WaitForSingleObject(hProc, 500u);
  *piExitCode = (int)DM__WIN_KILL_EXIT_CODE;
  if (NULL != piTermSig)
  {
    *piTermSig = DM__WIN_KILL_TERM_SIGNAL;
  }
  return;
}

static void dm__win_finalize_io(dm_io dm_proc_io_st *pstIo,
                                dm_in const dm__win_drain_ctx_st *pstOutDrain,
                                dm_in const dm__win_drain_ctx_st *pstErrDrain, dm_in int iTermSig,
                                dm_io dm_proc_res_st *pstRes)
{
  pstRes->bTruncated =
      ((DM_TRUE == pstOutDrain->bTruncated) || (DM_TRUE == pstErrDrain->bTruncated)) ? DM_TRUE
                                                                                     : DM_FALSE;
  if (NULL == pstIo)
  {
    return;
  }
  if (NULL != pstIo->puOutLen)
  {
    *pstIo->puOutLen = pstOutDrain->uOutLen;
  }
  if ((NULL != pstIo->pcOut) && (pstOutDrain->uOutLen < pstIo->uOutCap))
  {
    pstIo->pcOut[pstOutDrain->uOutLen] = '\0';
  }
  if (NULL != pstIo->puErrLen)
  {
    *pstIo->puErrLen = pstErrDrain->uOutLen;
  }
  if ((NULL != pstIo->pcErr) && (pstErrDrain->uOutLen < pstIo->uErrCap))
  {
    pstIo->pcErr[pstErrDrain->uOutLen] = '\0';
  }
  if (NULL != pstIo->piTermSignal)
  {
    *pstIo->piTermSignal = iTermSig;
  }
  return;
}

static void dm__win_reap_after_exit(dm_io dm__win_proc_st *pstProc,
                                    dm_io dm__win_drain_ctx_st *pstOutDrain,
                                    dm_io dm__win_drain_ctx_st *pstErrDrain,
                                    dm_io dm_proc_res_st *pstRes)
{
  DWORD dwExit = 0u;
  bool_t bGotOut = DM_FALSE;
  bool_t bGotErr = DM_FALSE;
  bool_t bOutEof = DM_FALSE;
  bool_t bErrEof = DM_TRUE;

  (void)GetExitCodeProcess(pstProc->hProc, &dwExit);
  pstRes->iExitCode = (int)dwExit;
  bOutEof = dm__win_drain_pipe(pstProc->hOutRead, pstOutDrain, &bGotOut);
  if (NULL != pstProc->hErrRead)
  {
    bErrEof = dm__win_drain_pipe(pstProc->hErrRead, pstErrDrain, &bGotErr);
  }
  if ((DM_FALSE == bOutEof) || (DM_FALSE == bErrEof))
  {
    (void)TerminateJobObject(pstProc->hJob, DM__WIN_KILL_EXIT_CODE);
    pstRes->bGrandchildReaped = DM_TRUE;
  }
  return;
}

int dm__plat_proc_run_isolated_ex(dm_in const dm_proc_run_ex_st *pstEx, dm_io dm_proc_io_st *pstIo,
                                  dm_in bool_t bReserveNul, dm_out dm_proc_res_st *pstRes)
{
  const dm_proc_opt_st *pstOpt = pstEx->pstOpt;
  dm__win_spawn_cfg_st stCfg;
  dm__win_proc_st stProc;
  dm__win_drain_ctx_st stOutDrain;
  dm__win_drain_ctx_st stErrDrain;
  dm__win_stdin_pump_st stPump;
  uint64 u64StartMs = 0u;
  uint64 u64LastOutMs = 0u;
  int iRc = DM_FAILD;
  int iRetRc = DM_OK;
  int iTermSig = 0;

  memset(&stCfg, 0, sizeof(stCfg));
  memset(&stOutDrain, 0, sizeof(stOutDrain));
  memset(&stErrDrain, 0, sizeof(stErrDrain));
  memset(&stPump, 0, sizeof(stPump));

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
    stOutDrain.pcOut = pstIo->pcOut;
    stOutDrain.uSaveCap =
        dm__win_calc_save_cap(pstIo->pcOut, pstIo->uOutCap, pstOpt->u32MaxOutBytes, bReserveNul);
    if (DM_TRUE == stCfg.bCaptureStderr)
    {
      stErrDrain.pcOut = pstIo->pcErr;
      stErrDrain.uSaveCap =
          dm__win_calc_save_cap(pstIo->pcErr, pstIo->uErrCap, pstOpt->u32MaxOutBytes, bReserveNul);
    }
  }

  iRc = dm__win_spawn_common(&stCfg, &stProc);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  stPump.hInWrite = stProc.stTx.hInWrite;
  stPump.hEv = stProc.stTx.hWriteEv;
  stProc.stTx.hInWrite = NULL;
  stProc.stTx.hWriteEv = NULL;
  stPump.pu8Data = (const uint8 *)pstEx->pvStdin;
  stPump.uLen = pstEx->uStdinLen;
  stPump.bClosed = (DM_TRUE == stCfg.bWithStdin) ? DM_FALSE : DM_TRUE;

  u64StartMs = dm__win_now_ms();
  u64LastOutMs = u64StartMs;

  for (;;)
  {
    HANDLE ahWait[2];
    DWORD dwWaitCnt = 1u;
    DWORD dwWait = 0u;
    bool_t bGotOut = DM_FALSE;
    bool_t bGotErr = DM_FALSE;
    bool_t bStdinProg = dm__win_stdin_pump_step(&stPump);
    uint64 u64Now = 0u;

    (void)dm__win_drain_pipe(stProc.hOutRead, &stOutDrain, &bGotOut);
    if (NULL != stProc.hErrRead)
    {
      (void)dm__win_drain_pipe(stProc.hErrRead, &stErrDrain, &bGotErr);
    }
    if ((DM_TRUE == bGotOut) || (DM_TRUE == bGotErr))
    {
      u64LastOutMs = dm__win_now_ms();
    }
    if (DM_TRUE == dm_proc_cancel_is_set(pstOpt->pstCancel))
    {
      dm__win_kill_job_and_wait(stProc.hJob, stProc.hProc, &pstRes->iExitCode, &iTermSig);
      pstRes->bCancelled = DM_TRUE;
      iRetRc = DM_CANCELLED;
      break;
    }

    ahWait[0] = stProc.hProc;
    if ((DM_TRUE == stPump.bPending) && (NULL != stPump.hEv))
    {
      ahWait[1] = stPump.hEv;
      dwWaitCnt = 2u;
    }
    dwWait = WaitForMultipleObjects(
        dwWaitCnt, ahWait, FALSE,
        ((DM_TRUE == bGotOut) || (DM_TRUE == bGotErr) || (DM_TRUE == bStdinProg))
            ? 0u
            : DM__WIN_POLL_SLICE_MS);
    if (WAIT_OBJECT_0 == dwWait)
    {
      dm__win_stdin_pump_close(&stPump);
      dm__win_reap_after_exit(&stProc, &stOutDrain, &stErrDrain, pstRes);
      break;
    }

    if (DM_TRUE == dm_proc_cancel_is_set(pstOpt->pstCancel))
    {
      dm__win_kill_job_and_wait(stProc.hJob, stProc.hProc, &pstRes->iExitCode, &iTermSig);
      pstRes->bCancelled = DM_TRUE;
      iRetRc = DM_CANCELLED;
      break;
    }

    u64Now = dm__win_now_ms();
    if ((pstOpt->u32SilenceMs > 0u) && ((u64Now - u64LastOutMs) >= (uint64)pstOpt->u32SilenceMs))
    {
      dm__win_kill_job_and_wait(stProc.hJob, stProc.hProc, &pstRes->iExitCode, &iTermSig);
      pstRes->bSilenceKilled = DM_TRUE;
      break;
    }
    if ((u64Now - u64StartMs) >= (uint64)pstOpt->u32TimeoutMs)
    {
      dm__win_kill_job_and_wait(stProc.hJob, stProc.hProc, &pstRes->iExitCode, &iTermSig);
      pstRes->bTimedOut = DM_TRUE;
      break;
    }
  }

  dm__win_stdin_pump_close(&stPump);
  dm__win_close_handle(&stProc.hOutRead);
  dm__win_close_handle(&stProc.hErrRead);
  dm__win_close_handle(&stProc.hJob);
  dm__win_close_handle(&stProc.hProc);
  dm__win_finalize_io(pstIo, &stOutDrain, &stErrDrain, iTermSig, pstRes);
  return iRetRc;
}

int dm__plat_proc_spawn(dm_in const dm_proc_opt_st *pstOpt, dm_out void **ppvHandle,
                        dm_out int *piPidOut)
{
  dm__win_proc_st *pstH = NULL;
  dm__win_spawn_cfg_st stCfg;
  int iRc = DM_FAILD;

  pstH = (dm__win_proc_st *)dm_calloc_tag(1u, sizeof(dm__win_proc_st), DM_MEM_TAG_PROC_EXT);
  if (NULL == pstH)
  {
    return DM_ALLOC;
  }
  memset(&stCfg, 0, sizeof(stCfg));
  stCfg.pstOpt = pstOpt;
  stCfg.bWithStdin = DM_TRUE;
  iRc = dm__win_spawn_common(&stCfg, pstH);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstH);
    return iRc;
  }
  *ppvHandle = pstH;
  *piPidOut = (int)pstH->dwPid;
  return DM_OK;
}

int dm__plat_proc_read(dm_io void *pvHandle, dm_out uint8 *pu8Buf, dm_in uint32 u32Cap,
                       dm_out uint32 *pu32ReadOut, dm_out bool_t *pbEofOut)
{
  dm__win_proc_st *pstH = (dm__win_proc_st *)pvHandle;

  return dm__win_pipe_read((NULL != pstH) ? pstH->hOutRead : NULL, pu8Buf, u32Cap, pu32ReadOut,
                           pbEofOut);
}

int dm__plat_proc_write(dm_io void *pvHandle, dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                        dm_out uint32 *pu32WrittenOut)
{
  dm__win_proc_st *pstH = (dm__win_proc_st *)pvHandle;

  return dm__win_tx_write((NULL != pstH) ? &pstH->stTx : NULL, pu8Data, u32Len, pu32WrittenOut);
}

int dm__plat_proc_try_wait(dm_io void *pvHandle, dm_out bool_t *pbExitedOut,
                           dm_out int *piExitCodeOut, dm_out int *piSigOut)
{
  dm__win_proc_st *pstH = (dm__win_proc_st *)pvHandle;

  if (NULL == pstH)
  {
    *pbExitedOut = DM_FALSE;
    *piExitCodeOut = 0;
    *piSigOut = 0;
    return DM_INVALID;
  }
  return dm__win_try_wait(pstH->hProc, &pstH->bExited, pbExitedOut, piExitCodeOut, piSigOut);
}

int dm__plat_proc_term(dm_io void *pvHandle)
{
  dm__win_proc_st *pstH = (dm__win_proc_st *)pvHandle;

  if (NULL == pstH)
  {
    return DM_INVALID;
  }
  if (DM_FALSE == pstH->bExited)
  {
    (void)GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pstH->dwPid);
  }
  return DM_OK;
}

int dm__plat_proc_kill(dm_io void *pvHandle)
{
  dm__win_proc_st *pstH = (dm__win_proc_st *)pvHandle;

  if (NULL == pstH)
  {
    return DM_INVALID;
  }
  if ((DM_FALSE == pstH->bExited) && (NULL != pstH->hJob))
  {
    (void)TerminateJobObject(pstH->hJob, DM__WIN_KILL_EXIT_CODE);
  }
  return DM_OK;
}

void dm__plat_proc_close(dm_io void *pvHandle)
{
  dm__win_proc_st *pstH = (dm__win_proc_st *)pvHandle;

  if (NULL == pstH)
  {
    return;
  }
  dm__win_tx_cancel_and_free(&pstH->stTx);
  if (NULL != pstH->hJob)
  {
    (void)TerminateJobObject(pstH->hJob, DM__WIN_KILL_EXIT_CODE);
  }
  if ((DM_FALSE == pstH->bExited) && (NULL != pstH->hProc))
  {
    (void)WaitForSingleObject(pstH->hProc, 1000u);
    pstH->bExited = DM_TRUE;
  }
  dm__win_close_handle(&pstH->hOutRead);
  dm__win_close_handle(&pstH->hErrRead);
  dm__win_close_handle(&pstH->hJob);
  dm__win_close_handle(&pstH->hProc);
  dm_free_tag(pstH);
  return;
}

#else

typedef enum dm__win_proc_stub
{
  DM__WIN_PROC_STUB_UNUSED = 0
} dm__win_proc_stub_et;

#endif /* _WIN32 */
