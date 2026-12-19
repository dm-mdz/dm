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
#define DM__HTTP_TX_HIGH_WATER ((size_t)2u * 1024u * 1024u)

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
} dm__http_conn_st;

typedef struct dm__http_write
{
  dm_write_st stReq;
  dm_conn_id_t u64ConnID;
  int iCloseReason;
  uint8 u8CloseAfter;
  uint8 au8Data[];
} dm__http_write_st;

static dm_http_opt_st g_stHttpOpt = {
    DM_HTTP_MAX_HEADER_BYTES,
    DM_HTTP_DEFAULT_MAX_BODY,
    DM_WS_DEFAULT_MAX_FRAME,
    DM_HTTP_HEADER_TIMEOUT_MS,
    DM_FALSE,
};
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

/* ============================ 字符串、擦零与安全校验工具 ============================ */

static char dm__http_tolower(dm_in char cCh)
{
  if ((cCh >= 'A') && (cCh <= 'Z'))
  {
    return (char)(cCh + ('a' - 'A'));
  }
  return cCh;
}

static int dm__http_strcasecmp(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t uIdx = 0u;

  if ((NULL == pcA) || (NULL == pcB))
  {
    return (pcA == pcB) ? 0 : -1;
  }
  while (('\0' != pcA[uIdx]) && ('\0' != pcB[uIdx]))
  {
    char cLa = dm__http_tolower(pcA[uIdx]);
    char cLb = dm__http_tolower(pcB[uIdx]);
    if (cLa != cLb)
    {
      return (int)(uint8)cLa - (int)(uint8)cLb;
    }
    uIdx++;
  }
  return (int)(uint8)dm__http_tolower(pcA[uIdx]) - (int)(uint8)dm__http_tolower(pcB[uIdx]);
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
  if (0 == strncmp(pcHost, "127.0.0.1", 9u))
  {
    return dm__http_is_valid_port_suffix(pcHost + 9u);
  }
  if (0 == dm__http_strncasecmp(pcHost, "localhost", 9u))
  {
    return dm__http_is_valid_port_suffix(pcHost + 9u);
  }
  if (0 == strncmp(pcHost, "[::1]", 5u))
  {
    return dm__http_is_valid_port_suffix(pcHost + 5u);
  }
  return 0;
}

static int dm__http_is_localhost_origin(dm_in const char *pcOrigin)
{
  if ((NULL == pcOrigin) || ('\0' == pcOrigin[0]))
  {
    return 0;
  }
  if (0 == dm__http_strncasecmp(pcOrigin, "http://", 7u))
  {
    return dm__http_is_localhost_host(pcOrigin + 7u);
  }
  if (0 == dm__http_strncasecmp(pcOrigin, "https://", 8u))
  {
    return dm__http_is_localhost_host(pcOrigin + 8u);
  }
  return 0;
}

