/**
 ******************************************************************************
 * @file    http.c
 * @brief   DM 内置 HTTP(6) / SSE 协议插件实现（基于 llhttp，支持 Keep-Alive、chunked、
 *          Slowloris 共享单定时器超时、防 DNS 重绑定、路径穿越拦截、2MB SSE 背压与 WS 升级）。
 *          线程约束：所有公开 API 仅在 dm_default_loop() 主循环线程调用。
 ******************************************************************************
 */

#define DM_LOG_MOD "link.http"
#include "proto_http_internal.h"
#include <dm.h>
#include <dm/link.h>
#include <dm/link_http.h>
#include <dm/list.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <llhttp.h>

#include <limits.h> /* UINT_MAX */
#include <stdio.h>  /* snprintf */
#include <string.h> /* memcpy / memset / strchr / strcmp / strlen / strncmp */

#define DM__HTTP_BACKLOG 128
#define DM__HTTP_KEEPALIVE_DELAY 60u
#define DM__HTTP_SCRATCH_SIZE 65536u
#define DM__HTTP_PATH_MAX 256u
#define DM__HTTP_MAX_HEADERS 128u
#define DM__HTTP_REQ_HDR_VIEW_MAX (DM_HTTP_CUSTOM_HDR_MAX + 1u)
#define DM__HTTP_TX_HIGH_WATER ((size_t)2u * 1024u * 1024u)
#define DM__HTTP_LINGER_MS 1000u

#define DM__HTTP_ST_HEAD 0u
#define DM__HTTP_ST_BODY 1u
#define DM__HTTP_ST_SSE 2u
#define DM__HTTP_ST_WS 3u
#define DM__HTTP_ST_CLOSING 4u

typedef struct dm__http_buf
{
  uint8 *pu8Data;
  uint32 u32Len;
  uint32 u32Cap;
} dm__http_buf_st;

typedef struct dm__http_route_ent
{
  uint8 u8Used;
  uint8 u8IsStream;
  uint32 u32PrefixLen;
  uint64 u64MaxBodyBytes;
  char acPrefix[DM__HTTP_PATH_MAX];
  dm_http_handler_cb pfCb;
  dm_http_stream_head_cb pfStreamHead;
  dm_http_stream_chunk_cb pfStreamChunk;
  dm_http_stream_end_cb pfStreamEnd;
  void *pvUser;
} dm__http_route_ent_st;

typedef struct dm__http_ep
{
  dm_tcp_st stServer;
  dm_loop_st *pstLoop;
  const dm_link_proto_up_st *pstUp;
} dm__http_ep_st;

typedef struct dm__http_conn
{
  dm_tcp_st stTcp;
  dm_list_node_st stConnNode;
  dm_list_node_st stHeadNode;
  llhttp_t stParser;
  const dm_link_proto_up_st *pstUp;
  dm_conn_id_t u64ConnID;
  uint64 u64HeadDeadlineMs;
  dm__http_buf_st stUrl;
  dm__http_buf_st stHdrField;
  dm__http_buf_st stHdrVal;
  dm__http_buf_st stBody;
  dm__http_buf_st stPendingRx;
  char *pcHost;
  char *pcOrigin;
  char *pcAuth;
  char *pcContentType;
  char *pcUpgrade;
  char *pcConnection;
  char *pcWsKey;
  char *pcWsVer;
  char *pcPath;
  char *pcQuery;
  char *apcExtHdrName[DM_HTTP_CUSTOM_HDR_MAX];
  char *apcExtHdrVal[DM_HTTP_CUSTOM_HDR_MAX];
  uint32 u32ExtHdrCount;
  dm__http_route_ent_st *pstStreamRoute;
  void *pvStreamCtx;
  uint64 u64StreamRxBytes;
  uint8 u8StreamActive;
  void *pvWsSess;
  uint32 u32HeadBytes;
  uint32 u32HeaderCount;
  int iHttpErrStatus;
  int iCloseReason;
  bool_t bKeepAlive;
  uint8 u8State;
  uint8 u8InHeadList;
  uint8 u8InConnList;
  uint8 u8WantWsUpgrade;
  uint8 u8Opened;
  uint8 u8Closing;
  uint8 u8Replied;
  uint8 u8AwaitingReply;
  uint8 u8PeerEof;
  uint8 u8ReadStopped;
  uint8 u8ShuttingDown;
  uint8 u8ShutdownDone;
  uint32 u32PendingWrites;
} dm__http_conn_st;

typedef struct dm__http_write
{
  dm_write_st stReq;
  dm_conn_id_t u64ConnID;
  int iCloseReason;
  uint8 u8CloseAfter;
  uint8 au8Data[];
} dm__http_write_st;

typedef struct dm__http_shutdown
{
  dm_shutdown_st stReq;
  dm_conn_id_t u64ConnID;
  int iCloseReason;
} dm__http_shutdown_st;

static dm_http_opt_st g_stHttpOpt = {DM_HTTP_MAX_HEADER_BYTES, DM_HTTP_DEFAULT_MAX_BODY,
                                     DM_WS_DEFAULT_MAX_FRAME, DM_HTTP_HEADER_TIMEOUT_MS, DM_FALSE};
static uint16 g_u16HttpLastBoundPort = 0u;
static dm__http_route_ent_st g_astHttpRoutes[DM_HTTP_ROUTE_MAX];
static dm_list_st g_stHttpConns;
static dm_list_st g_stHttpHeadList;
static uint8 g_u8HttpListsInited = 0u;
static uint8 g_u8HttpWasRegistered = 0u;
static uint32 g_u32HttpEpCount = 0u;
static uint32 g_u32HttpConnCount = 0u;
static dm_timer_st *g_pstHttpTimer = NULL;
static uint8 g_au8HttpScratch[DM__HTTP_SCRATCH_SIZE];
static llhttp_settings_t g_stHttpSettings;
static uint8 g_u8HttpSettingsInited = 0u;

static void dm__http_timer_refresh(void);
static void dm__http_close_conn_inner(dm_io dm__http_conn_st *pstConn, dm_in int iReason);
static void dm__http_resume_after_async(dm_io dm__http_conn_st *pstConn);
static void dm__http_on_alloc(dm_in dm_handle_st *pstHandle, dm_in size_t uSuggested,
                              dm_out dm_buf_st *pstBuf);
static void dm__http_on_read(dm_in dm_stream_st *pstStream, dm_in ssize_t iNRead,
                             dm_in const dm_buf_st *pstBuf);

/* ============================ 字符串、擦零与安全校验工具 ============================ */

static char dm__http_tolower(dm_in char cCh)
{
  if ((cCh >= 'A') && (cCh <= 'Z'))
  {
    return (char)(cCh + ('a' - 'A'));
  }
  return cCh;
}

static int dm__http_strncasecmp(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uLen)
{
  size_t uIdx = 0u;

  for (uIdx = 0u; uIdx < uLen; uIdx++)
  {
    char cLa = dm__http_tolower(pcA[uIdx]);
    char cLb = dm__http_tolower(pcB[uIdx]);
    if (cLa != cLb)
    {
      return (int)(uint8)cLa - (int)(uint8)cLb;
    }
    if ('\0' == cLa)
    {
      return 0;
    }
  }
  return 0;
}

static int dm__http_strcasecmp(dm_in const char *pcA, dm_in const char *pcB)
{
  if ((NULL == pcA) || (NULL == pcB))
  {
    return (pcA == pcB) ? 0 : -1;
  }
  return dm__http_strncasecmp(pcA, pcB, (size_t)-1);
}

static int dm__http_has_token(dm_in const char *pcHeader, dm_in const char *pcToken)
{
  size_t uTokLen = 0u;
  const char *pcCur = pcHeader;

  if ((NULL == pcHeader) || (NULL == pcToken))
  {
    return 0;
  }
  uTokLen = strlen(pcToken);
  while ('\0' != *pcCur)
  {
    const char *pcStart = NULL;
    size_t uSegLen = 0u;

    while ((' ' == *pcCur) || ('\t' == *pcCur) || (',' == *pcCur))
    {
      pcCur++;
    }
    pcStart = pcCur;
    while (('\0' != *pcCur) && (',' != *pcCur) && (' ' != *pcCur) && ('\t' != *pcCur))
    {
      pcCur++;
    }
    uSegLen = (size_t)(pcCur - pcStart);
    if ((uSegLen == uTokLen) && (0 == dm__http_strncasecmp(pcStart, pcToken, uTokLen)))
    {
      return 1;
    }
  }
  return 0;
}

static int dm__http_is_valid_port_suffix(dm_in const char *pcRest)
{
  uint32 u32Port = 0u;
  size_t uIdx = 0u;

  if ('\0' == pcRest[0])
  {
    return 1;
  }
  if ((':' != pcRest[0]) || ('\0' == pcRest[1]))
  {
    return 0;
  }
  for (uIdx = 1u; '\0' != pcRest[uIdx]; uIdx++)
  {
    if ((pcRest[uIdx] < '0') || (pcRest[uIdx] > '9'))
    {
      return 0;
    }
    u32Port = (u32Port * 10u) + (uint32)(pcRest[uIdx] - '0');
    if (u32Port > 65535u)
    {
      return 0;
    }
  }
  return (u32Port > 0u) ? 1 : 0;
}

static int dm__http_is_localhost_host(dm_in const char *pcHost)
{
  if ((NULL == pcHost) || ('\0' == pcHost[0]))
  {
    return 0;
  }
  if ((0 == strncmp(pcHost, "127.0.0.1", 9u)) ||
      (0 == dm__http_strncasecmp(pcHost, "localhost", 9u)))
  {
    return dm__http_is_valid_port_suffix(pcHost + 9u);
  }
  return (0 == strncmp(pcHost, "[::1]", 5u)) ? dm__http_is_valid_port_suffix(pcHost + 5u) : 0;
}

static int dm__http_is_localhost_origin(dm_in const char *pcOrigin)
{
  if (NULL == pcOrigin)
  {
    return 0;
  }
  if (0 == dm__http_strncasecmp(pcOrigin, "http://", 7u))
  {
    return dm__http_is_localhost_host(pcOrigin + 7u);
  }
  return (0 == dm__http_strncasecmp(pcOrigin, "https://", 8u))
             ? dm__http_is_localhost_host(pcOrigin + 8u)
             : 0;
}

static int dm__http_is_pct2e(dm_in const char *pcPath, dm_in size_t uLen, dm_in size_t uPos)
{
  return ((uPos + 2u) < uLen) && ('%' == pcPath[uPos]) && ('2' == pcPath[uPos + 1u]) &&
         ('e' == dm__http_tolower(pcPath[uPos + 2u]));
}

