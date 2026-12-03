/**
 ******************************************************************************
 * @file    ipc.c
 * @brief   dm 内置 IPC(3) 跨平台本地流协议（UDS 0600 / Win Named Pipe，复用 stream.h）。
 ******************************************************************************
 */

#define DM_LOG_MOD "link.ipc"
#include "../link_internal.h"
#include "stream.h"
#include <dm.h>
#include <dm/link.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>  /* snprintf */
#include <string.h> /* memset / strlen */
#if !defined(_WIN32)
#include <sys/stat.h> /* S_ISSOCK */
#endif

#define DM__IPC_BACKLOG 128
#define DM__IPC_PATH_MAX 256u
#define DM__IPC_UDS_MODE 0600

typedef struct dm__ipc_ep
{
  dm_pipe_st stServer;
  dm_loop_st *pstLoop;
  const dm_link_proto_up_st *pstUp;
  char acPath[DM__IPC_PATH_MAX];
} dm__ipc_ep_st;

typedef struct dm__ipc_conn
{
  dm_pipe_st stPipe;
  dm__stream_rx_st stRx;
  const dm_link_proto_up_st *pstUp;
  dm_conn_id_t u64ConnID;
  int iCloseReason;
  uint8 u8Opened;
} dm__ipc_conn_st;

typedef struct dm__ipc_dial
{
  dm_connect_st stReq;
  dm__ipc_conn_st *pstConn;
  void *pvUser;
} dm__ipc_dial_st;

static uint8 g_au8IpcScratch[DM__STREAM_SCRATCH_SIZE];

static void dm__ipc_unlink_if_unix_path(dm_in const char *pcPath)
{
  dm_fs_st stFs;

  if ((NULL == pcPath) || ('\0' == pcPath[0]) || ('\\' == pcPath[0]))
  {
    return;
  }
#if !defined(_WIN32)
  /* P2-3: 仅在目标确实是 Unix Domain Socket 时才 unlink，严禁误删普通文件或目录 */
  memset(&stFs, 0, sizeof(stFs));
  if ((0 != dm_fs_lstat(NULL, &stFs, pcPath, NULL)) || (!S_ISSOCK(stFs.statbuf.st_mode)))
  {
    dm_fs_req_cleanup(&stFs);
    return;
  }
  dm_fs_req_cleanup(&stFs);
#endif
  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_unlink(NULL, &stFs, pcPath, NULL);
  dm_fs_req_cleanup(&stFs);
  return;
}

static void dm__ipc_chmod_if_unix_path(dm_in const char *pcPath)
{
  dm_fs_st stFs;

  if ((NULL == pcPath) || ('\0' == pcPath[0]) || ('\\' == pcPath[0]))
  {
    return;
  }
  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_chmod(NULL, &stFs, pcPath, DM__IPC_UDS_MODE, NULL);
  dm_fs_req_cleanup(&stFs);
  return;
}

static void dm__ipc_on_ep_close(dm_in dm_handle_st *pstHandle)
{
  dm__ipc_ep_st *pstEp = (dm__ipc_ep_st *)pstHandle;
  dm__ipc_unlink_if_unix_path(pstEp->acPath);
  dm_free_tag(pstEp);
  return;
}

static void dm__ipc_on_conn_close(dm_in dm_handle_st *pstHandle)
{
  dm__ipc_conn_st *pstConn = (dm__ipc_conn_st *)pstHandle;
  dm_conn_id_t u64ID = pstConn->u64ConnID;
  const dm_link_proto_up_st *pstUp = pstConn->pstUp;
  int iReason = pstConn->iCloseReason;
  uint8 u8Opened = pstConn->u8Opened;

  dm__stream_rx_free(&pstConn->stRx);
  dm_free_tag(pstConn);
  if ((0u != u8Opened) && (NULL != pstUp) && (NULL != pstUp->pfOnClose))
  {
    pstUp->pfOnClose(u64ID, iReason);
  }
  return;
}

static void dm__ipc_close_conn_inner(dm_io dm__ipc_conn_st *pstConn, dm_in int iReason)
{
  if ((NULL == pstConn) || (0u != pstConn->stRx.u8Closing))
  {
    return;
  }
  pstConn->stRx.u8Closing = 1u;
  pstConn->iCloseReason = iReason;
  if (!dm_is_closing((dm_handle_st *)&pstConn->stPipe))
  {
    dm_close((dm_handle_st *)&pstConn->stPipe, dm__ipc_on_conn_close);
  }
  return;
}

static void dm__ipc_on_alloc(dm_in dm_handle_st *pstHandle, dm_in size_t uSuggested,
                             dm_out dm_buf_st *pstBuf)
{
  (void)pstHandle;
  (void)uSuggested;
  pstBuf->base = (char *)g_au8IpcScratch;
  pstBuf->len = sizeof(g_au8IpcScratch);
  return;
}