static int dm__http_path_is_safe(dm_in const char *pcPath, dm_in size_t uLen)
{
  size_t uI = 0u;

  if ((NULL == pcPath) || (0u == uLen))
  {
    return 0;
  }
  if (('/' != pcPath[0]) && ((1u != uLen) || ('*' != pcPath[0])))
  {
    return 0;
  }
  for (uI = 0u; uI < uLen; uI++)
  {
    if ('\0' == pcPath[uI])
    {
      return 0;
    }
    if (('.' == pcPath[uI]) && ((uI + 1u) < uLen) && ('.' == pcPath[uI + 1u]))
    {
      return 0;
    }
    if (('%' == pcPath[uI]) && ((uI + 2u) < uLen))
    {
      if (('0' == pcPath[uI + 1u]) && ('0' == pcPath[uI + 2u]))
      {
        return 0;
      }
      if (('2' == pcPath[uI + 1u]) && ('e' == dm__http_tolower(pcPath[uI + 2u])))
      {
        if (((uI + 3u) < uLen) && ('.' == pcPath[uI + 3u]))
        {
          return 0;
        }
        if (((uI + 5u) < uLen) && ('%' == pcPath[uI + 3u]) && ('2' == pcPath[uI + 4u]) &&
            ('e' == dm__http_tolower(pcPath[uI + 5u])))
        {
          return 0;
        }
      }
    }
    if (('.' == pcPath[uI]) && ((uI + 3u) < uLen) && ('%' == pcPath[uI + 1u]) &&
        ('2' == pcPath[uI + 2u]) && ('e' == dm__http_tolower(pcPath[uI + 3u])))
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
  return;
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
      if (u32NewCap > (UINT_MAX / 2u))
      {
        u32NewCap = u32Need;
        break;
      }
      u32NewCap *= 2u;
    }
    if ((0 != iSensitive) && (NULL != pstBuf->pu8Data))
    {
      pu8New = (uint8 *)dm_malloc_tag((size_t)u32NewCap, DM_MEM_TAG_HTTP);
      if (NULL == pu8New)
      {
        return DM_ALLOC;
      }
      if (pstBuf->u32Len > 0u)
      {
        memcpy(pu8New, pstBuf->pu8Data, (size_t)pstBuf->u32Len);
      }
      dm_mem_zeroize(pstBuf->pu8Data, (size_t)pstBuf->u32Cap);
      dm_free_tag(pstBuf->pu8Data);
    }
    else
    {
      pu8New = (NULL != pstBuf->pu8Data)
                   ? (uint8 *)dm_realloc_tag(pstBuf->pu8Data, (size_t)u32NewCap)
                   : (uint8 *)dm_malloc_tag((size_t)u32NewCap, DM_MEM_TAG_HTTP);
      if (NULL == pu8New)
      {
        return DM_ALLOC;
      }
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

  if (NULL == pcCopy)
  {
    return NULL;
  }
  if (u32Len > 0u)
  {
    memcpy(pcCopy, pcSrc, (size_t)u32Len);
  }
  pcCopy[u32Len] = '\0';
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
  return;
}

static void dm__http_req_reset(dm_io dm__http_conn_st *pstConn)
{
  uint32 u32I = 0u;

  if ((0u != pstConn->u8StreamActive) && (NULL != pstConn->pstStreamRoute) &&
      (NULL != pstConn->pstStreamRoute->pfStreamEnd))
  {
    void *pvCtx = pstConn->pvStreamCtx;
    dm_http_stream_end_cb pfEnd = pstConn->pstStreamRoute->pfStreamEnd;
    pstConn->u8StreamActive = 0u;
    pstConn->pvStreamCtx = NULL;
    pstConn->pstStreamRoute = NULL;
    pfEnd(pvCtx, DM_IO);
  }
  dm__http_buf_free(&pstConn->stUrl, 0);
  dm__http_buf_free(&pstConn->stHdrField, 0);
  dm__http_buf_free(&pstConn->stHdrVal, 1);
  dm__http_buf_free(&pstConn->stBody, 0);
  dm__http_str_free(&pstConn->pcHost, 0);
  dm__http_str_free(&pstConn->pcOrigin, 0);
  dm__http_str_free(&pstConn->pcAuth, 1);
  dm__http_str_free(&pstConn->pcContentType, 0);
  dm__http_str_free(&pstConn->pcUpgrade, 0);
  dm__http_str_free(&pstConn->pcConnection, 0);
  dm__http_str_free(&pstConn->pcWsKey, 0);
  dm__http_str_free(&pstConn->pcWsVer, 0);
  dm__http_str_free(&pstConn->pcPath, 0);
  dm__http_str_free(&pstConn->pcQuery, 0);
  for (u32I = 0u; u32I < pstConn->u32ExtHdrCount; u32I++)
  {
    dm__http_str_free(&pstConn->apcExtHdrName[u32I], 0);
    dm__http_str_free(&pstConn->apcExtHdrVal[u32I], 1);
  }
  pstConn->u32ExtHdrCount = 0u;
  pstConn->pstStreamRoute = NULL;
  pstConn->pvStreamCtx = NULL;
  pstConn->u64StreamRxBytes = 0u;
  pstConn->u8StreamActive = 0u;
  pstConn->u32HeadBytes = 0u;
  pstConn->u32HeaderCount = 0u;
  pstConn->iHttpErrStatus = 0;
  pstConn->u8WantWsUpgrade = 0u;
  return;
}

/* ============================ 共享单定时器（Slowloris 头部超时） ============================ */

static void dm__http_ensure_lists(void)
{
  if (0u == g_u8HttpListsInited)
  {
    dm_list_init(&g_stHttpConns);
    dm_list_init(&g_stHttpHeadList);
    g_u8HttpListsInited = 1u;
  }
  return;
}

static void dm__http_on_timer_close(dm_in dm_handle_st *pstHandle)
{
  dm_free_tag(pstHandle);
  return;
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
  return;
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
  return;
}

static void dm__http_head_wait_add(dm_io dm__http_conn_st *pstConn)
{
  dm__http_ensure_lists();
  if (0u != pstConn->u8InHeadList)
  {
    dm_list_del_node(&pstConn->stHeadNode);
  }
  pstConn->u64HeadDeadlineMs = dm_now(dm_default_loop()) + (uint64)g_stHttpOpt.u32HeaderTimeoutMs;
  dm_list_add_tail(&g_stHttpHeadList, &pstConn->stHeadNode);
  pstConn->u8InHeadList = 1u;
  dm__http_timer_refresh();
  return;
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
    if ((u64Now >= pstConn->u64HeadDeadlineMs) && (DM__HTTP_ST_HEAD == pstConn->u8State))
    {
      dm__http_head_wait_del(pstConn);
      dm__http_close_conn_inner(pstConn, DM_TIMEOUT);
    }
  }
  dm__http_timer_refresh();
  return;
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
  return;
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

static void dm__http_on_write_done(dm_in dm_write_st *pstReq, dm_in int iStatus)
{
  dm__http_write_st *pstWrite = (dm__http_write_st *)pstReq->data;
  dm_conn_id_t u64ID = DM_CONN_ID_INVALID;
  int iCloseReason = DM_SUCCESS;
  uint8 u8CloseAfter = 0u;

  (void)iStatus;
  if (NULL == pstWrite)
  {
    return;
  }
  u64ID = pstWrite->u64ConnID;
  iCloseReason = pstWrite->iCloseReason;
  u8CloseAfter = pstWrite->u8CloseAfter;
  dm_free_tag(pstWrite);
  if ((0u != u8CloseAfter) && (DM_CONN_ID_INVALID != u64ID))
  {
    dm__http_conn_close_by_id(u64ID, iCloseReason);
  }
  return;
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
  return DM_OK;
}

static int dm__http_write_parts(dm_io dm__http_conn_st *pstConn, dm_in const uint8 *pu8A,
                                dm_in uint32 u32LenA, dm_in const uint8 *pu8B, dm_in uint32 u32LenB,
                                dm_in uint8 u8CloseAfter, dm_in int iCloseReason)
{
  dm_stream_st *pstStream = (dm_stream_st *)&pstConn->stTcp;
  dm__http_write_st *pstWrite = NULL;
  uint32 u32Total = 0u;

  if ((0u == u8CloseAfter) && (pstStream->write_queue_size >= DM__HTTP_TX_HIGH_WATER))
  {
    return DM_BUSY;
  }
  if (u32LenB > (UINT_MAX - u32LenA))
  {
    return DM_RANGE;
  }
  u32Total = u32LenA + u32LenB;
  if (0u == u32Total)
  {
    return DM_OK;
  }
  pstWrite = (dm__http_write_st *)dm_malloc_tag(sizeof(dm__http_write_st) + (size_t)u32Total,
                                                DM_MEM_TAG_HTTP);
  if (NULL == pstWrite)
  {
    return DM_ALLOC;
  }
  if (u32LenA > 0u)
  {
    memcpy(pstWrite->au8Data, pu8A, (size_t)u32LenA);
  }
  if (u32LenB > 0u)
  {
    memcpy(pstWrite->au8Data + u32LenA, pu8B, (size_t)u32LenB);
  }
  return dm__http_write_submit(pstConn, pstWrite, u32Total, u8CloseAfter, iCloseReason);
}

static const char *dm__http_status_text(dm_in int iStatus)
{
  switch (iStatus)
  {
  case 101:
    return "Switching Protocols";
  case 200:
    return "OK";
  case 201:
    return "Created";
  case 204:
    return "No Content";
  case 400:
    return "Bad Request";
  case 401:
    return "Unauthorized";
  case 403:
    return "Forbidden";
  case 404:
    return "Not Found";
  case 405:
    return "Method Not Allowed";
  case 408:
    return "Request Timeout";
  case 409:
    return "Conflict";
  case 413:
    return "Payload Too Large";
  case 422:
    return "Unprocessable Entity";
  case 431:
    return "Request Header Fields Too Large";
  case 500:
    return "Internal Server Error";
  case 502:
    return "Bad Gateway";
  case 503:
    return "Service Unavailable";
  case 504:
    return "Gateway Timeout";
  default:
    return "OK";
  }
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
      (0 == dm__http_strcasecmp(pcName, "connection")))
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
  const char *pcConnHdr =
      ((NULL != pstConn) && (0u == u8ForceClose) && (DM_FALSE != pstConn->bKeepAlive))
          ? "keep-alive"
          : "close";
  uint8 u8Close =
      ((0u != u8ForceClose) || (NULL == pstConn) || (DM_FALSE == pstConn->bKeepAlive)) ? 1u : 0u;
  dm_stream_st *pstStream = NULL;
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
  if ((NULL == pstConn) || (0u != pstConn->u8Closing) ||
      ((DM__HTTP_ST_HEAD != pstConn->u8State) && (DM__HTTP_ST_BODY != pstConn->u8State)))
  {
    return DM_LINK_ERR_STATE;
  }
  pstStream = (dm_stream_st *)&pstConn->stTcp;
  if ((0u == u8Close) && (pstStream->write_queue_size >= DM__HTTP_TX_HIGH_WATER))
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
    const char *pcName = pstResp->pastExtraHdrs[u32I].pcName;
    const char *pcVal = pstResp->pastExtraHdrs[u32I].pcValue;
    size_t uNameLen = strlen(pcName);
    size_t uValLen = strlen(pcVal);

    memcpy(pstWrite->au8Data + uOff, pcName, uNameLen);
    uOff += uNameLen;
    memcpy(pstWrite->au8Data + uOff, ": ", 2u);
    uOff += 2u;
    if (uValLen > 0u)
    {
      memcpy(pstWrite->au8Data + uOff, pcVal, uValLen);
      uOff += uValLen;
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
                              (0u != u8ForceClose) ? DM_HTTP_BAD_REQ : DM_SUCCESS);
  if ((DM_OK == iRc) && (0u != u8Close))
  {
    pstConn->u8State = DM__HTTP_ST_CLOSING;
    dm__http_head_wait_del(pstConn);
  }
  return iRc;
}