static int dm__http_path_is_safe(dm_in const char *pcPath, dm_in size_t uLen)
{
  size_t uI = 0u;

  if ((NULL == pcPath) || (0u == uLen) ||
      (('/' != pcPath[0]) && ((1u != uLen) || ('*' != pcPath[0]))))
  {
    return 0;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    if (('\0' == pcPath[uI]) ||
        (('.' == pcPath[uI]) && ((((uI + 1u) < uLen) && ('.' == pcPath[uI + 1u])) ||
                                 dm__http_is_pct2e(pcPath, uLen, uI + 1u))) ||
        (('%' == pcPath[uI]) && ((uI + 2u) < uLen) && ('0' == pcPath[uI + 1u]) &&
         ('0' == pcPath[uI + 2u])) ||
        (dm__http_is_pct2e(pcPath, uLen, uI) && ((((uI + 3u) < uLen) && ('.' == pcPath[uI + 3u])) ||
                                                 dm__http_is_pct2e(pcPath, uLen, uI + 3u))))
    {
      return 0;
    }
  }
  return 1;
}

/* ============================ 动态缓冲与请求字段管理 ============================ */

static void dm__http_buf_free(dm_io dm__http_buf_st *pstBuf, dm_in int iSensitive)
{
  if (NULL != pstBuf->pu8Data)
  {
    if (0 != iSensitive)
    {
      dm_mem_zeroize(pstBuf->pu8Data, (size_t)pstBuf->u32Cap);
    }
    dm_free_tag(pstBuf->pu8Data);
    pstBuf->pu8Data = NULL;
  }
  pstBuf->u32Len = 0u;
  pstBuf->u32Cap = 0u;
}

static int dm__http_buf_append(dm_io dm__http_buf_st *pstBuf, dm_in const uint8 *pu8Data,
                               dm_in uint32 u32Add, dm_in int iSensitive)
{
  uint32 u32Need = 0u;

  if (0u == u32Add)
  {
    return DM_OK;
  }
  if (u32Add > (UINT_MAX - pstBuf->u32Len - 1u))
  {
    return DM_OVERFLOW;
  }
  u32Need = pstBuf->u32Len + u32Add + 1u;
  if (u32Need > pstBuf->u32Cap)
  {
    uint32 u32NewCap = (pstBuf->u32Cap > 0u) ? pstBuf->u32Cap : 128u;
    uint8 *pu8New = NULL;

    while (u32NewCap < u32Need)
    {
      u32NewCap = (u32NewCap > (UINT_MAX / 2u)) ? u32Need : (u32NewCap * 2u);
    }
    if ((0 != iSensitive) && (NULL != pstBuf->pu8Data))
    {
      pu8New = (uint8 *)dm_malloc_tag((size_t)u32NewCap, DM_MEM_TAG_HTTP);
      if (NULL != pu8New)
      {
        if (pstBuf->u32Len > 0u)
        {
          memcpy(pu8New, pstBuf->pu8Data, (size_t)pstBuf->u32Len);
        }
        dm_mem_zeroize(pstBuf->pu8Data, (size_t)pstBuf->u32Cap);
        dm_free_tag(pstBuf->pu8Data);
      }
    }
    else
    {
      pu8New = (NULL != pstBuf->pu8Data)
                   ? (uint8 *)dm_realloc_tag(pstBuf->pu8Data, (size_t)u32NewCap)
                   : (uint8 *)dm_malloc_tag((size_t)u32NewCap, DM_MEM_TAG_HTTP);
    }
    if (NULL == pu8New)
    {
      return DM_ALLOC;
    }
    pstBuf->pu8Data = pu8New;
    pstBuf->u32Cap = u32NewCap;
  }
  memcpy(pstBuf->pu8Data + pstBuf->u32Len, pu8Data, (size_t)u32Add);
  pstBuf->u32Len += u32Add;
  pstBuf->pu8Data[pstBuf->u32Len] = '\0';
  return DM_OK;
}

static char *dm__http_strdup_tag(dm_in const char *pcSrc, dm_in uint32 u32Len)
{
  char *pcCopy = (char *)dm_malloc_tag((size_t)u32Len + 1u, DM_MEM_TAG_HTTP);

  if (NULL != pcCopy)
  {
    if (u32Len > 0u)
    {
      memcpy(pcCopy, pcSrc, (size_t)u32Len);
    }
    pcCopy[u32Len] = '\0';
  }
  return pcCopy;
}

static void dm__http_str_free(dm_io char **ppcStr, dm_in int iSensitive)
{
  if ((NULL != ppcStr) && (NULL != *ppcStr))
  {
    if (0 != iSensitive)
    {
      dm_mem_zeroize(*ppcStr, strlen(*ppcStr));
    }
    dm_free_tag(*ppcStr);
    *ppcStr = NULL;
  }
}

static void dm__http_read_stop(dm_io dm__http_conn_st *pstConn)
{
  if (0u == pstConn->u8ReadStopped)
  {
    pstConn->u8ReadStopped = 1u;
    (void)dm_read_stop((dm_stream_st *)&pstConn->stTcp);
  }
}

static void dm__http_finish_stream(dm_io dm__http_conn_st *pstConn, dm_in int iRc)
{
  if (0u != pstConn->u8StreamActive)
  {
    void *pvCtx = pstConn->pvStreamCtx;
    dm_http_stream_end_cb pfEnd =
        (NULL != pstConn->pstStreamRoute) ? pstConn->pstStreamRoute->pfStreamEnd : NULL;
    pstConn->u8StreamActive = 0u;
    pstConn->pvStreamCtx = NULL;
    pstConn->pstStreamRoute = NULL;
    if (NULL != pfEnd)
    {
      pfEnd(pvCtx, iRc);
    }
  }
}

static void dm__http_req_reset(dm_io dm__http_conn_st *pstConn)
{
  char **appcPlain[] = {&pstConn->pcHost,    &pstConn->pcOrigin,     &pstConn->pcContentType,
                        &pstConn->pcUpgrade, &pstConn->pcConnection, &pstConn->pcWsKey,
                        &pstConn->pcWsVer,   &pstConn->pcPath,       &pstConn->pcQuery};
  uint32 u32I = 0u;

  dm__http_finish_stream(pstConn, DM_IO);
  dm__http_buf_free(&pstConn->stUrl, 0);
  dm__http_buf_free(&pstConn->stHdrField, 0);
  dm__http_buf_free(&pstConn->stHdrVal, 1);
  dm__http_buf_free(&pstConn->stBody, 0);
  dm__http_str_free(&pstConn->pcAuth, 1);
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(appcPlain); u32I++)
  {
    dm__http_str_free(appcPlain[u32I], 0);
  }
  for (u32I = 0u; u32I < pstConn->u32ExtHdrCount; u32I++)
  {
    dm__http_str_free(&pstConn->apcExtHdrName[u32I], 0);
    dm__http_str_free(&pstConn->apcExtHdrVal[u32I], 1);
  }
  pstConn->u32ExtHdrCount = 0u;
  pstConn->u64StreamRxBytes = 0u;
  pstConn->u32HeadBytes = 0u;
  pstConn->u32HeaderCount = 0u;
  pstConn->iHttpErrStatus = 0;
  pstConn->u8WantWsUpgrade = 0u;
}

/* ============ 共享单定时器（Slowloris 头部超时与 RFC 7230 §6.6 排空超时） ============ */

static void dm__http_ensure_lists(void)
{
  if (0u == g_u8HttpListsInited)
  {
    dm_list_init(&g_stHttpConns);
    dm_list_init(&g_stHttpHeadList);
    g_u8HttpListsInited = 1u;
  }
}

static void dm__http_on_timer_close(dm_in dm_handle_st *pstHandle)
{
  dm_free_tag(pstHandle);
}

static void dm__http_maybe_destroy_timer(void)
{
  if ((0u == g_u32HttpEpCount) && (0u == g_u32HttpConnCount) && (NULL != g_pstHttpTimer))
  {
    dm_timer_st *pstTimer = g_pstHttpTimer;
    g_pstHttpTimer = NULL;
    (void)dm_timer_stop(pstTimer);
    if (!dm_is_closing((dm_handle_st *)pstTimer))
    {
      dm_close((dm_handle_st *)pstTimer, dm__http_on_timer_close);
    }
  }
}

static void dm__http_head_wait_del(dm_io dm__http_conn_st *pstConn)
{
  if (0u != pstConn->u8InHeadList)
  {
    dm_list_del_node(&pstConn->stHeadNode);
    dm_list_node_init(&pstConn->stHeadNode);
    pstConn->u8InHeadList = 0u;
    dm__http_timer_refresh();
  }
}

static void dm__http_timer_wait_add(dm_io dm__http_conn_st *pstConn, dm_in uint32 u32TimeoutMs)
{
  dm__http_ensure_lists();
  if (0u != pstConn->u8InHeadList)
  {
    dm_list_del_node(&pstConn->stHeadNode);
  }
  pstConn->u64HeadDeadlineMs = dm_now(dm_default_loop()) + (uint64)u32TimeoutMs;
  dm_list_add_tail(&g_stHttpHeadList, &pstConn->stHeadNode);
  pstConn->u8InHeadList = 1u;
  dm__http_timer_refresh();
}

static void dm__http_head_wait_add(dm_io dm__http_conn_st *pstConn)
{
  dm__http_timer_wait_add(pstConn, g_stHttpOpt.u32HeaderTimeoutMs);
}

static void dm__http_on_timer(dm_in dm_timer_st *pstTimer)
{
  uint64 u64Now = dm_now(dm_default_loop());
  dm_list_node_st *pstNode = NULL;
  dm_list_node_st *pstNext = NULL;

  (void)pstTimer;
  if (0u == g_u8HttpListsInited)
  {
    return;
  }
  DM_LIST_FOREACH_SAFE(&g_stHttpHeadList, pstNode, pstNext)
  {
    dm__http_conn_st *pstConn = DM_LIST_ENTRY(pstNode, dm__http_conn_st, stHeadNode);
    int iHeadExp = (DM__HTTP_ST_HEAD == pstConn->u8State) && (0u == pstConn->u8AwaitingReply);
    int iLingerExp = (DM__HTTP_ST_CLOSING == pstConn->u8State) && (0u != pstConn->u8ShuttingDown);
    if ((u64Now >= pstConn->u64HeadDeadlineMs) && (iHeadExp || iLingerExp))
    {
      dm__http_head_wait_del(pstConn);
      dm__http_close_conn_inner(pstConn, iHeadExp ? DM_TIMEOUT : pstConn->iCloseReason);
    }
  }
  dm__http_timer_refresh();
}

static void dm__http_timer_refresh(void)
{
  dm_loop_st *pstLoop = dm_default_loop();
  dm_list_node_st *pstNode = NULL;
  uint64 u64Min = 0u;
  int iHas = 0;

  if ((0u == g_u8HttpListsInited) || dm_list_is_empty(&g_stHttpHeadList))
  {
    if (NULL != g_pstHttpTimer)
    {
      (void)dm_timer_stop(g_pstHttpTimer);
    }
    return;
  }
  if (NULL == g_pstHttpTimer)
  {
    g_pstHttpTimer = (dm_timer_st *)dm_malloc_tag(sizeof(dm_timer_st), DM_MEM_TAG_HTTP);
    if (NULL == g_pstHttpTimer)
    {
      return;
    }
    if (DM_SUCCESS != dm_timer_init(pstLoop, g_pstHttpTimer))
    {
      dm_free_tag(g_pstHttpTimer);
      g_pstHttpTimer = NULL;
      return;
    }
  }
  DM_LIST_FOREACH(&g_stHttpHeadList, pstNode)
  {
    dm__http_conn_st *pstConn = DM_LIST_ENTRY(pstNode, dm__http_conn_st, stHeadNode);
    if ((!iHas) || (pstConn->u64HeadDeadlineMs < u64Min))
    {
      u64Min = pstConn->u64HeadDeadlineMs;
      iHas = 1;
    }
  }
  if (iHas)
  {
    uint64 u64Now = dm_now(pstLoop);
    uint64 u64Delay = (u64Min > u64Now) ? (u64Min - u64Now) : 0u;
    (void)dm_timer_start(g_pstHttpTimer, dm__http_on_timer, u64Delay, 0u);
  }
}