static void dm__ipc_on_read(dm_in dm_stream_st *pstStream, dm_in ssize_t iNRead,
                            dm_in const dm_buf_st *pstBuf)
{
  dm__ipc_conn_st *pstConn = (dm__ipc_conn_st *)pstStream;

  if (iNRead > 0)
  {
    dm__stream_rx_ctx_st stCtx;
    int iRc = DM_SUCCESS;

    stCtx.pstRx = &pstConn->stRx;
    stCtx.u64ConnID = pstConn->u64ConnID;
    stCtx.pstUp = pstConn->pstUp;
    iRc = dm__stream_rx_feed(&stCtx, (const uint8 *)pstBuf->base, (uint32)iNRead);
    if (DM_SUCCESS != iRc)
    {
      if (DM_LINK_ERR_WIRE == iRc)
      {
        dm__link_wire_err_inc();
      }
      dm__ipc_close_conn_inner(pstConn, iRc);
    }
  }
  else if (iNRead < 0)
  {
    dm__ipc_close_conn_inner(pstConn, (int)iNRead);
  }
  return;
}

static void dm__ipc_on_accept(dm_in dm_stream_st *pstServer, dm_in int iStatus)
{
  dm__ipc_ep_st *pstEp = (dm__ipc_ep_st *)pstServer;
  dm__ipc_conn_st *pstConn = NULL;
  int iRc = DM_SUCCESS;

  if (DM_SUCCESS != iStatus)
  {
    return;
  }
  pstConn = (dm__ipc_conn_st *)dm_malloc_tag(sizeof(dm__ipc_conn_st), DM_MEM_TAG_LINK_CONN);
  if (NULL == pstConn)
  {
    return;
  }
  memset(pstConn, 0, sizeof(*pstConn));
  pstConn->pstUp = pstEp->pstUp;

  iRc = dm_pipe_init(pstEp->pstLoop, &pstConn->stPipe, 0);
  if (DM_SUCCESS != iRc)
  {
    dm_free_tag(pstConn);
    return;
  }
  iRc = dm_accept(pstServer, (dm_stream_st *)&pstConn->stPipe);
  if (DM_SUCCESS != iRc)
  {
    dm__ipc_close_conn_inner(pstConn, iRc);
    return;
  }
  pstConn->u64ConnID = pstEp->pstUp->pfOnOpen(DM_LINK_PROTO_IPC, pstConn, NULL);
  if (DM_CONN_ID_INVALID == pstConn->u64ConnID)
  {
    dm__ipc_close_conn_inner(pstConn, DM_BUSY);
    return;
  }
  pstConn->u8Opened = 1u;
  if (0u != pstConn->stRx.u8Closing)
  {
    return;
  }
  iRc = dm_read_start((dm_stream_st *)&pstConn->stPipe, dm__ipc_on_alloc, dm__ipc_on_read);
  if (DM_SUCCESS != iRc)
  {
    dm__ipc_close_conn_inner(pstConn, iRc);
  }
  return;
}

static int dm__ipc_listen(dm_io dm_loop_st *pstLoop, dm_in const char *pcAddr, dm_in uint16 u16Port,
                          dm_in const dm_link_proto_up_st *pstUp, dm_out void **ppvEp)
{
  dm__ipc_ep_st *pstEp = NULL;
  int iRc = DM_SUCCESS;

  (void)u16Port;
  if ((NULL == pstLoop) || (NULL == pcAddr) || ('\0' == pcAddr[0]) || (NULL == pstUp) ||
      (NULL == ppvEp))
  {
    return DM_LINK_ERR_ARG;
  }
  if (strlen(pcAddr) >= DM__IPC_PATH_MAX)
  {
    return DM_RANGE;
  }
  pstEp = (dm__ipc_ep_st *)dm_malloc_tag(sizeof(dm__ipc_ep_st), DM_MEM_TAG_LINK_CONN);
  if (NULL == pstEp)
  {
    return DM_ALLOC;
  }
  memset(pstEp, 0, sizeof(*pstEp));
  pstEp->pstLoop = pstLoop;
  pstEp->pstUp = pstUp;
  (void)snprintf(pstEp->acPath, sizeof(pstEp->acPath), "%s", pcAddr);

  iRc = dm_pipe_init(pstLoop, &pstEp->stServer, 0);
  if (DM_SUCCESS != iRc)
  {
    dm_free_tag(pstEp);
    return iRc;
  }
  dm__ipc_unlink_if_unix_path(pcAddr);
  iRc = dm_pipe_bind(&pstEp->stServer, pcAddr);
  if (DM_SUCCESS == iRc)
  {
    dm__ipc_chmod_if_unix_path(pcAddr);
    iRc = dm_listen((dm_stream_st *)&pstEp->stServer, DM__IPC_BACKLOG, dm__ipc_on_accept);
  }
  if (DM_SUCCESS != iRc)
  {
    dm_close((dm_handle_st *)&pstEp->stServer, dm__ipc_on_ep_close);
    return iRc;
  }
  *ppvEp = pstEp;
  return DM_SUCCESS;
}