static int dm__http_reply_conn(dm_io dm__http_conn_st *pstConn, dm_in int iStatus,
                               dm_in const char *pcContentType, dm_in const void *pvBody,
                               dm_in uint32 u32Len, dm_in uint8 u8ForceClose)
{
  dm_http_resp_st stResp;

  memset(&stResp, 0, sizeof(stResp));
  stResp.iStatus = iStatus;
  stResp.pcContentType = pcContentType;
  stResp.pvBody = pvBody;
  stResp.u32BodyLen = u32Len;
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
  iRc = dm__http_reply_conn(pstConn, iStatus, "text/plain", pcMsg, (uint32)strlen(pcMsg), 1u);
  if (DM_OK != iRc)
  {
    dm__http_close_conn_inner(pstConn, DM_HTTP_BAD_REQ);
  }
  return;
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
  return;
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
  return;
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
  return;
}

/* ============================ llhttp 解析回调 ============================ */

static int dm__http_add_head_bytes(dm_io dm__http_conn_st *pstConn, dm_in size_t uAdd)
{
  if ((uAdd > (size_t)g_stHttpOpt.u32MaxHeaderBytes) ||
      (pstConn->u32HeadBytes > (g_stHttpOpt.u32MaxHeaderBytes - (uint32)uAdd)))
  {
    pstConn->iHttpErrStatus = 431;
    return HPE_USER;
  }
  pstConn->u32HeadBytes += (uint32)uAdd;
  return HPE_OK;
}