/* ============================ 连接查找、底层写入与关闭 ============================ */

static dm__http_conn_st *dm__http_conn_find(dm_in dm_conn_id_t u64ConnID)
{
  dm_list_node_st *pstNode = NULL;

  if ((0u == g_u8HttpListsInited) || (DM_CONN_ID_INVALID == u64ConnID))
  {
    return NULL;
  }
  DM_LIST_FOREACH(&g_stHttpConns, pstNode)
  {
    dm__http_conn_st *pstConn = DM_LIST_ENTRY(pstNode, dm__http_conn_st, stConnNode);
    if (pstConn->u64ConnID == u64ConnID)
    {
      return pstConn;
    }
  }
  return NULL;
}

static void dm__http_on_shutdown(dm_in dm_shutdown_st *pstReq, dm_in int iStatus)
{
  dm__http_shutdown_st *pstSd = (dm__http_shutdown_st *)pstReq->data;
  dm__http_conn_st *pstConn = NULL;
  int iReason = DM_SUCCESS;

  if (NULL == pstSd)
  {
    return;
  }
  pstConn = dm__http_conn_find(pstSd->u64ConnID);
  iReason = pstSd->iCloseReason;
  dm_free_tag(pstSd);
  if ((NULL == pstConn) || (0u != pstConn->u8Closing))
  {
    return;
  }
  pstConn->u8ShutdownDone = 1u;
  if ((DM_SUCCESS != iStatus) || (0u != pstConn->u8PeerEof) || (0u != pstConn->u8ReadStopped))
  {
    dm__http_close_conn_inner(pstConn, iReason);
    return;
  }
  dm__http_timer_wait_add(pstConn, DM__HTTP_LINGER_MS);
}

static void dm__http_graceful_close(dm_io dm__http_conn_st *pstConn, dm_in int iReason)
{
  dm__http_shutdown_st *pstSd = NULL;

  if ((NULL == pstConn) || (0u != pstConn->u8Closing) || (0u != pstConn->u8ShuttingDown))
  {
    return;
  }
  pstConn->u8ShuttingDown = 1u;
  pstConn->u8ShutdownDone = 0u;
  pstConn->iCloseReason = iReason;
  pstConn->u8State = DM__HTTP_ST_CLOSING;
  dm__http_head_wait_del(pstConn);
  if ((0u == pstConn->u8PeerEof) && (0u != pstConn->u8ReadStopped) &&
      (DM_SUCCESS ==
       dm_read_start((dm_stream_st *)&pstConn->stTcp, dm__http_on_alloc, dm__http_on_read)))
  {
    pstConn->u8ReadStopped = 0u;
  }
  pstSd = (dm__http_shutdown_st *)dm_malloc_tag(sizeof(dm__http_shutdown_st), DM_MEM_TAG_HTTP);
  if (NULL == pstSd)
  {
    dm__http_close_conn_inner(pstConn, iReason);
    return;
  }
  memset(pstSd, 0, sizeof(*pstSd));
  pstSd->u64ConnID = pstConn->u64ConnID;
  pstSd->iCloseReason = iReason;
  pstSd->stReq.data = pstSd;
  if (DM_SUCCESS !=
      dm_shutdown(&pstSd->stReq, (dm_stream_st *)&pstConn->stTcp, dm__http_on_shutdown))
  {
    dm_free_tag(pstSd);
    dm__http_close_conn_inner(pstConn, iReason);
  }
}

static void dm__http_on_write_done(dm_in dm_write_st *pstReq, dm_in int iStatus)
{
  dm__http_write_st *pstWrite = (dm__http_write_st *)pstReq->data;
  dm__http_conn_st *pstConn = NULL;
  int iCloseReason = DM_SUCCESS;
  uint8 u8CloseAfter = 0u;

  if (NULL == pstWrite)
  {
    return;
  }
  pstConn = dm__http_conn_find(pstWrite->u64ConnID);
  iCloseReason = pstWrite->iCloseReason;
  u8CloseAfter = pstWrite->u8CloseAfter;
  dm_free_tag(pstWrite);
  if (NULL == pstConn)
  {
    return;
  }
  if (pstConn->u32PendingWrites > 0u)
  {
    pstConn->u32PendingWrites--;
  }
  if (0u != u8CloseAfter)
  {
    if (DM_SUCCESS == iStatus)
    {
      dm__http_graceful_close(pstConn, iCloseReason);
    }
    else
    {
      dm__http_close_conn_inner(pstConn, iCloseReason);
    }
  }
  else if ((0u != pstConn->u8PeerEof) && (0u == pstConn->u8AwaitingReply) &&
           (0u == pstConn->u32PendingWrites) && (DM__HTTP_ST_SSE != pstConn->u8State) &&
           (DM__HTTP_ST_WS != pstConn->u8State))
  {
    dm__http_graceful_close(pstConn, DM_EOF);
  }
}

static int dm__http_write_submit(dm_io dm__http_conn_st *pstConn, dm_io dm__http_write_st *pstWrite,
                                 dm_in uint32 u32Total, dm_in uint8 u8CloseAfter,
                                 dm_in int iCloseReason)
{
  dm_buf_st stBuf = dm_buf_init((char *)pstWrite->au8Data, u32Total);
  int iRc = DM_OK;

  memset(&pstWrite->stReq, 0, sizeof(pstWrite->stReq));
  pstWrite->u64ConnID = pstConn->u64ConnID;
  pstWrite->iCloseReason = iCloseReason;
  pstWrite->u8CloseAfter = u8CloseAfter;
  pstWrite->stReq.data = pstWrite;
  iRc = dm_write(&pstWrite->stReq, (dm_stream_st *)&pstConn->stTcp, &stBuf, 1u,
                 dm__http_on_write_done);
  if (DM_SUCCESS != iRc)
  {
    dm_free_tag(pstWrite);
    return iRc;
  }
  pstConn->u32PendingWrites++;
  return DM_OK;
}

static int dm__http_write_buf(dm_io dm__http_conn_st *pstConn, dm_in const uint8 *pu8Data,
                              dm_in uint32 u32Len)
{
  dm__http_write_st *pstWrite = NULL;

  if (pstConn->stTcp.write_queue_size >= DM__HTTP_TX_HIGH_WATER)
  {
    return DM_BUSY;
  }
  if (0u == u32Len)
  {
    return DM_OK;
  }
  pstWrite = (dm__http_write_st *)dm_malloc_tag(sizeof(dm__http_write_st) + (size_t)u32Len,
                                                DM_MEM_TAG_HTTP);
  if (NULL == pstWrite)
  {
    return DM_ALLOC;
  }
  memcpy(pstWrite->au8Data, pu8Data, (size_t)u32Len);
  return dm__http_write_submit(pstConn, pstWrite, u32Len, 0u, 0);
}

static const char *dm__http_status_text(dm_in int iStatus)
{
  static const int s_aiCodes[] = {101, 200, 201, 204, 400, 401, 403, 404, 405,
                                  408, 409, 413, 422, 431, 500, 502, 503, 504};
  static const char *const s_apcTexts[] = {"Switching Protocols",
                                           "OK",
                                           "Created",
                                           "No Content",
                                           "Bad Request",
                                           "Unauthorized",
                                           "Forbidden",
                                           "Not Found",
                                           "Method Not Allowed",
                                           "Request Timeout",
                                           "Conflict",
                                           "Payload Too Large",
                                           "Unprocessable Entity",
                                           "Request Header Fields Too Large",
                                           "Internal Server Error",
                                           "Bad Gateway",
                                           "Service Unavailable",
                                           "Gateway Timeout"};
  size_t uI = 0u;

  for (uI = 0u; uI < ARRAY_SIZE(s_aiCodes); uI++)
  {
    if (s_aiCodes[uI] == iStatus)
    {
      return s_apcTexts[uI];
    }
  }
  return "OK";
}

static int dm__http_hdr_name_is_valid(dm_in const char *pcName, dm_out size_t *puLen)
{
  size_t uI = 0u;

  if ((NULL == pcName) || ('\0' == pcName[0]))
  {
    return 0;
  }
  for (uI = 0u; '\0' != pcName[uI]; uI++)
  {
    uint8 u8Ch = (uint8)pcName[uI];
    int iAlnum = ((u8Ch >= (uint8)'A') && (u8Ch <= (uint8)'Z')) ||
                 ((u8Ch >= (uint8)'a') && (u8Ch <= (uint8)'z')) ||
                 ((u8Ch >= (uint8)'0') && (u8Ch <= (uint8)'9'));
    if ((!iAlnum) && (NULL == strchr("!#$%&'*+-.^_`|~", (int)u8Ch)))
    {
      return 0;
    }
  }
  if ((0 == dm__http_strcasecmp(pcName, "content-length")) ||
      (0 == dm__http_strcasecmp(pcName, "transfer-encoding")) ||
      (0 == dm__http_strcasecmp(pcName, "connection")) ||
      (0 == dm__http_strcasecmp(pcName, "content-type")))
  {
    return 0;
  }
  *puLen = uI;
  return 1;
}

static int dm__http_hdr_val_is_valid(dm_in const char *pcVal, dm_out size_t *puLen)
{
  size_t uI = 0u;

  if (NULL == pcVal)
  {
    return 0;
  }
  for (uI = 0u; '\0' != pcVal[uI]; uI++)
  {
    uint8 u8Ch = (uint8)pcVal[uI];
    if (((u8Ch < 0x20u) && (0x09u != u8Ch)) || (0x7Fu == u8Ch))
    {
      return 0;
    }
  }
  if (NULL != puLen)
  {
    *puLen = uI;
  }
  return 1;
}

static int dm__http_resp_fmt_base(dm_out char *pcDst, dm_in size_t uCap,
                                  dm_in const dm_http_resp_st *pstResp, dm_in const char *pcConnHdr)
{
  const char *pcCt = ((NULL != pstResp->pcContentType) && ('\0' != pstResp->pcContentType[0]))
                         ? pstResp->pcContentType
                         : "application/octet-stream";

  return snprintf(pcDst, uCap,
                  "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\nConnection: %s\r\n",
                  pstResp->iStatus, dm__http_status_text(pstResp->iStatus), pcCt,
                  pstResp->u32BodyLen, pcConnHdr);
}