static void dm__ipc_on_dial(dm_in dm_connect_st *pstReq, dm_in int iStatus)
{
  dm__ipc_dial_st *pstDial = (dm__ipc_dial_st *)pstReq;
  dm__ipc_conn_st *pstConn = pstDial->pstConn;
  const dm_link_proto_up_st *pstUp = pstConn->pstUp;
  void *pvUser = pstDial->pvUser;
  int iRc = DM_SUCCESS;

  dm_free_tag(pstDial);
  if (DM_SUCCESS != iStatus)
  {
    dm__ipc_close_conn_inner(pstConn, iStatus);
    if (NULL != pstUp->pfOnOpenFail)
    {
      pstUp->pfOnOpenFail(DM_LINK_PROTO_IPC, iStatus, pvUser);
    }
    return;
  }
  pstConn->u64ConnID = pstUp->pfOnOpen(DM_LINK_PROTO_IPC, pstConn, pvUser);
  if (DM_CONN_ID_INVALID == pstConn->u64ConnID)
  {
    dm__ipc_close_conn_inner(pstConn, DM_BUSY);
    if (NULL != pstUp->pfOnOpenFail)
    {
      pstUp->pfOnOpenFail(DM_LINK_PROTO_IPC, DM_BUSY, pvUser);
    }
    return;
  }
  pstConn->u8Opened = 1u;
  if (0u != pstConn->stRx.u8Closing)
  {
    return;
  }
  iRc = dm_read_start((dm_stream_st *)&pstConn->stPipe, dm__ipc_on_alloc, dm__ipc_on_read);
  if (DM_SUCCESS != iRc)
  {
    dm__ipc_close_conn_inner(pstConn, iRc);
  }
  return;
}

static int dm__ipc_dial(dm_io dm_loop_st *pstLoop, dm_in const char *pcAddr, dm_in uint16 u16Port,
                        dm_in const dm_link_proto_up_st *pstUp, dm_in void *pvUser)
{
  dm__ipc_conn_st *pstConn = NULL;
  dm__ipc_dial_st *pstDial = NULL;
  int iRc = DM_SUCCESS;

  (void)u16Port;
  if ((NULL == pstLoop) || (NULL == pcAddr) || ('\0' == pcAddr[0]) || (NULL == pstUp))
  {
    return DM_LINK_ERR_ARG;
  }
  pstConn = (dm__ipc_conn_st *)dm_malloc_tag(sizeof(dm__ipc_conn_st), DM_MEM_TAG_LINK_CONN);
  pstDial = (dm__ipc_dial_st *)dm_malloc_tag(sizeof(dm__ipc_dial_st), DM_MEM_TAG_LINK_CONN);
  if ((NULL == pstConn) || (NULL == pstDial))
  {
    dm_free_tag(pstConn);
    dm_free_tag(pstDial);
    return DM_ALLOC;
  }
  memset(pstConn, 0, sizeof(*pstConn));
  memset(pstDial, 0, sizeof(*pstDial));
  pstConn->pstUp = pstUp;
  pstDial->pstConn = pstConn;
  pstDial->pvUser = pvUser;

  iRc = dm_pipe_init(pstLoop, &pstConn->stPipe, 0);
  if (DM_SUCCESS != iRc)
  {
    dm_free_tag(pstConn);
    dm_free_tag(pstDial);
    return iRc;
  }
  dm_pipe_connect(&pstDial->stReq, &pstConn->stPipe, pcAddr, dm__ipc_on_dial);
  return DM_SUCCESS;
}

static int dm__ipc_send(dm_io void *pvProtoConn, dm_in const dm_link_out_msg_st *pstOut)
{
  dm__ipc_conn_st *pstConn = (dm__ipc_conn_st *)pvProtoConn;
  if ((NULL == pstConn) || (0u != pstConn->stRx.u8Closing))
  {
    return DM_LINK_ERR_STATE;
  }
  return dm__stream_send_msg((dm_stream_st *)&pstConn->stPipe, pstOut);
}

static void dm__ipc_close_conn(dm_io void *pvProtoConn)
{
  dm__ipc_close_conn_inner((dm__ipc_conn_st *)pvProtoConn, DM_SUCCESS);
  return;
}

static void dm__ipc_stop_ep(dm_io void *pvEp)
{
  dm__ipc_ep_st *pstEp = (dm__ipc_ep_st *)pvEp;
  if ((NULL != pstEp) && (!dm_is_closing((dm_handle_st *)&pstEp->stServer)))
  {
    dm_close((dm_handle_st *)&pstEp->stServer, dm__ipc_on_ep_close);
  }
  return;
}

int dm__link_ipc_register(void)
{
  static const dm_link_proto_st s_stIpcProto = {
      DM_LINK_PROTO_IPC,  "ipc",           dm__ipc_listen, dm__ipc_dial, dm__ipc_send,
      dm__ipc_close_conn, dm__ipc_stop_ep,
  };
  return dm_link_proto_register(&s_stIpcProto);
}