static int dm__http_cb_msg_begin(dm_io llhttp_t *pstParser)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;

  if ((0u != pstConn->u8Closing) ||
      ((DM__HTTP_ST_HEAD != pstConn->u8State) && (DM__HTTP_ST_BODY != pstConn->u8State)))
  {
    return HPE_PAUSED;
  }
  dm__http_req_reset(pstConn);
  pstConn->u8State = DM__HTTP_ST_HEAD;
  return HPE_OK;
}

static int dm__http_cb_url(dm_io llhttp_t *pstParser, dm_in const char *pcAt, dm_in size_t uLen)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;

  if (HPE_OK != dm__http_add_head_bytes(pstConn, uLen))
  {
    return HPE_USER;
  }
  if (DM_OK != dm__http_buf_append(&pstConn->stUrl, (const uint8 *)pcAt, (uint32)uLen, 0))
  {
    pstConn->iHttpErrStatus = 500;
    return HPE_USER;
  }
  return HPE_OK;
}

static int dm__http_cb_hdr_field(dm_io llhttp_t *pstParser, dm_in const char *pcAt,
                                 dm_in size_t uLen)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;

  if (HPE_OK != dm__http_add_head_bytes(pstConn, uLen))
  {
    return HPE_USER;
  }
  if (DM_OK != dm__http_buf_append(&pstConn->stHdrField, (const uint8 *)pcAt, (uint32)uLen, 0))
  {
    pstConn->iHttpErrStatus = 500;
    return HPE_USER;
  }
  return HPE_OK;
}

static int dm__http_cb_hdr_field_done(dm_io llhttp_t *pstParser)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;

  pstConn->u32HeaderCount++;
  if (pstConn->u32HeaderCount > DM__HTTP_MAX_HEADERS)
  {
    pstConn->iHttpErrStatus = 431;
    return HPE_USER;
  }
  return dm__http_add_head_bytes(pstConn, 4u);
}

static int dm__http_cb_hdr_val(dm_io llhttp_t *pstParser, dm_in const char *pcAt, dm_in size_t uLen)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;

  if (HPE_OK != dm__http_add_head_bytes(pstConn, uLen))
  {
    return HPE_USER;
  }
  if (DM_OK != dm__http_buf_append(&pstConn->stHdrVal, (const uint8 *)pcAt, (uint32)uLen, 1))
  {
    pstConn->iHttpErrStatus = 500;
    return HPE_USER;
  }
  return HPE_OK;
}