static int dm__http_resp_validate_len(dm_in const dm_http_resp_st *pstResp,
                                      dm_in const char *pcConnHdr, dm_out int *piBaseLen,
                                      dm_out size_t *puHdrLen)
{
  size_t uHdrLen = 0u;
  int iBaseLen = 0;
  uint32 u32I = 0u;

  if ((NULL == pstResp) || (pstResp->iStatus < 100) || (pstResp->iStatus > 599) ||
      ((pstResp->u32BodyLen > 0u) && (NULL == pstResp->pvBody)) ||
      ((pstResp->u32ExtraHdrCount > 0u) && (NULL == pstResp->pastExtraHdrs)))
  {
    return DM_INVALID;
  }
  if ((NULL != pstResp->pcContentType) && ('\0' != pstResp->pcContentType[0]) &&
      (!dm__http_hdr_val_is_valid(pstResp->pcContentType, NULL)))
  {
    return DM_INVALID;
  }
  iBaseLen = dm__http_resp_fmt_base(NULL, 0u, pstResp, pcConnHdr);
  if ((iBaseLen < 0) || ((size_t)iBaseLen > (DM_HTTP_MAX_HEADER_BYTES - 2u)))
  {
    return DM_OVERFLOW;
  }
  uHdrLen = (size_t)iBaseLen;
  for (u32I = 0u; u32I < pstResp->u32ExtraHdrCount; u32I++)
  {
    size_t uNameLen = 0u;
    size_t uValLen = 0u;

    if ((!dm__http_hdr_name_is_valid(pstResp->pastExtraHdrs[u32I].pcName, &uNameLen)) ||
        (!dm__http_hdr_val_is_valid(pstResp->pastExtraHdrs[u32I].pcValue, &uValLen)))
    {
      return DM_INVALID;
    }
    if ((uNameLen > DM_HTTP_MAX_HEADER_BYTES) || (uValLen > DM_HTTP_MAX_HEADER_BYTES) ||
        ((uNameLen + uValLen + 4u) > ((DM_HTTP_MAX_HEADER_BYTES - 2u) - uHdrLen)))
    {
      return DM_OVERFLOW;
    }
    uHdrLen += uNameLen + uValLen + 4u;
  }
  *piBaseLen = iBaseLen;
  *puHdrLen = uHdrLen + 2u;
  return DM_OK;
}

static int dm__http_reply_ex_conn(dm_io dm__http_conn_st *pstConn,
                                  dm_in const dm_http_resp_st *pstResp, dm_in uint8 u8ForceClose)
{
  uint8 u8WantClose =
      ((NULL != pstConn) && (0u != pstConn->u8PeerEof) && (0u == u8ForceClose)) ? 1u : u8ForceClose;
  const char *pcConnHdr =
      ((NULL != pstConn) && (0u == u8WantClose) && (DM_FALSE != pstConn->bKeepAlive)) ? "keep-alive"
                                                                                      : "close";
  uint8 u8Close =
      ((0u != u8WantClose) || (NULL == pstConn) || (DM_FALSE == pstConn->bKeepAlive)) ? 1u : 0u;
  dm__http_write_st *pstWrite = NULL;
  int iBaseLen = 0;
  size_t uHdrLen = 0u;
  uint32 u32Total = 0u;
  size_t uOff = 0u;
  uint32 u32I = 0u;
  int iWritten = 0;
  int iRc = dm__http_resp_validate_len(pstResp, pcConnHdr, &iBaseLen, &uHdrLen);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if ((NULL == pstConn) || (0u != pstConn->u8Closing) || (0u != pstConn->u8ShuttingDown) ||
      ((DM__HTTP_ST_HEAD != pstConn->u8State) && (DM__HTTP_ST_BODY != pstConn->u8State)))
  {
    return DM_LINK_ERR_STATE;
  }
  if ((0u == u8Close) && (pstConn->stTcp.write_queue_size >= DM__HTTP_TX_HIGH_WATER))
  {
    return DM_BUSY;
  }
  if (pstResp->u32BodyLen > (UINT_MAX - (uint32)uHdrLen))
  {
    return DM_RANGE;
  }
  u32Total = (uint32)uHdrLen + pstResp->u32BodyLen;
  pstWrite = (dm__http_write_st *)dm_malloc_tag(sizeof(dm__http_write_st) + (size_t)u32Total,
                                                DM_MEM_TAG_HTTP);
  if (NULL == pstWrite)
  {
    return DM_ALLOC;
  }
  iWritten =
      dm__http_resp_fmt_base((char *)pstWrite->au8Data, (size_t)iBaseLen + 1u, pstResp, pcConnHdr);
  if (iWritten != iBaseLen)
  {
    dm_free_tag(pstWrite);
    return DM_OVERFLOW;
  }
  uOff = (size_t)iWritten;
  for (u32I = 0u; u32I < pstResp->u32ExtraHdrCount; u32I++)
  {
    const dm_http_hdr_kv_st *pstKv = &pstResp->pastExtraHdrs[u32I];
    size_t uNLen = strlen(pstKv->pcName);
    size_t uVLen = strlen(pstKv->pcValue);

    memcpy(pstWrite->au8Data + uOff, pstKv->pcName, uNLen);
    memcpy(pstWrite->au8Data + uOff + uNLen, ": ", 2u);
    uOff += uNLen + 2u;
    if (uVLen > 0u)
    {
      memcpy(pstWrite->au8Data + uOff, pstKv->pcValue, uVLen);
      uOff += uVLen;
    }
    memcpy(pstWrite->au8Data + uOff, "\r\n", 2u);
    uOff += 2u;
  }
  memcpy(pstWrite->au8Data + uOff, "\r\n", 2u);
  uOff += 2u;
  if (pstResp->u32BodyLen > 0u)
  {
    memcpy(pstWrite->au8Data + uOff, pstResp->pvBody, (size_t)pstResp->u32BodyLen);
  }
  iRc = dm__http_write_submit(pstConn, pstWrite, u32Total, u8Close,
                              (2u == u8ForceClose) ? DM_HTTP_BAD_REQ : DM_SUCCESS);
  if (DM_OK == iRc)
  {
    pstConn->u8Replied = 1u;
    if (0u != u8Close)
    {
      pstConn->u8AwaitingReply = 0u;
      pstConn->u8State = DM__HTTP_ST_CLOSING;
      dm__http_head_wait_del(pstConn);
    }
    else if (0u != pstConn->u8AwaitingReply)
    {
      dm__http_resume_after_async(pstConn);
    }
  }
  return iRc;
}

static int dm__http_reply_conn(dm_io dm__http_conn_st *pstConn, dm_in int iStatus,
                               dm_in const char *pcContentType, dm_in const void *pvBody,
                               dm_in uint32 u32Len, dm_in uint8 u8ForceClose)
{
  dm_http_resp_st stResp = {
      .iStatus = iStatus, .pcContentType = pcContentType, .pvBody = pvBody, .u32BodyLen = u32Len};
  return dm__http_reply_ex_conn(pstConn, &stResp, u8ForceClose);
}

static void dm__http_send_err_close(dm_io dm__http_conn_st *pstConn, dm_in int iStatus)
{
  const char *pcMsg = dm__http_status_text(iStatus);
  int iRc = DM_OK;

  if ((NULL == pstConn) || (0u != pstConn->u8Closing) || (DM__HTTP_ST_CLOSING == pstConn->u8State))
  {
    return;
  }
  iRc = dm__http_reply_conn(pstConn, iStatus, "text/plain", pcMsg, (uint32)strlen(pcMsg), 2u);
  if (DM_OK != iRc)
  {
    dm__http_close_conn_inner(pstConn, DM_HTTP_BAD_REQ);
  }
}

static void dm__http_on_conn_close(dm_in dm_handle_st *pstHandle)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstHandle;
  dm_conn_id_t u64ID = pstConn->u64ConnID;
  const dm_link_proto_up_st *pstUp = pstConn->pstUp;
  int iReason = pstConn->iCloseReason;
  uint8 u8Opened = pstConn->u8Opened;

  dm__http_head_wait_del(pstConn);
  if (0u != pstConn->u8InConnList)
  {
    dm_list_del_node(&pstConn->stConnNode);
    pstConn->u8InConnList = 0u;
  }
  if (NULL != pstConn->pvWsSess)
  {
    dm__ws_session_close(pstConn->pvWsSess, iReason);
    pstConn->pvWsSess = NULL;
  }
  dm__http_req_reset(pstConn);
  dm__http_buf_free(&pstConn->stPendingRx, 1);
  dm_free_tag(pstConn);
  if (g_u32HttpConnCount > 0u)
  {
    g_u32HttpConnCount--;
  }
  dm__http_maybe_destroy_timer();
  if ((0u != u8Opened) && (NULL != pstUp) && (NULL != pstUp->pfOnClose))
  {
    pstUp->pfOnClose(u64ID, iReason);
  }
}

static void dm__http_close_conn_inner(dm_io dm__http_conn_st *pstConn, dm_in int iReason)
{
  if ((NULL == pstConn) || (0u != pstConn->u8Closing))
  {
    return;
  }
  pstConn->u8Closing = 1u;
  pstConn->u8State = DM__HTTP_ST_CLOSING;
  pstConn->iCloseReason = iReason;
  if (NULL != pstConn->pvWsSess)
  {
    dm__ws_session_mark_closing(pstConn->pvWsSess);
  }
  dm__http_head_wait_del(pstConn);
  if (!dm_is_closing((dm_handle_st *)&pstConn->stTcp))
  {
    dm_close((dm_handle_st *)&pstConn->stTcp, dm__http_on_conn_close);
  }
}

uint32 dm__http_max_ws_frame_get(void)
{
  return g_stHttpOpt.u32MaxWsFrameBytes;
}

void dm__http_conn_close_by_id(dm_in dm_conn_id_t u64ConnID, dm_in int iReason)
{
  dm__http_conn_st *pstConn = dm__http_conn_find(u64ConnID);

  if (NULL != pstConn)
  {
    dm__http_close_conn_inner(pstConn, iReason);
  }
}

/* ============================ llhttp 解析回调 ============================ */

static int dm__http_fail(dm_io dm__http_conn_st *pstConn, dm_in int iStatus)
{
  pstConn->iHttpErrStatus = iStatus;
  return HPE_USER;
}

static int dm__http_add_head_bytes(dm_io dm__http_conn_st *pstConn, dm_in size_t uAdd)
{
  if ((uAdd > (size_t)g_stHttpOpt.u32MaxHeaderBytes) ||
      (pstConn->u32HeadBytes > (g_stHttpOpt.u32MaxHeaderBytes - (uint32)uAdd)))
  {
    return dm__http_fail(pstConn, 431);
  }
  pstConn->u32HeadBytes += (uint32)uAdd;
  return HPE_OK;
}

static int dm__http_cb_msg_begin(dm_io llhttp_t *pstParser)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;

  if ((0u != pstConn->u8Closing) || (0u != pstConn->u8AwaitingReply) ||
      ((DM__HTTP_ST_HEAD != pstConn->u8State) && (DM__HTTP_ST_BODY != pstConn->u8State)))
  {
    return HPE_PAUSED;
  }
  dm__http_req_reset(pstConn);
  pstConn->u8State = DM__HTTP_ST_HEAD;
  return HPE_OK;
}

static int dm__http_append_head_buf(dm_io dm__http_conn_st *pstConn, dm_io dm__http_buf_st *pstBuf,
                                    dm_in const char *pcAt, dm_in size_t uLen, dm_in int iSens)
{
  if (HPE_OK != dm__http_add_head_bytes(pstConn, uLen))
  {
    return HPE_USER;
  }
  if (DM_OK != dm__http_buf_append(pstBuf, (const uint8 *)pcAt, (uint32)uLen, iSens))
  {
    return dm__http_fail(pstConn, 500);
  }
  return HPE_OK;
}

static int dm__http_cb_url(dm_io llhttp_t *pstParser, dm_in const char *pcAt, dm_in size_t uLen)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;
  return dm__http_append_head_buf(pstConn, &pstConn->stUrl, pcAt, uLen, 0);
}

static int dm__http_cb_hdr_field(dm_io llhttp_t *pstParser, dm_in const char *pcAt,
                                 dm_in size_t uLen)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;
  return dm__http_append_head_buf(pstConn, &pstConn->stHdrField, pcAt, uLen, 0);
}

static int dm__http_cb_hdr_field_done(dm_io llhttp_t *pstParser)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;

  pstConn->u32HeaderCount++;
  if (pstConn->u32HeaderCount > DM__HTTP_MAX_HEADERS)
  {
    return dm__http_fail(pstConn, 431);
  }
  return dm__http_add_head_bytes(pstConn, 4u);
}

static int dm__http_cb_hdr_val(dm_io llhttp_t *pstParser, dm_in const char *pcAt, dm_in size_t uLen)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;
  return dm__http_append_head_buf(pstConn, &pstConn->stHdrVal, pcAt, uLen, 1);
}

static int dm__http_save_header(dm_io dm__http_conn_st *pstConn, dm_in const char *pcField,
                                dm_in const char *pcVal, dm_in uint32 u32ValLen)
{
  static const char *const s_apcNames[] = {
      "origin",     "authorization",     "content-type",         "upgrade",
      "connection", "sec-websocket-key", "sec-websocket-version"};
  char **appcSlots[] = {&pstConn->pcOrigin,  &pstConn->pcAuth,       &pstConn->pcContentType,
                        &pstConn->pcUpgrade, &pstConn->pcConnection, &pstConn->pcWsKey,
                        &pstConn->pcWsVer};
  char **ppcTarget = NULL;
  int iSens = 0;
  size_t uI = 0u;

  if (0 == dm__http_strcasecmp(pcField, "host"))
  {
    if (NULL != pstConn->pcHost)
    {
      return dm__http_fail(pstConn, 400);
    }
    ppcTarget = &pstConn->pcHost;
  }
  for (uI = 0u; (NULL == ppcTarget) && (uI < ARRAY_SIZE(s_apcNames)); uI++)
  {
    if (0 == dm__http_strcasecmp(pcField, s_apcNames[uI]))
    {
      ppcTarget = appcSlots[uI];
      iSens = (1u == uI) ? 1 : 0;
    }
  }
  if (NULL != ppcTarget)
  {
    dm__http_str_free(ppcTarget, iSens);
    *ppcTarget = dm__http_strdup_tag(pcVal, u32ValLen);
  }
  else if ((0 == dm__http_strncasecmp(pcField, "x-", 2u)) &&
           (pstConn->u32ExtHdrCount < DM_HTTP_CUSTOM_HDR_MAX))
  {
    uint32 u32Idx = pstConn->u32ExtHdrCount;
    pstConn->apcExtHdrName[u32Idx] = dm__http_strdup_tag(pcField, (uint32)strlen(pcField));
    pstConn->apcExtHdrVal[u32Idx] = dm__http_strdup_tag(pcVal, u32ValLen);
    if ((NULL != pstConn->apcExtHdrName[u32Idx]) && (NULL != pstConn->apcExtHdrVal[u32Idx]))
    {
      pstConn->u32ExtHdrCount++;
    }
    else
    {
      dm__http_str_free(&pstConn->apcExtHdrName[u32Idx], 0);
      dm__http_str_free(&pstConn->apcExtHdrVal[u32Idx], 1);
    }
  }
  return HPE_OK;
}

static int dm__http_cb_hdr_val_done(dm_io llhttp_t *pstParser)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;
  const char *pcField =
      (NULL != pstConn->stHdrField.pu8Data) ? (const char *)pstConn->stHdrField.pu8Data : "";
  const char *pcVal =
      (NULL != pstConn->stHdrVal.pu8Data) ? (const char *)pstConn->stHdrVal.pu8Data : "";
  int iRc = dm__http_save_header(pstConn, pcField, pcVal, pstConn->stHdrVal.u32Len);

  if ((NULL != pstConn->stHdrVal.pu8Data) && (pstConn->stHdrVal.u32Len > 0u))
  {
    dm_mem_zeroize(pstConn->stHdrVal.pu8Data, (size_t)pstConn->stHdrVal.u32Len);
  }
  pstConn->stHdrField.u32Len = 0u;
  pstConn->stHdrVal.u32Len = 0u;
  return iRc;
}

static int dm__http_split_url(dm_io dm__http_conn_st *pstConn)
{
  const char *pcRaw = (NULL != pstConn->stUrl.pu8Data) ? (const char *)pstConn->stUrl.pu8Data : "";
  uint32 u32RawLen = pstConn->stUrl.u32Len;
  const char *pcQ = (u32RawLen > 0u) ? (const char *)memchr(pcRaw, '?', (size_t)u32RawLen) : NULL;
  uint32 u32PathLen = (NULL != pcQ) ? (uint32)(pcQ - pcRaw) : u32RawLen;

  if (!dm__http_path_is_safe(pcRaw, (size_t)u32PathLen))
  {
    return DM_HTTP_BAD_REQ;
  }
  pstConn->pcPath = dm__http_strdup_tag(pcRaw, u32PathLen);
  if (NULL == pstConn->pcPath)
  {
    return DM_ALLOC;
  }
  if ((NULL != pcQ) && ((u32PathLen + 1u) < u32RawLen))
  {
    pstConn->pcQuery = dm__http_strdup_tag(pcQ + 1u, u32RawLen - u32PathLen - 1u);
    if (NULL == pstConn->pcQuery)
    {
      return DM_ALLOC;
    }
  }
  return DM_OK;
}

static int dm__http_try_ws_upgrade(dm_io dm__http_conn_st *pstConn)
{
  char acAccept[32];
  char acResp[256];
  int iRespLen = 0;

  if (HTTP_GET != (llhttp_method_t)llhttp_get_method(&pstConn->stParser))
  {
    return dm__http_fail(pstConn, 405);
  }
  if ((NULL == pstConn->pcWsKey) || ('\0' == pstConn->pcWsKey[0]) || (NULL == pstConn->pcWsVer) ||
      (0 != strcmp(pstConn->pcWsVer, "13")) ||
      (!dm__http_has_token(pstConn->pcConnection, "upgrade")))
  {
    return dm__http_fail(pstConn, 400);
  }
  if (0 == dm__ws_has_route(pstConn->pcPath))
  {
    return dm__http_fail(pstConn, 404);
  }
  if (DM_OK != dm__ws_handshake_accept(pstConn->pcWsKey, acAccept, sizeof(acAccept)))
  {
    return dm__http_fail(pstConn, 400);
  }
  iRespLen = snprintf(acResp, sizeof(acResp),
                      "HTTP/1.1 101 Switching Protocols\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: %s\r\n\r\n",
                      acAccept);
  if ((iRespLen < 0) || ((size_t)iRespLen >= sizeof(acResp)) ||
      (DM_OK != dm__http_write_buf(pstConn, (const uint8 *)acResp, (uint32)iRespLen)))
  {
    return dm__http_fail(pstConn, 500);
  }
  pstConn->u8WantWsUpgrade = 1u;
  return 2; /* llhttp 返回 HPE_PAUSED_UPGRADE */
}

static dm__http_route_ent_st *dm__http_route_match(dm_in const char *pcPath);

static void dm__http_fill_req_view(dm_in dm__http_conn_st *pstConn, dm_in llhttp_t *pstParser,
                                   dm_out dm_http_req_st *pstReq,
                                   dm_out dm_http_hdr_kv_st astHdrs[DM__HTTP_REQ_HDR_VIEW_MAX])
{
  uint32 u32I = 0u;
  uint32 u32Count = 0u;

  memset(pstReq, 0, sizeof(*pstReq));
  pstReq->u64ConnID = pstConn->u64ConnID;
  pstReq->pcMethod = llhttp_method_name((llhttp_method_t)llhttp_get_method(pstParser));
  pstReq->pcPath = pstConn->pcPath;
  pstReq->pcQuery = pstConn->pcQuery;
  pstReq->pcAuthHeader = pstConn->pcAuth;
  pstReq->pcContentType = pstConn->pcContentType;
  pstReq->pcOrigin = pstConn->pcOrigin;
  pstReq->pu8Body = (pstConn->stBody.u32Len > 0u) ? pstConn->stBody.pu8Data : NULL;
  pstReq->u32BodyLen = pstConn->stBody.u32Len;
  pstReq->bHasContentLength =
      (0u != (pstParser->flags & (uint16)F_CONTENT_LENGTH)) ? DM_TRUE : DM_FALSE;
  pstReq->u64ContentLength =
      (DM_TRUE == pstReq->bHasContentLength) ? (uint64)pstParser->content_length : 0u;
  pstReq->bKeepAlive = pstConn->bKeepAlive;
  if (NULL != pstConn->pcHost)
  {
    astHdrs[u32Count].pcName = "Host";
    astHdrs[u32Count].pcValue = pstConn->pcHost;
    u32Count++;
  }
  for (u32I = 0u; (u32I < pstConn->u32ExtHdrCount) && (u32Count < DM__HTTP_REQ_HDR_VIEW_MAX);
       u32I++)
  {
    astHdrs[u32Count].pcName = pstConn->apcExtHdrName[u32I];
    astHdrs[u32Count].pcValue = pstConn->apcExtHdrVal[u32I];
    u32Count++;
  }
  pstReq->pastHeaders = (u32Count > 0u) ? astHdrs : NULL;
  pstReq->u32HeaderCount = u32Count;
}

static int dm__http_start_stream_route(dm_io dm__http_conn_st *pstConn, dm_io llhttp_t *pstParser,
                                       dm_io dm__http_route_ent_st *pstRoute)
{
  dm_http_req_st stReq;
  dm_http_hdr_kv_st astHdrs[DM__HTTP_REQ_HDR_VIEW_MAX];
  void *pvCtx = NULL;
  uint64 u64Cap = (pstRoute->u64MaxBodyBytes > 0u) ? pstRoute->u64MaxBodyBytes
                                                   : (uint64)g_stHttpOpt.u32MaxBodyBytes;
  int iHRc = DM_OK;

  if ((0u != (pstParser->flags & (uint16)F_CONTENT_LENGTH)) && (pstParser->content_length > u64Cap))
  {
    return dm__http_fail(pstConn, 413);
  }
  pstConn->bKeepAlive = (0 != llhttp_should_keep_alive(pstParser)) ? DM_TRUE : DM_FALSE;
  pstConn->u8State = DM__HTTP_ST_BODY;
  dm__http_fill_req_view(pstConn, pstParser, &stReq, astHdrs);
  iHRc = pstRoute->pfStreamHead(&stReq, pstRoute->pvUser, &pvCtx);
  if (DM_OK != iHRc)
  {
    if ((0u == pstConn->u8Closing) && (DM__HTTP_ST_CLOSING != pstConn->u8State))
    {
      pstConn->iHttpErrStatus = (DM_PERM == iHRc) ? 401 : ((DM_OVERFLOW == iHRc) ? 413 : 400);
    }
    return HPE_USER;
  }
  pstConn->pstStreamRoute = pstRoute;
  pstConn->pvStreamCtx = pvCtx;
  pstConn->u64StreamRxBytes = 0u;
  pstConn->u8StreamActive = 1u;
  return HPE_OK;
}