static void dm__http_save_header(dm_io dm__http_conn_st *pstConn, dm_in const char *pcField,
                                 dm_in const char *pcVal, dm_in uint32 u32ValLen)
{
  char **ppcTarget = NULL;
  int iSens = 0;

  if (0 == dm__http_strcasecmp(pcField, "host"))
  {
    ppcTarget = &pstConn->pcHost;
  }
  else if (0 == dm__http_strcasecmp(pcField, "origin"))
  {
    ppcTarget = &pstConn->pcOrigin;
  }
  else if (0 == dm__http_strcasecmp(pcField, "authorization"))
  {
    ppcTarget = &pstConn->pcAuth;
    iSens = 1;
  }
  else if (0 == dm__http_strcasecmp(pcField, "content-type"))
  {
    ppcTarget = &pstConn->pcContentType;
  }
  else if (0 == dm__http_strcasecmp(pcField, "upgrade"))
  {
    ppcTarget = &pstConn->pcUpgrade;
  }
  else if (0 == dm__http_strcasecmp(pcField, "connection"))
  {
    ppcTarget = &pstConn->pcConnection;
  }
  else if (0 == dm__http_strcasecmp(pcField, "sec-websocket-key"))
  {
    ppcTarget = &pstConn->pcWsKey;
  }
  else if (0 == dm__http_strcasecmp(pcField, "sec-websocket-version"))
  {
    ppcTarget = &pstConn->pcWsVer;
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
  return;
}

static int dm__http_cb_hdr_val_done(dm_io llhttp_t *pstParser)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstParser->data;
  const char *pcField =
      (NULL != pstConn->stHdrField.pu8Data) ? (const char *)pstConn->stHdrField.pu8Data : "";
  const char *pcVal =
      (NULL != pstConn->stHdrVal.pu8Data) ? (const char *)pstConn->stHdrVal.pu8Data : "";

  dm__http_save_header(pstConn, pcField, pcVal, pstConn->stHdrVal.u32Len);
  if ((NULL != pstConn->stHdrVal.pu8Data) && (pstConn->stHdrVal.u32Len > 0u))
  {
    dm_mem_zeroize(pstConn->stHdrVal.pu8Data, (size_t)pstConn->stHdrVal.u32Len);
  }
  pstConn->stHdrField.u32Len = 0u;
  pstConn->stHdrVal.u32Len = 0u;
  return HPE_OK;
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
    pstConn->iHttpErrStatus = 405;
    return HPE_USER;
  }
  if ((NULL == pstConn->pcWsKey) || ('\0' == pstConn->pcWsKey[0]) || (NULL == pstConn->pcWsVer) ||
      (0 != strcmp(pstConn->pcWsVer, "13")) ||
      (!dm__http_has_token(pstConn->pcConnection, "upgrade")))
  {
    pstConn->iHttpErrStatus = 400;
    return HPE_USER;
  }
  if (0 == dm__ws_has_route(pstConn->pcPath))
  {
    pstConn->iHttpErrStatus = 404;
    return HPE_USER;
  }
  if (DM_OK != dm__ws_handshake_accept(pstConn->pcWsKey, acAccept, sizeof(acAccept)))
  {
    pstConn->iHttpErrStatus = 400;
    return HPE_USER;
  }
  iRespLen = snprintf(acResp, sizeof(acResp),
                      "HTTP/1.1 101 Switching Protocols\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: %s\r\n\r\n",
                      acAccept);
  if ((iRespLen < 0) || ((size_t)iRespLen >= sizeof(acResp)))
  {
    pstConn->iHttpErrStatus = 500;
    return HPE_USER;
  }
  if (DM_OK !=
      dm__http_write_parts(pstConn, (const uint8 *)acResp, (uint32)iRespLen, NULL, 0u, 0u, 0))
  {
    pstConn->iHttpErrStatus = 500;
    return HPE_USER;
  }
  pstConn->u8WantWsUpgrade = 1u;
  return 2; /* llhttp 返回 HPE_PAUSED_UPGRADE */
}

static dm__http_route_ent_st *dm__http_route_match(dm_in const char *pcPath);

static void dm__http_fill_req_view(dm_in dm__http_conn_st *pstConn, dm_in llhttp_t *pstParser,
                                   dm_out dm_http_req_st *pstReq,
                                   dm_out dm_http_hdr_kv_st astHdrs[DM_HTTP_CUSTOM_HDR_MAX])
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
  for (u32I = 0u; (u32I < pstConn->u32ExtHdrCount) && (u32Count < DM_HTTP_CUSTOM_HDR_MAX); u32I++)
  {
    astHdrs[u32Count].pcName = pstConn->apcExtHdrName[u32I];
    astHdrs[u32Count].pcValue = pstConn->apcExtHdrVal[u32I];
    u32Count++;
  }
  pstReq->pastHeaders = (u32Count > 0u) ? astHdrs : NULL;
  pstReq->u32HeaderCount = u32Count;
  return;
}

static int dm__http_start_stream_route(dm_io dm__http_conn_st *pstConn, dm_io llhttp_t *pstParser,
                                       dm_io dm__http_route_ent_st *pstRoute)
{
  dm_http_req_st stReq;
  dm_http_hdr_kv_st astHdrs[DM_HTTP_CUSTOM_HDR_MAX];
  void *pvCtx = NULL;
  uint64 u64Cap = (pstRoute->u64MaxBodyBytes > 0u) ? pstRoute->u64MaxBodyBytes
                                                   : (uint64)g_stHttpOpt.u32MaxBodyBytes;
  int iHRc = DM_OK;

  if ((0u != (pstParser->flags & (uint16)F_CONTENT_LENGTH)) && (pstParser->content_length > u64Cap))
  {
    pstConn->iHttpErrStatus = 413;
    return HPE_USER;
  }
  pstConn->bKeepAlive = (0 != llhttp_should_keep_alive(pstParser)) ? DM_TRUE : DM_FALSE;
  pstConn->u8State = DM__HTTP_ST_BODY;
  dm__http_fill_req_view(pstConn, pstParser, &stReq, astHdrs);
  iHRc = pstRoute->pfStreamHead(&stReq, pstRoute->pvUser, &pvCtx);
  if (DM_OK != iHRc)
  {
    pstConn->u8StreamActive = 0u;
    pstConn->pstStreamRoute = NULL;
    pstConn->pvStreamCtx = NULL;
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
    pstConn->iHttpErrStatus = (DM_ALLOC == iSplitRc) ? 500 : 400;
    return HPE_USER;
  }
  if (DM_FALSE != g_stHttpOpt.bLocalhostOnly)
  {
    if (!dm__http_is_localhost_host(pstConn->pcHost))
    {
      pstConn->iHttpErrStatus = 403;
      return HPE_USER;
    }
    if ((NULL != pstConn->pcOrigin) && (!dm__http_is_localhost_origin(pstConn->pcOrigin)))
    {
      pstConn->iHttpErrStatus = 403;
      return HPE_USER;
    }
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
    pstConn->iHttpErrStatus = 413;
    return HPE_USER;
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
      pstConn->iHttpErrStatus = 413;
      return HPE_USER;
    }
    pstConn->u64StreamRxBytes += (uint64)uLen;
    if ((NULL != pstConn->pstStreamRoute->pfStreamChunk) && (uLen > 0u))
    {
      if (DM_OK != pstConn->pstStreamRoute->pfStreamChunk(pstConn->pvStreamCtx, (const uint8 *)pcAt,
                                                          (uint32)uLen))
      {
        pstConn->iHttpErrStatus = 500;
        return HPE_USER;
      }
    }
    return HPE_OK;
  }

  if ((uLen > (size_t)g_stHttpOpt.u32MaxBodyBytes) ||
      (pstConn->stBody.u32Len > (g_stHttpOpt.u32MaxBodyBytes - (uint32)uLen)))
  {
    pstConn->iHttpErrStatus = 413;
    return HPE_USER;
  }
  if (DM_OK != dm__http_buf_append(&pstConn->stBody, (const uint8 *)pcAt, (uint32)uLen, 0))
  {
    pstConn->iHttpErrStatus = 500;
    return HPE_USER;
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
    if (0 == strncmp(pcPath, pstEnt->acPrefix, (size_t)u32PLen))
    {
      if (('/' == pstEnt->acPrefix[u32PLen - 1u]) || ('\0' == pcPath[u32PLen]) ||
          ('/' == pcPath[u32PLen]))
      {
        pstBest = pstEnt;
        u32BestLen = u32PLen;
      }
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
      pfEnd(pvCtx, DM_OK);
    }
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
      dm_http_hdr_kv_st astHdrs[DM_HTTP_CUSTOM_HDR_MAX];
      dm__http_fill_req_view(pstConn, pstParser, &stReq, astHdrs);
      pstRoute->pfCb(&stReq, pstRoute->pvUser);
    }
  }
  dm__http_req_reset(pstConn);
  if ((0u != pstConn->u8Closing) || (DM__HTTP_ST_BODY != pstConn->u8State))
  {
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
  return;
}

/* ============================ TCP 收发与监听接入 dm_link ============================ */

static void dm__http_on_alloc(dm_in dm_handle_st *pstHandle, dm_in size_t uSuggested,
                              dm_out dm_buf_st *pstBuf)
{
  (void)pstHandle;
  (void)uSuggested;
  pstBuf->base = (char *)g_au8HttpScratch;
  pstBuf->len = sizeof(g_au8HttpScratch);
  return;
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
  return;
}

static void dm__http_on_read(dm_in dm_stream_st *pstStream, dm_in ssize_t iNRead,
                             dm_in const dm_buf_st *pstBuf)
{
  dm__http_conn_st *pstConn = (dm__http_conn_st *)pstStream;
  llhttp_errno_t eErr = HPE_OK;

  if (iNRead < 0)
  {
    dm__http_close_conn_inner(pstConn, (int)iNRead);
    return;
  }
  if ((0 == iNRead) || (0u != pstConn->u8Closing) || (DM__HTTP_ST_CLOSING == pstConn->u8State))
  {
    return;
  }
  if (DM__HTTP_ST_WS == pstConn->u8State)
  {
    (void)dm__ws_session_feed(pstConn->pvWsSess, (const uint8 *)pstBuf->base, (uint32)iNRead);
    return;
  }
  if (DM__HTTP_ST_SSE == pstConn->u8State)
  {
    return;
  }
  eErr = llhttp_execute(&pstConn->stParser, pstBuf->base, (size_t)iNRead);
  if (HPE_PAUSED == eErr)
  {
    return;
  }
  if ((HPE_PAUSED_UPGRADE == eErr) && (0u != pstConn->u8WantWsUpgrade))
  {
    dm__http_finish_ws_upgrade(pstConn, pstBuf->base, (size_t)iNRead);
    return;
  }
  if (HPE_OK != eErr)
  {
    int iStatus = (pstConn->iHttpErrStatus > 0) ? pstConn->iHttpErrStatus : 400;
    dm_link_wire_err_inc();
    dm__http_send_err_close(pstConn, iStatus);
  }
  return;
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
  return;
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
  return;
}