static int dm__http_cb_headers_complete(dm_io llhttp_t *pstParser)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;
  dm__http_route_ent_st *pstRoute = NULL;
  int iSplitRc = DM_OK;
  int iIsWs = 0;

  dm__http_head_wait_del(pstConn);
  iSplitRc = dm__http_split_url(pstConn);
  if (DM_OK != iSplitRc)
  {
    return dm__http_fail(pstConn, (DM_ALLOC == iSplitRc) ? 500 : 400);
  }
  if ((DM_FALSE != g_stHttpOpt.bLocalhostOnly) &&
      ((!dm__http_is_localhost_host(pstConn->pcHost)) ||
       ((NULL != pstConn->pcOrigin) && (!dm__http_is_localhost_origin(pstConn->pcOrigin)))))
  {
    return dm__http_fail(pstConn, 403);
  }
  iIsWs =
      (0u != llhttp_get_upgrade(pstParser)) ||
      ((NULL != pstConn->pcUpgrade) && (0 == dm__http_strcasecmp(pstConn->pcUpgrade, "websocket")));
  if (0 != iIsWs)
  {
    return dm__http_try_ws_upgrade(pstConn);
  }
  pstRoute = dm__http_route_match(pstConn->pcPath);
  if ((NULL != pstRoute) && (0u != pstRoute->u8IsStream))
  {
    return dm__http_start_stream_route(pstConn, pstParser, pstRoute);
  }
  if ((0u != (pstParser->flags & (uint16)F_CONTENT_LENGTH)) &&
      (pstParser->content_length > (uint64)g_stHttpOpt.u32MaxBodyBytes))
  {
    return dm__http_fail(pstConn, 413);
  }
  pstConn->u8State = DM__HTTP_ST_BODY;
  return HPE_OK;
}

static int dm__http_cb_body(dm_io llhttp_t *pstParser, dm_in const char *pcAt, dm_in size_t uLen)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;

  if ((0u != pstConn->u8StreamActive) && (NULL != pstConn->pstStreamRoute))
  {
    uint64 u64Cap = (pstConn->pstStreamRoute->u64MaxBodyBytes > 0u)
                        ? pstConn->pstStreamRoute->u64MaxBodyBytes
                        : (uint64)g_stHttpOpt.u32MaxBodyBytes;
    if (((uint64)uLen > u64Cap) || (pstConn->u64StreamRxBytes > (u64Cap - (uint64)uLen)))
    {
      return dm__http_fail(pstConn, 413);
    }
    pstConn->u64StreamRxBytes += (uint64)uLen;
    if ((NULL != pstConn->pstStreamRoute->pfStreamChunk) && (uLen > 0u) &&
        (DM_OK != pstConn->pstStreamRoute->pfStreamChunk(pstConn->pvStreamCtx, (const uint8 *)pcAt,
                                                         (uint32)uLen)))
    {
      return dm__http_fail(pstConn, 500);
    }
    return HPE_OK;
  }

  if ((uLen > (size_t)g_stHttpOpt.u32MaxBodyBytes) ||
      (pstConn->stBody.u32Len > (g_stHttpOpt.u32MaxBodyBytes - (uint32)uLen)))
  {
    return dm__http_fail(pstConn, 413);
  }
  if (DM_OK != dm__http_buf_append(&pstConn->stBody, (const uint8 *)pcAt, (uint32)uLen, 0))
  {
    return dm__http_fail(pstConn, 500);
  }
  return HPE_OK;
}

static dm__http_route_ent_st *dm__http_route_match(dm_in const char *pcPath)
{
  dm__http_route_ent_st *pstBest = NULL;
  uint32 u32BestLen = 0u;
  uint32 u32I = 0u;

  if (NULL == pcPath)
  {
    return NULL;
  }
  for (u32I = 0u; u32I < DM_HTTP_ROUTE_MAX; u32I++)
  {
    dm__http_route_ent_st *pstEnt = &g_astHttpRoutes[u32I];
    uint32 u32PLen = pstEnt->u32PrefixLen;

    if ((0u == pstEnt->u8Used) || (u32PLen <= u32BestLen))
    {
      continue;
    }
    if ((0 == strncmp(pcPath, pstEnt->acPrefix, (size_t)u32PLen)) &&
        (('/' == pstEnt->acPrefix[u32PLen - 1u]) || ('\0' == pcPath[u32PLen]) ||
         ('/' == pcPath[u32PLen])))
    {
      pstBest = pstEnt;
      u32BestLen = u32PLen;
    }
  }
  return pstBest;
}

static int dm__http_cb_msg_complete(dm_io llhttp_t *pstParser)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;
  dm__http_route_ent_st *pstRoute = NULL;
  dm_http_req_st stReq;

  if (0u != pstConn->u8WantWsUpgrade)
  {
    return HPE_OK;
  }
  pstConn->bKeepAlive = (0 != llhttp_should_keep_alive(pstParser)) ? DM_TRUE : DM_FALSE;
  pstConn->u8Replied = 0u;
  if (0u != pstConn->u8StreamActive)
  {
    dm__http_finish_stream(pstConn, DM_OK);
  }
  else
  {
    pstRoute = dm__http_route_match(pstConn->pcPath);
    if (NULL == pstRoute)
    {
      (void)dm__http_reply_conn(pstConn, 404, "text/plain", "Not Found", 9u, 0u);
    }
    else
    {
      dm_http_hdr_kv_st astHdrs[DM__HTTP_REQ_HDR_VIEW_MAX];
      dm__http_fill_req_view(pstConn, pstParser, &stReq, astHdrs);
      pstRoute->pfCb(&stReq, pstRoute->pvUser);
    }
  }
  dm__http_req_reset(pstConn);
  if ((0u != pstConn->u8Closing) || (DM__HTTP_ST_BODY != pstConn->u8State))
  {
    return HPE_PAUSED;
  }
  if (0u == pstConn->u8Replied)
  {
    pstConn->u8AwaitingReply = 1u;
    dm__http_head_wait_del(pstConn);
    return HPE_PAUSED;
  }
  pstConn->u8State = DM__HTTP_ST_HEAD;
  dm__http_head_wait_add(pstConn);
  return HPE_OK;
}

static void dm__http_settings_init_once(void)
{
  if (0u != g_u8HttpSettingsInited)
  {
    return;
  }
  llhttp_settings_init(&g_stHttpSettings);
  g_stHttpSettings.on_message_begin = dm__http_cb_msg_begin;
  g_stHttpSettings.on_url = dm__http_cb_url;
  g_stHttpSettings.on_header_field = dm__http_cb_hdr_field;
  g_stHttpSettings.on_header_field_complete = dm__http_cb_hdr_field_done;
  g_stHttpSettings.on_header_value = dm__http_cb_hdr_val;
  g_stHttpSettings.on_header_value_complete = dm__http_cb_hdr_val_done;
  g_stHttpSettings.on_headers_complete = dm__http_cb_headers_complete;
  g_stHttpSettings.on_body = dm__http_cb_body;
  g_stHttpSettings.on_message_complete = dm__http_cb_msg_complete;
  g_u8HttpSettingsInited = 1u;
}

/* ============================ TCP 收发与监听接入 dm_link ============================ */

static void dm__http_on_alloc(dm_in dm_handle_st *pstHandle, dm_in size_t uSuggested,
                              dm_out dm_buf_st *pstBuf)
{
  (void)pstHandle;
  (void)uSuggested;
  pstBuf->base = (char *)g_au8HttpScratch;
  pstBuf->len = sizeof(g_au8HttpScratch);
}

static void dm__http_finish_ws_upgrade(dm_io dm__http_conn_st *pstConn, dm_in const char *pcBase,
                                       dm_in size_t uTotalLen)
{
  const char *pcPos = llhttp_get_error_pos(&pstConn->stParser);
  const uint8 *pu8Left = NULL;
  uint32 u32Left = 0u;
  void *pvSess = NULL;

  if ((NULL != pcPos) && (pcPos >= pcBase) && ((size_t)(pcPos - pcBase) <= uTotalLen))
  {
    pu8Left = (const uint8 *)pcPos;
    u32Left = (uint32)(uTotalLen - (size_t)(pcPos - pcBase));
  }
  pvSess = dm__ws_session_open(pstConn->u64ConnID, pstConn->pcPath, (dm_stream_st *)&pstConn->stTcp,
                               pstConn);
  dm__http_req_reset(pstConn);
  if (NULL == pvSess)
  {
    dm__http_close_conn_inner(pstConn, DM_ALLOC);
    return;
  }
  pstConn->pvWsSess = pvSess;
  pstConn->u8State = DM__HTTP_ST_WS;
  if (u32Left > 0u)
  {
    (void)dm__ws_session_feed(pstConn->pvWsSess, pu8Left, u32Left);
  }
}

static void dm__http_stash_rx(dm_io dm__http_conn_st *pstConn, dm_in const char *pcData,
                              dm_in size_t uLen)
{
  if (DM_OK != dm__http_buf_append(&pstConn->stPendingRx, (const uint8 *)pcData, (uint32)uLen, 1))
  {
    dm__http_close_conn_inner(pstConn, DM_ALLOC);
    return;
  }
  dm__http_read_stop(pstConn);
}

static void dm__http_feed_parser(dm_io dm__http_conn_st *pstConn, dm_in const char *pcData,
                                 dm_in size_t uLen)
{
  llhttp_errno_t eErr = llhttp_execute(&pstConn->stParser, pcData, uLen);

  if (HPE_PAUSED == eErr)
  {
    if (0u != pstConn->u8AwaitingReply)
    {
      const char *pcPos = llhttp_get_error_pos(&pstConn->stParser);
      if ((NULL != pcPos) && (pcPos >= pcData) && ((size_t)(pcPos - pcData) < uLen))
      {
        dm__http_stash_rx(pstConn, pcPos, uLen - (size_t)(pcPos - pcData));
      }
    }
    return;
  }
  if ((HPE_PAUSED_UPGRADE == eErr) && (0u != pstConn->u8WantWsUpgrade))
  {
    dm__http_finish_ws_upgrade(pstConn, pcData, uLen);
    return;
  }
  if (HPE_OK != eErr)
  {
    int iStatus = (pstConn->iHttpErrStatus > 0) ? pstConn->iHttpErrStatus : 400;
    dm_link_wire_err_inc();
    dm__http_send_err_close(pstConn, iStatus);
  }
}