static int dm__http_listen(dm_io dm_loop_st *pstLoop, dm_in const char *pcAddr,
                           dm_in uint16 u16Port, dm_in const dm_link_proto_up_st *pstUp,
                           dm_out void **ppvEp)
{
  struct sockaddr_storage stAddr;
  dm__http_ep_st *pstEp = NULL;
  int iIsV6 = 0;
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
  {
    struct sockaddr_storage stBound;
    int iBoundLen = (int)sizeof(stBound);
    memset(&stBound, 0, sizeof(stBound));
    g_u16HttpLastBoundPort = u16Port;
    if (0 == dm_tcp_getsockname(&pstEp->stServer, (struct sockaddr *)&stBound, &iBoundLen))
    {
      if (AF_INET == stBound.ss_family)
      {
        g_u16HttpLastBoundPort = ntohs(((const struct sockaddr_in *)&stBound)->sin_port);
      }
      else if (AF_INET6 == stBound.ss_family)
      {
        g_u16HttpLastBoundPort = ntohs(((const struct sockaddr_in6 *)&stBound)->sin6_port);
      }
    }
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
  return;
}

static void dm__http_proto_stop_ep(dm_io void *pvEp)
{
  dm__http_ep_st *pstEp = (dm__http_ep_st *)pvEp;

  if ((NULL != pstEp) && (!dm_is_closing((dm_handle_st *)&pstEp->stServer)))
  {
    dm_close((dm_handle_st *)&pstEp->stServer, dm__http_on_ep_close);
  }
  return;
}

/* ============================ 公开 API 实现 ============================ */

int dm_http_config_set(dm_in const dm_http_opt_st *pstOpt)
{
  if (NULL == pstOpt)
  {
    g_stHttpOpt.u32MaxHeaderBytes = DM_HTTP_MAX_HEADER_BYTES;
    g_stHttpOpt.u32MaxBodyBytes = DM_HTTP_DEFAULT_MAX_BODY;
    g_stHttpOpt.u32MaxWsFrameBytes = DM_WS_DEFAULT_MAX_FRAME;
    g_stHttpOpt.u32HeaderTimeoutMs = DM_HTTP_HEADER_TIMEOUT_MS;
    g_stHttpOpt.bLocalhostOnly = DM_FALSE;
    return DM_OK;
  }
  g_stHttpOpt.u32MaxHeaderBytes =
      (pstOpt->u32MaxHeaderBytes > 0u) ? pstOpt->u32MaxHeaderBytes : DM_HTTP_MAX_HEADER_BYTES;
  g_stHttpOpt.u32MaxBodyBytes =
      (pstOpt->u32MaxBodyBytes > 0u) ? pstOpt->u32MaxBodyBytes : DM_HTTP_DEFAULT_MAX_BODY;
  g_stHttpOpt.u32MaxWsFrameBytes =
      (pstOpt->u32MaxWsFrameBytes > 0u) ? pstOpt->u32MaxWsFrameBytes : DM_WS_DEFAULT_MAX_FRAME;
  g_stHttpOpt.u32HeaderTimeoutMs =
      (pstOpt->u32HeaderTimeoutMs > 0u) ? pstOpt->u32HeaderTimeoutMs : DM_HTTP_HEADER_TIMEOUT_MS;
  g_stHttpOpt.bLocalhostOnly = pstOpt->bLocalhostOnly;
  return DM_OK;
}

int dm_ext_http_register(void)
{
  static const dm_link_proto_st s_stHttpProto = {
      DM_LINK_PROTO_HTTP,     "http",
      dm__http_listen,        NULL,
      dm__http_proto_send,    dm__http_proto_close_conn,
      dm__http_proto_stop_ep,
  };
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
  if (DM_SUCCESS != iRc)
  {
    return iRc;
  }
  iRc = dm__ext_ws_register();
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

int dm_http_route(dm_in const char *pcPathPrefix, dm_in dm_http_handler_cb pfCb, dm_io void *pvUser)
{
  size_t uLen = 0u;
  uint32 u32I = 0u;
  uint32 u32FreeIdx = DM_HTTP_ROUTE_MAX;

  if ((NULL == pcPathPrefix) || ('/' != pcPathPrefix[0]) || (NULL == pfCb))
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
  g_astHttpRoutes[u32FreeIdx].u8Used = 1u;
  g_astHttpRoutes[u32FreeIdx].u8IsStream = 0u;
  g_astHttpRoutes[u32FreeIdx].u32PrefixLen = (uint32)uLen;
  g_astHttpRoutes[u32FreeIdx].u64MaxBodyBytes = 0u;
  memcpy(g_astHttpRoutes[u32FreeIdx].acPrefix, pcPathPrefix, uLen + 1u);
  g_astHttpRoutes[u32FreeIdx].pfCb = pfCb;
  g_astHttpRoutes[u32FreeIdx].pfStreamHead = NULL;
  g_astHttpRoutes[u32FreeIdx].pfStreamChunk = NULL;
  g_astHttpRoutes[u32FreeIdx].pfStreamEnd = NULL;
  g_astHttpRoutes[u32FreeIdx].pvUser = pvUser;
  return DM_OK;
}

int dm_http_stream_route(dm_in const char *pcPathPrefix, dm_in const dm_http_stream_opt_st *pstOpt)
{
  size_t uLen = 0u;
  uint32 u32I = 0u;
  uint32 u32FreeIdx = DM_HTTP_ROUTE_MAX;

  if ((NULL == pcPathPrefix) || ('/' != pcPathPrefix[0]) || (NULL == pstOpt) ||
      (NULL == pstOpt->pfOnHead) || (NULL == pstOpt->pfOnChunk) || (NULL == pstOpt->pfOnEnd))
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
  g_astHttpRoutes[u32FreeIdx].u8Used = 1u;
  g_astHttpRoutes[u32FreeIdx].u8IsStream = 1u;
  g_astHttpRoutes[u32FreeIdx].u32PrefixLen = (uint32)uLen;
  g_astHttpRoutes[u32FreeIdx].u64MaxBodyBytes = pstOpt->u64MaxBodyBytes;
  memcpy(g_astHttpRoutes[u32FreeIdx].acPrefix, pcPathPrefix, uLen + 1u);
  g_astHttpRoutes[u32FreeIdx].pfCb = NULL;
  g_astHttpRoutes[u32FreeIdx].pfStreamHead = pstOpt->pfOnHead;
  g_astHttpRoutes[u32FreeIdx].pfStreamChunk = pstOpt->pfOnChunk;
  g_astHttpRoutes[u32FreeIdx].pfStreamEnd = pstOpt->pfOnEnd;
  g_astHttpRoutes[u32FreeIdx].pvUser = pstOpt->pvUser;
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
  dm_http_resp_st stResp;

  memset(&stResp, 0, sizeof(stResp));
  stResp.iStatus = iStatus;
  stResp.pcContentType = pcContentType;
  stResp.pvBody = pvBody;
  stResp.u32BodyLen = u32Len;
  return dm_http_reply_ex(u64ConnID, &stResp);
}

int dm_http_reply_ex(dm_in dm_conn_id_t u64ConnID, dm_in const dm_http_resp_st *pstResp)
{
  return dm__http_reply_ex_conn(dm__http_conn_find(u64ConnID), pstResp, 0u);
}

int dm_http_sse_begin(dm_in dm_conn_id_t u64ConnID)
{
  static const char s_acSseHdr[] = "HTTP/1.1 200 OK\r\n"
                                   "Content-Type: text/event-stream\r\n"
                                   "Cache-Control: no-cache\r\n"
                                   "Connection: keep-alive\r\n\r\n";
  dm__http_conn_st *pstConn = dm__http_conn_find(u64ConnID);
  int iRc = DM_OK;

  if ((NULL == pstConn) || (0u != pstConn->u8Closing) ||
      ((DM__HTTP_ST_HEAD != pstConn->u8State) && (DM__HTTP_ST_BODY != pstConn->u8State)))
  {
    return DM_LINK_ERR_STATE;
  }
  dm__http_head_wait_del(pstConn);
  pstConn->u8State = DM__HTTP_ST_SSE;
  iRc = dm__http_write_parts(pstConn, (const uint8 *)s_acSseHdr, (uint32)(sizeof(s_acSseHdr) - 1u),
                             NULL, 0u, 0u, 0);
  if (DM_OK != iRc)
  {
    pstConn->u8State = DM__HTTP_ST_BODY;
  }
  return iRc;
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
  dm_stream_st *pstStream = NULL;
  const char *pcUseData = (NULL != pcData) ? pcData : "";
  size_t uNeed = 0u;
  uint8 *pu8Buf = NULL;
  size_t uOff = 0u;
  const char *pcCur = pcUseData;
  int iRc = DM_OK;

  if ((NULL == pstConn) || (0u != pstConn->u8Closing) || (DM__HTTP_ST_SSE != pstConn->u8State))
  {
    return DM_LINK_ERR_STATE;
  }
  pstStream = (dm_stream_st *)&pstConn->stTcp;
  if (pstStream->write_queue_size >= DM__HTTP_TX_HIGH_WATER)
  {
    return DM_BUSY;
  }
  uNeed = dm__http_sse_calc_len(pcEvent, pcUseData);
  if (uNeed > ((size_t)UINT_MAX - 1u))
  {
    return DM_RANGE;
  }
  pu8Buf = (uint8 *)dm_malloc_tag(uNeed + 1u, DM_MEM_TAG_HTTP);
  if (NULL == pu8Buf)
  {
    return DM_ALLOC;
  }
  if ((NULL != pcEvent) && ('\0' != pcEvent[0]))
  {
    static const uint8 s_au8EvPref[7] = {'e', 'v', 'e', 'n', 't', ':', ' '};
    size_t uEvLen = strlen(pcEvent);
    memcpy(pu8Buf + uOff, s_au8EvPref, sizeof(s_au8EvPref));
    uOff += sizeof(s_au8EvPref);
    memcpy(pu8Buf + uOff, (const uint8 *)pcEvent, uEvLen);
    uOff += uEvLen;
    pu8Buf[uOff++] = (uint8)'\n';
  }
  for (;;)
  {
    static const uint8 s_au8DataPref[6] = {'d', 'a', 't', 'a', ':', ' '};
    const char *pcNl = strchr(pcCur, '\n');
    size_t uLineLen = (NULL != pcNl) ? (size_t)(pcNl - pcCur) : strlen(pcCur);
    memcpy(pu8Buf + uOff, s_au8DataPref, sizeof(s_au8DataPref));
    uOff += sizeof(s_au8DataPref);
    if (uLineLen > 0u)
    {
      memcpy(pu8Buf + uOff, (const uint8 *)pcCur, uLineLen);
      uOff += uLineLen;
    }
    pu8Buf[uOff++] = (uint8)'\n';
    if (NULL == pcNl)
    {
      break;
    }
    pcCur = pcNl + 1u;
  }
  pu8Buf[uOff++] = (uint8)'\n';
  pu8Buf[uOff] = '\0';
  iRc = dm__http_write_parts(pstConn, pu8Buf, (uint32)uOff, NULL, 0u, 0u, 0);
  dm_free_tag(pu8Buf);
  return iRc;
}