static void dm__http_resume_after_async(dm_io dm__http_conn_st *pstConn)
{
  pstConn->u8AwaitingReply = 0u;
  pstConn->u8State = DM__HTTP_ST_HEAD;
  llhttp_resume(&pstConn->stParser);
  dm__http_head_wait_add(pstConn);
  if ((0u != pstConn->u8ReadStopped) && (0u == pstConn->u8PeerEof))
  {
    int iReadRc =
        dm_read_start((dm_stream_st *)&pstConn->stTcp, dm__http_on_alloc, dm__http_on_read);
    pstConn->u8ReadStopped = 0u;
    if (DM_SUCCESS != iReadRc)
    {
      dm__http_close_conn_inner(pstConn, iReadRc);
      return;
    }
  }
  if (pstConn->stPendingRx.u32Len > 0u)
  {
    dm__http_buf_st stPend = pstConn->stPendingRx;
    memset(&pstConn->stPendingRx, 0, sizeof(pstConn->stPendingRx));
    dm__http_feed_parser(pstConn, (const char *)stPend.pu8Data, (size_t)stPend.u32Len);
    dm__http_buf_free(&stPend, 1);
  }
}

static void dm__http_on_read(dm_in dm_stream_st *pstStream, dm_in ssize_t iNRead,
                             dm_in const dm_buf_st *pstBuf)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstStream;

  if (iNRead < 0)
  {
    if ((DM_EOF == iNRead) && (DM__HTTP_ST_SSE != pstConn->u8State) &&
        (DM__HTTP_ST_WS != pstConn->u8State) &&
        ((0u != pstConn->u8AwaitingReply) || (pstConn->u32PendingWrites > 0u) ||
         ((0u != pstConn->u8ShuttingDown) && (0u == pstConn->u8ShutdownDone))))
    {
      pstConn->u8PeerEof = 1u;
      dm__http_read_stop(pstConn);
      return;
    }
    dm__http_close_conn_inner(pstConn,
                              ((0u != pstConn->u8ShuttingDown) && (0u != pstConn->u8ShutdownDone))
                                  ? pstConn->iCloseReason
                                  : (int)iNRead);
    return;
  }
  if ((0 == iNRead) || (0u != pstConn->u8Closing) || (0u != pstConn->u8ShuttingDown) ||
      (DM__HTTP_ST_CLOSING == pstConn->u8State) || (DM__HTTP_ST_SSE == pstConn->u8State))
  {
    return;
  }
  if (DM__HTTP_ST_WS == pstConn->u8State)
  {
    (void)dm__ws_session_feed(pstConn->pvWsSess, (const uint8 *)pstBuf->base, (uint32)iNRead);
    return;
  }
  if (0u != pstConn->u8AwaitingReply)
  {
    dm__http_stash_rx(pstConn, pstBuf->base, (size_t)iNRead);
    return;
  }
  dm__http_feed_parser(pstConn, pstBuf->base, (size_t)iNRead);
}

static int dm__http_parse_addr(dm_in const char *pcAddr, dm_in uint16 u16Port,
                               dm_out struct sockaddr_storage *pstOut, dm_out int *piIsV6)
{
  const char *pcUse = ((NULL != pcAddr) && ('\0' != pcAddr[0])) ? pcAddr : "127.0.0.1";

  memset(pstOut, 0, sizeof(*pstOut));
  if (NULL != strchr(pcUse, ':'))
  {
    *piIsV6 = 1;
    return dm_ip6_addr(pcUse, (int)u16Port, (struct sockaddr_in6 *)pstOut);
  }
  *piIsV6 = 0;
  return dm_ip4_addr(pcUse, (int)u16Port, (struct sockaddr_in *)pstOut);
}

static void dm__http_on_ep_close(dm_in dm_handle_st *pstHandle)
{
  dm_free_tag(pstHandle);
  if (g_u32HttpEpCount > 0u)
  {
    g_u32HttpEpCount--;
  }
  dm__http_maybe_destroy_timer();
}

static void dm__http_on_accept(dm_in dm_stream_st *pstServer, dm_in int iStatus)
{
  dm__http_ep_st *pstEp = (dm__http_ep_st *)pstServer;
  dm__http_conn_st *pstConn = NULL;
  int iRc = DM_SUCCESS;

  if (DM_SUCCESS != iStatus)
  {
    return;
  }
  dm__http_ensure_lists();
  dm__http_settings_init_once();
  pstConn = (dm__http_conn_st *)dm_malloc_tag(sizeof(dm__http_conn_st), DM_MEM_TAG_HTTP);
  if (NULL == pstConn)
  {
    return;
  }
  memset(pstConn, 0, sizeof(*pstConn));
  dm_list_node_init(&pstConn->stConnNode);
  dm_list_node_init(&pstConn->stHeadNode);
  pstConn->pstUp = pstEp->pstUp;
  pstConn->u8State = DM__HTTP_ST_HEAD;
  pstConn->bKeepAlive = DM_TRUE;
  llhttp_init(&pstConn->stParser, HTTP_REQUEST, &g_stHttpSettings);
  pstConn->stParser.data = pstConn;

  iRc = dm_tcp_init(pstEp->pstLoop, &pstConn->stTcp);
  if (DM_SUCCESS != iRc)
  {
    dm_free_tag(pstConn);
    return;
  }
  g_u32HttpConnCount++;
  iRc = dm_accept(pstServer, (dm_stream_st *)&pstConn->stTcp);
  if (DM_SUCCESS != iRc)
  {
    dm__http_close_conn_inner(pstConn, iRc);
    return;
  }
  (void)dm_tcp_nodelay(&pstConn->stTcp, 1);
  (void)dm_tcp_keepalive(&pstConn->stTcp, 1, DM__HTTP_KEEPALIVE_DELAY);

  pstConn->u64ConnID = pstEp->pstUp->pfOnOpen(DM_LINK_PROTO_HTTP, pstConn, NULL);
  if (DM_CONN_ID_INVALID == pstConn->u64ConnID)
  {
    dm__http_close_conn_inner(pstConn, DM_BUSY);
    return;
  }
  pstConn->u8Opened = 1u;
  dm_list_add_tail(&g_stHttpConns, &pstConn->stConnNode);
  pstConn->u8InConnList = 1u;
  if (0u != pstConn->u8Closing)
  {
    return;
  }
  dm__http_head_wait_add(pstConn);
  iRc = dm_read_start((dm_stream_st *)&pstConn->stTcp, dm__http_on_alloc, dm__http_on_read);
  if (DM_SUCCESS != iRc)
  {
    dm__http_close_conn_inner(pstConn, iRc);
  }
}

static int dm__http_listen(dm_io dm_loop_st *pstLoop, dm_in const char *pcAddr,
                           dm_in uint16 u16Port, dm_in const dm_link_proto_up_st *pstUp,
                           dm_out void **ppvEp)
{
  struct sockaddr_storage stAddr;
  dm__http_ep_st *pstEp = NULL;
  int iIsV6 = 0;
  int iBoundLen = (int)sizeof(stAddr);
  int iRc = DM_SUCCESS;

  if ((NULL == pstLoop) || (NULL == pstUp) || (NULL == ppvEp))
  {
    return DM_LINK_ERR_ARG;
  }
  iRc = dm__http_parse_addr(pcAddr, u16Port, &stAddr, &iIsV6);
  if (DM_SUCCESS != iRc)
  {
    return iRc;
  }
  pstEp = (dm__http_ep_st *)dm_malloc_tag(sizeof(dm__http_ep_st), DM_MEM_TAG_HTTP);
  if (NULL == pstEp)
  {
    return DM_ALLOC;
  }
  memset(pstEp, 0, sizeof(*pstEp));
  pstEp->pstLoop = pstLoop;
  pstEp->pstUp = pstUp;

  iRc = dm_tcp_init(pstLoop, &pstEp->stServer);
  if (DM_SUCCESS != iRc)
  {
    dm_free_tag(pstEp);
    return iRc;
  }
  g_u32HttpEpCount++;
  iRc = dm_tcp_bind(&pstEp->stServer, (const struct sockaddr *)&stAddr,
                    (0 != iIsV6) ? (uint)DM_TCP_IPV6ONLY : 0u);
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_listen((dm_stream_st *)&pstEp->stServer, DM__HTTP_BACKLOG, dm__http_on_accept);
  }
  if (DM_SUCCESS != iRc)
  {
    dm_close((dm_handle_st *)&pstEp->stServer, dm__http_on_ep_close);
    return iRc;
  }
  g_u16HttpLastBoundPort = u16Port;
  memset(&stAddr, 0, sizeof(stAddr));
  if (0 == dm_tcp_getsockname(&pstEp->stServer, (struct sockaddr *)&stAddr, &iBoundLen))
  {
    g_u16HttpLastBoundPort = (AF_INET == stAddr.ss_family)
                                 ? ntohs(((const struct sockaddr_in *)&stAddr)->sin_port)
                                 : ((AF_INET6 == stAddr.ss_family)
                                        ? ntohs(((const struct sockaddr_in6 *)&stAddr)->sin6_port)
                                        : g_u16HttpLastBoundPort);
  }
  *ppvEp = pstEp;
  return DM_SUCCESS;
}

static int dm__http_proto_send(dm_io void *pvProtoConn, dm_in const dm_link_out_msg_st *pstOut)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pvProtoConn;

  if ((NULL == pstConn) || (NULL == pstOut) || (0u != pstConn->u8Closing))
  {
    return DM_LINK_ERR_STATE;
  }
  return dm__http_reply_conn(pstConn, 200, "application/octet-stream", pstOut->pu8Body,
                             pstOut->u32BodyLen, 0u);
}

static void dm__http_proto_close_conn(dm_io void *pvProtoConn)
{
  dm__http_close_conn_inner((dm__http_conn_st *)pvProtoConn, DM_SUCCESS);
}

static void dm__http_proto_stop_ep(dm_io void *pvEp)
{
  dm__http_ep_st *pstEp = (dm__http_ep_st *)pvEp;

  if ((NULL != pstEp) && (!dm_is_closing((dm_handle_st *)&pstEp->stServer)))
  {
    dm_close((dm_handle_st *)&pstEp->stServer, dm__http_on_ep_close);
  }
}

/* ============================ 公开 API 实现 ============================ */

int dm_http_config_set(dm_in const dm_http_opt_st *pstOpt)
{
  dm_http_opt_st stZero = {0};
  const dm_http_opt_st *pstUse = (NULL != pstOpt) ? pstOpt : &stZero;

  g_stHttpOpt.u32MaxHeaderBytes =
      (pstUse->u32MaxHeaderBytes > 0u) ? pstUse->u32MaxHeaderBytes : DM_HTTP_MAX_HEADER_BYTES;
  g_stHttpOpt.u32MaxBodyBytes =
      (pstUse->u32MaxBodyBytes > 0u) ? pstUse->u32MaxBodyBytes : DM_HTTP_DEFAULT_MAX_BODY;
  g_stHttpOpt.u32MaxWsFrameBytes =
      (pstUse->u32MaxWsFrameBytes > 0u) ? pstUse->u32MaxWsFrameBytes : DM_WS_DEFAULT_MAX_FRAME;
  g_stHttpOpt.u32HeaderTimeoutMs =
      (pstUse->u32HeaderTimeoutMs > 0u) ? pstUse->u32HeaderTimeoutMs : DM_HTTP_HEADER_TIMEOUT_MS;
  g_stHttpOpt.bLocalhostOnly = pstUse->bLocalhostOnly;
  return DM_OK;
}

int dm_ext_http_register(void)
{
  static const dm_link_proto_st s_stHttpProto = {DM_LINK_PROTO_HTTP,    "http",
                                                 dm__http_listen,       NULL,
                                                 dm__http_proto_send,   dm__http_proto_close_conn,
                                                 dm__http_proto_stop_ep};
  int iRc = DM_OK;

  dm_mem_tag_name(DM_MEM_TAG_HTTP, "ext.http");
  dm_mem_tag_name(DM_MEM_TAG_WS, "ext.ws");
  if (NULL != dm_link_proto_find(DM_LINK_PROTO_HTTP))
  {
    return DM_OK;
  }
  if (0u != g_u8HttpWasRegistered)
  {
    memset(g_astHttpRoutes, 0, sizeof(g_astHttpRoutes));
    dm__ws_routes_clear();
  }
  dm__http_ensure_lists();
  dm__http_settings_init_once();
  iRc = dm_link_proto_register(&s_stHttpProto);
  if (DM_SUCCESS == iRc)
  {
    iRc = dm__ext_ws_register();
  }
  if (DM_SUCCESS != iRc)
  {
    return iRc;
  }
  g_u8HttpWasRegistered = 1u;
  return DM_OK;
}

int dm_ext_http_reset(void)
{
  if ((0u != g_u32HttpEpCount) || (0u != g_u32HttpConnCount))
  {
    return DM_BUSY;
  }
  memset(g_astHttpRoutes, 0, sizeof(g_astHttpRoutes));
  dm__ws_routes_clear();
  g_u16HttpLastBoundPort = 0u;
  dm__http_maybe_destroy_timer();
  return DM_OK;
}

uint16 dm_http_last_bound_port(void)
{
  return g_u16HttpLastBoundPort;
}

static int dm__http_route_alloc(dm_in const char *pcPathPrefix,
                                dm_out dm__http_route_ent_st **ppstOut)
{
  size_t uLen = 0u;
  uint32 u32I = 0u;
  uint32 u32FreeIdx = DM_HTTP_ROUTE_MAX;

  if ((NULL == pcPathPrefix) || ('/' != pcPathPrefix[0]))
  {
    return DM_INVALID;
  }
  uLen = strlen(pcPathPrefix);
  if (uLen >= DM__HTTP_PATH_MAX)
  {
    return DM_OVERFLOW;
  }
  for (u32I = 0u; u32I < DM_HTTP_ROUTE_MAX; u32I++)
  {
    if (0u != g_astHttpRoutes[u32I].u8Used)
    {
      if (0 == strcmp(g_astHttpRoutes[u32I].acPrefix, pcPathPrefix))
      {
        return DM_EXISTS;
      }
    }
    else if (DM_HTTP_ROUTE_MAX == u32FreeIdx)
    {
      u32FreeIdx = u32I;
    }
  }
  if (DM_HTTP_ROUTE_MAX == u32FreeIdx)
  {
    return DM_BUSY;
  }
  memset(&g_astHttpRoutes[u32FreeIdx], 0, sizeof(g_astHttpRoutes[u32FreeIdx]));
  g_astHttpRoutes[u32FreeIdx].u8Used = 1u;
  g_astHttpRoutes[u32FreeIdx].u32PrefixLen = (uint32)uLen;
  memcpy(g_astHttpRoutes[u32FreeIdx].acPrefix, pcPathPrefix, uLen + 1u);
  *ppstOut = &g_astHttpRoutes[u32FreeIdx];
  return DM_OK;
}

int dm_http_route(dm_in const char *pcPathPrefix, dm_in dm_http_handler_cb pfCb, dm_io void *pvUser)
{
  dm__http_route_ent_st *pstEnt = NULL;
  int iRc = DM_OK;

  if (NULL == pfCb)
  {
    return DM_INVALID;
  }
  iRc = dm__http_route_alloc(pcPathPrefix, &pstEnt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstEnt->pfCb = pfCb;
  pstEnt->pvUser = pvUser;
  return DM_OK;
}

int dm_http_stream_route(dm_in const char *pcPathPrefix, dm_in const dm_http_stream_opt_st *pstOpt)
{
  dm__http_route_ent_st *pstEnt = NULL;
  int iRc = DM_OK;

  if ((NULL == pstOpt) || (NULL == pstOpt->pfOnHead) || (NULL == pstOpt->pfOnChunk) ||
      (NULL == pstOpt->pfOnEnd))
  {
    return DM_INVALID;
  }
  iRc = dm__http_route_alloc(pcPathPrefix, &pstEnt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstEnt->u8IsStream = 1u;
  pstEnt->u64MaxBodyBytes = pstOpt->u64MaxBodyBytes;
  pstEnt->pfStreamHead = pstOpt->pfOnHead;
  pstEnt->pfStreamChunk = pstOpt->pfOnChunk;
  pstEnt->pfStreamEnd = pstOpt->pfOnEnd;
  pstEnt->pvUser = pstOpt->pvUser;
  return DM_OK;
}

const char *dm_http_req_header_get(dm_in const dm_http_req_st *pstReq, dm_in const char *pcName)
{
  uint32 u32I = 0u;

  if ((NULL == pstReq) || (NULL == pstReq->pastHeaders) || (NULL == pcName) || ('\0' == pcName[0]))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < pstReq->u32HeaderCount; u32I++)
  {
    if ((NULL != pstReq->pastHeaders[u32I].pcName) &&
        (0 == dm__http_strcasecmp(pstReq->pastHeaders[u32I].pcName, pcName)))
    {
      return pstReq->pastHeaders[u32I].pcValue;
    }
  }
  return NULL;
}

int dm_http_reply(dm_in dm_conn_id_t u64ConnID, dm_in int iStatus, dm_in const char *pcContentType,
                  dm_in const void *pvBody, dm_in uint32 u32Len)
{
  return dm__http_reply_conn(dm__http_conn_find(u64ConnID), iStatus, pcContentType, pvBody, u32Len,
                             0u);
}

int dm_http_reply_ex(dm_in dm_conn_id_t u64ConnID, dm_in const dm_http_resp_st *pstResp)
{
  uint8 u8ForceClose = ((NULL != pstResp) && (DM_FALSE != pstResp->bForceClose)) ? 1u : 0u;

  return dm__http_reply_ex_conn(dm__http_conn_find(u64ConnID), pstResp, u8ForceClose);
}

int dm_http_sse_begin(dm_in dm_conn_id_t u64ConnID)
{
  static const char s_acSseHdr[] = "HTTP/1.1 200 OK\r\n"
                                   "Content-Type: text/event-stream\r\n"
                                   "Cache-Control: no-cache\r\n"
                                   "Connection: keep-alive\r\n\r\n";
  dm__http_conn_st *pstConn = dm__http_conn_find(u64ConnID);
  int iRc = DM_OK;

  if ((NULL == pstConn) || (0u != pstConn->u8Closing) || (0u != pstConn->u8ShuttingDown) ||
      ((DM__HTTP_ST_HEAD != pstConn->u8State) && (DM__HTTP_ST_BODY != pstConn->u8State)))
  {
    return DM_LINK_ERR_STATE;
  }
  dm__http_head_wait_del(pstConn);
  pstConn->u8State = DM__HTTP_ST_SSE;
  iRc = dm__http_write_buf(pstConn, (const uint8 *)s_acSseHdr, (uint32)(sizeof(s_acSseHdr) - 1u));
  if (DM_OK != iRc)
  {
    pstConn->u8State = DM__HTTP_ST_BODY;
    return iRc;
  }
  pstConn->u8Replied = 1u;
  pstConn->u8AwaitingReply = 0u;
  dm__http_buf_free(&pstConn->stPendingRx, 1);
  return DM_OK;
}

static size_t dm__http_sse_calc_len(dm_in const char *pcEvent, dm_in const char *pcData)
{
  size_t uLen = 1u; /* 末尾空行 '\n' */
  const char *pcCur = pcData;

  if ((NULL != pcEvent) && ('\0' != pcEvent[0]))
  {
    uLen += 7u + strlen(pcEvent) + 1u; /* "event: " + event + "\n" */
  }
  for (;;)
  {
    const char *pcNl = strchr(pcCur, '\n');
    size_t uLineLen = (NULL != pcNl) ? (size_t)(pcNl - pcCur) : strlen(pcCur);
    uLen += 6u + uLineLen + 1u; /* "data: " + line + "\n" */
    if (NULL == pcNl)
    {
      break;
    }
    pcCur = pcNl + 1u;
  }
  return uLen;
}

int dm_http_sse_send(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcEvent,
                     dm_in const char *pcData)
{
  dm__http_conn_st *pstConn = dm__http_conn_find(u64ConnID);
  const char *pcUseData = (NULL != pcData) ? pcData : "";
  size_t uNeed = 0u;
  dm__http_write_st *pstWrite = NULL;
  size_t uOff = 0u;
  const char *pcCur = pcUseData;

  if ((NULL == pstConn) || (0u != pstConn->u8Closing) || (DM__HTTP_ST_SSE != pstConn->u8State))
  {
    return DM_LINK_ERR_STATE;
  }
  if (pstConn->stTcp.write_queue_size >= DM__HTTP_TX_HIGH_WATER)
  {
    return DM_BUSY;
  }
  uNeed = dm__http_sse_calc_len(pcEvent, pcUseData);
  if (uNeed > ((size_t)UINT_MAX - 1u))
  {
    return DM_RANGE;
  }
  pstWrite = (dm__http_write_st *)dm_malloc_tag(sizeof(dm__http_write_st) + uNeed, DM_MEM_TAG_HTTP);
  if (NULL == pstWrite)
  {
    return DM_ALLOC;
  }
  if ((NULL != pcEvent) && ('\0' != pcEvent[0]))
  {
    size_t uEvLen = strlen(pcEvent);
    memcpy(pstWrite->au8Data + uOff, "event: ", 7u);
    memcpy(pstWrite->au8Data + uOff + 7u, pcEvent, uEvLen);
    uOff += 7u + uEvLen;
    pstWrite->au8Data[uOff++] = (uint8)'\n';
  }
  for (;;)
  {
    const char *pcNl = strchr(pcCur, '\n');
    size_t uLineLen = (NULL != pcNl) ? (size_t)(pcNl - pcCur) : strlen(pcCur);
    memcpy(pstWrite->au8Data + uOff, "data: ", 6u);
    uOff += 6u;
    if (uLineLen > 0u)
    {
      memcpy(pstWrite->au8Data + uOff, pcCur, uLineLen);
      uOff += uLineLen;
    }
    pstWrite->au8Data[uOff++] = (uint8)'\n';
    if (NULL == pcNl)
    {
      break;
    }
    pcCur = pcNl + 1u;
  }
  pstWrite->au8Data[uOff++] = (uint8)'\n';
  return dm__http_write_submit(pstConn, pstWrite, (uint32)uOff, 0u, 0);
}
