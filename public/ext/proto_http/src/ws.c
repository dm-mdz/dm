/**
 ******************************************************************************
 * @file    ws.c
 * @brief   DM 内置 WebSocket(7) 协议插件（RFC 6455 握手 Accept、严格掩码校验、
 *          分片重组、Ping/Pong/Close、2MB 写队列背压与敏感帧擦零）。
 *          线程约束：所有公开 API 仅在 dm_default_loop() 主循环线程调用。
 ******************************************************************************
 */

#define DM_LOG_MOD "link.ws"
#include "proto_http_internal.h"
#include <dm.h>
#include <dm/frame.h>
#include <dm/link.h>
#include <dm/link_http.h>
#include <dm/list.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <limits.h> /* UINT_MAX */
#include <string.h> /* memcpy / memmove / memset / strcmp / strlen */

#define DM__WS_PATH_MAX 256u
#define DM__WS_TX_HIGH_WATER ((size_t)2u * 1024u * 1024u)
#define DM__WS_CTRL_MAX_PAYLOAD 125u
#define DM__WS_SHA1_DIGEST_LEN 20u
#define DM__WS_ACCEPT_B64_LEN 28u

#define DM__WS_OP_CONT 0x0u
#define DM__WS_OP_TEXT 0x1u
#define DM__WS_OP_BIN 0x2u
#define DM__WS_OP_CLOSE 0x8u
#define DM__WS_OP_PING 0x9u
#define DM__WS_OP_PONG 0xAu

typedef struct dm__ws_route_ent
{
  uint8 u8Used;
  char acPath[DM__WS_PATH_MAX];
  dm_ws_msg_cb pfOnMsg;
  dm_ws_close_cb pfOnClose;
  void *pvUser;
} dm__ws_route_ent_st;

typedef struct dm__ws_session
{
  dm_list_node_st stNode;
  dm_conn_id_t u64ConnID;
  dm_stream_st *pstStream;
  void *pvHttpConn;
  dm_ws_msg_cb pfOnMsg;
  dm_ws_close_cb pfOnClose;
  void *pvUser;
  uint32 u32MaxFrame;
  uint8 *pu8Rx;
  uint32 u32RxLen;
  uint32 u32RxCap;
  uint8 *pu8Frag;
  uint32 u32FragLen;
  uint32 u32FragCap;
  uint8 u8FragOp;
  uint8 u8InFrag;
  uint8 u8CloseNotified;
  uint8 u8Closing;
} dm__ws_session_st;

typedef struct dm__ws_write
{
  dm_write_st stReq;
  dm_conn_id_t u64ConnID;
  uint32 u32Total;
  int iCloseReason;
  uint8 u8Sensitive;
  uint8 u8CloseAfter;
  uint8 au8Data[];
} dm__ws_write_st;

typedef struct dm__ws_frame_hdr
{
  uint8 u8Fin;
  uint8 u8Rsv;
  uint8 u8Op;
  uint8 u8Mask;
  uint32 u32HdrLen;
  uint64 u64PayLen;
  uint8 au8MaskKey[4];
} dm__ws_frame_hdr_st;

typedef struct dm__sha1_ctx
{
  uint32 au32State[5];
  uint64 u64TotalBytes;
  uint8 au8Buf[64];
  uint32 u32BufLen;
} dm__sha1_ctx_st;

static dm__ws_route_ent_st g_astWsRoutes[DM_HTTP_ROUTE_MAX];
static dm_list_st g_stWsSessions;
static uint8 g_u8WsListInited = 0u;

/* ============================ 防 DSE 擦零、SHA-1 与 Base64 ============================ */

static inline uint32 dm__ws_rotl32(dm_in uint32 u32Val, dm_in uint32 u32Bits)
{
  return (u32Val << u32Bits) | (u32Val >> (32u - u32Bits));
}

static inline uint32 dm__ws_be32_load(dm_in const uint8 *pu8Src)
{
  return ((uint32)pu8Src[0] << 24u) | ((uint32)pu8Src[1] << 16u) | ((uint32)pu8Src[2] << 8u) |
         (uint32)pu8Src[3];
}

static inline void dm__ws_be32_store(dm_out uint8 *pu8Dst, dm_in uint32 u32Val)
{
  pu8Dst[0] = (uint8)((u32Val >> 24u) & 0xFFu);
  pu8Dst[1] = (uint8)((u32Val >> 16u) & 0xFFu);
  pu8Dst[2] = (uint8)((u32Val >> 8u) & 0xFFu);
  pu8Dst[3] = (uint8)(u32Val & 0xFFu);
  return;
}

static void dm__sha1_transform(dm_io uint32 au32State[5], dm_in const uint8 au8Blk[64])
{
  uint32 au32W[80];
  uint32 u32A = au32State[0];
  uint32 u32B = au32State[1];
  uint32 u32C = au32State[2];
  uint32 u32D = au32State[3];
  uint32 u32E = au32State[4];
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < 16u; u32I++)
  {
    au32W[u32I] = dm__ws_be32_load(au8Blk + ((size_t)u32I * 4u));
  }
  for (u32I = 16u; u32I < 80u; u32I++)
  {
    au32W[u32I] = dm__ws_rotl32(
        au32W[u32I - 3u] ^ au32W[u32I - 8u] ^ au32W[u32I - 14u] ^ au32W[u32I - 16u], 1u);
  }
  for (u32I = 0u; u32I < 80u; u32I++)
  {
    uint32 u32F = 0u;
    uint32 u32K = 0u;
    uint32 u32Tmp = 0u;

    if (u32I < 20u)
    {
      u32F = (u32B & u32C) | ((~u32B) & u32D);
      u32K = 0x5A827999u;
    }
    else if (u32I < 40u)
    {
      u32F = u32B ^ u32C ^ u32D;
      u32K = 0x6ED9EBA1u;
    }
    else if (u32I < 60u)
    {
      u32F = (u32B & u32C) | (u32B & u32D) | (u32C & u32D);
      u32K = 0x8F1BBCDCu;
    }
    else
    {
      u32F = u32B ^ u32C ^ u32D;
      u32K = 0xCA62C1D6u;
    }
    u32Tmp = dm__ws_rotl32(u32A, 5u) + u32F + u32E + u32K + au32W[u32I];
    u32E = u32D;
    u32D = u32C;
    u32C = dm__ws_rotl32(u32B, 30u);
    u32B = u32A;
    u32A = u32Tmp;
  }
  au32State[0] += u32A;
  au32State[1] += u32B;
  au32State[2] += u32C;
  au32State[3] += u32D;
  au32State[4] += u32E;
  return;
}

static void dm__sha1_init(dm_out dm__sha1_ctx_st *pstCtx)
{
  pstCtx->au32State[0] = 0x67452301u;
  pstCtx->au32State[1] = 0xEFCDAB89u;
  pstCtx->au32State[2] = 0x98BADCFEu;
  pstCtx->au32State[3] = 0x10325476u;
  pstCtx->au32State[4] = 0xC3D2E1F0u;
  pstCtx->u64TotalBytes = 0u;
  pstCtx->u32BufLen = 0u;
  memset(pstCtx->au8Buf, 0, sizeof(pstCtx->au8Buf));
  return;
}

static void dm__sha1_update(dm_io dm__sha1_ctx_st *pstCtx, dm_in const uint8 *pu8Data,
                            dm_in size_t uLen)
{
  const uint8 *pu8Cur = pu8Data;
  size_t uRem = uLen;

  pstCtx->u64TotalBytes += (uint64)uLen;
  if (pstCtx->u32BufLen > 0u)
  {
    size_t uNeed = 64u - (size_t)pstCtx->u32BufLen;
    size_t uTake = (uRem < uNeed) ? uRem : uNeed;
    memcpy(pstCtx->au8Buf + pstCtx->u32BufLen, pu8Cur, uTake);
    pstCtx->u32BufLen += (uint32)uTake;
    pu8Cur += uTake;
    uRem -= uTake;
    if (64u == pstCtx->u32BufLen)
    {
      dm__sha1_transform(pstCtx->au32State, pstCtx->au8Buf);
      pstCtx->u32BufLen = 0u;
    }
  }
  while (uRem >= 64u)
  {
    dm__sha1_transform(pstCtx->au32State, pu8Cur);
    pu8Cur += 64u;
    uRem -= 64u;
  }
  if (uRem > 0u)
  {
    memcpy(pstCtx->au8Buf, pu8Cur, uRem);
    pstCtx->u32BufLen = (uint32)uRem;
  }
  return;
}

static void dm__sha1_final(dm_io dm__sha1_ctx_st *pstCtx,
                           dm_out uint8 au8Digest[DM__WS_SHA1_DIGEST_LEN])
{
  uint64 u64Bits = pstCtx->u64TotalBytes * 8ull;
  uint32 u32I = 0u;

  pstCtx->au8Buf[pstCtx->u32BufLen++] = 0x80u;
  if (pstCtx->u32BufLen > 56u)
  {
    memset(pstCtx->au8Buf + pstCtx->u32BufLen, 0, 64u - pstCtx->u32BufLen);
    dm__sha1_transform(pstCtx->au32State, pstCtx->au8Buf);
    pstCtx->u32BufLen = 0u;
  }
  memset(pstCtx->au8Buf + pstCtx->u32BufLen, 0, 56u - pstCtx->u32BufLen);
  dm__ws_be32_store(pstCtx->au8Buf + 56u, (uint32)(u64Bits >> 32u));
  dm__ws_be32_store(pstCtx->au8Buf + 60u, (uint32)(u64Bits & 0xFFFFFFFFu));
  dm__sha1_transform(pstCtx->au32State, pstCtx->au8Buf);
  for (u32I = 0u; u32I < 5u; u32I++)
  {
    dm__ws_be32_store(au8Digest + ((size_t)u32I * 4u), pstCtx->au32State[u32I]);
  }
  return;
}

static void dm__ws_base64_encode20(dm_in const uint8 au8In[DM__WS_SHA1_DIGEST_LEN],
                                   dm_out char acOut[DM__WS_ACCEPT_B64_LEN + 1u])
{
  static const char s_acB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t uIn = 0u;
  size_t uOut = 0u;

  while (uIn < DM__WS_SHA1_DIGEST_LEN)
  {
    uint32 u32A = (uint32)au8In[uIn];
    uint32 u32B = ((uIn + 1u) < DM__WS_SHA1_DIGEST_LEN) ? (uint32)au8In[uIn + 1u] : 0u;
    uint32 u32C = ((uIn + 2u) < DM__WS_SHA1_DIGEST_LEN) ? (uint32)au8In[uIn + 2u] : 0u;
    uint32 u32Tri = (u32A << 16u) | (u32B << 8u) | u32C;

    acOut[uOut++] = s_acB64[(u32Tri >> 18u) & 0x3Fu];
    acOut[uOut++] = s_acB64[(u32Tri >> 12u) & 0x3Fu];
    if ((uIn + 1u) < DM__WS_SHA1_DIGEST_LEN)
    {
      acOut[uOut++] = s_acB64[(u32Tri >> 6u) & 0x3Fu];
    }
    else
    {
      acOut[uOut++] = '=';
    }
    if ((uIn + 2u) < DM__WS_SHA1_DIGEST_LEN)
    {
      acOut[uOut++] = s_acB64[u32Tri & 0x3Fu];
    }
    else
    {
      acOut[uOut++] = '=';
    }
    uIn += 3u;
  }
  acOut[uOut] = '\0';
  return;
}

int dm__ws_handshake_accept(dm_in const char *pcKey, dm_out char *pcAccept, dm_in size_t uCap)
{
  static const char s_acGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  dm__sha1_ctx_st stSha;
  uint8 au8Digest[DM__WS_SHA1_DIGEST_LEN];

  if ((NULL == pcKey) || ('\0' == pcKey[0]) || (NULL == pcAccept))
  {
    return DM_INVALID;
  }
  if (uCap < (DM__WS_ACCEPT_B64_LEN + 1u))
  {
    return DM_OVERFLOW;
  }
  dm__sha1_init(&stSha);
  dm__sha1_update(&stSha, (const uint8 *)pcKey, strlen(pcKey));
  dm__sha1_update(&stSha, (const uint8 *)s_acGuid, sizeof(s_acGuid) - 1u);
  dm__sha1_final(&stSha, au8Digest);
  dm__ws_base64_encode20(au8Digest, pcAccept);
  return DM_OK;
}

/* ============================ 路由表与会话查找 ============================ */

static void dm__ws_ensure_list(void)
{
  if (0u == g_u8WsListInited)
  {
    dm_list_init(&g_stWsSessions);
    g_u8WsListInited = 1u;
  }
  return;
}

void dm__ws_routes_clear(void)
{
  memset(g_astWsRoutes, 0, sizeof(g_astWsRoutes));
  return;
}

static dm__ws_route_ent_st *dm__ws_route_find(dm_in const char *pcPath)
{
  uint32 u32I = 0u;

  if (NULL == pcPath)
  {
    return NULL;
  }
  for (u32I = 0u; u32I < DM_HTTP_ROUTE_MAX; u32I++)
  {
    if ((0u != g_astWsRoutes[u32I].u8Used) && (0 == strcmp(g_astWsRoutes[u32I].acPath, pcPath)))
    {
      return &g_astWsRoutes[u32I];
    }
  }
  return NULL;
}

int dm__ws_has_route(dm_in const char *pcPath)
{
  return (NULL != dm__ws_route_find(pcPath)) ? 1 : 0;
}

static dm__ws_session_st *dm__ws_session_find(dm_in dm_conn_id_t u64ConnID)
{
  dm_list_node_st *pstNode = NULL;

  if ((0u == g_u8WsListInited) || (DM_CONN_ID_INVALID == u64ConnID))
  {
    return NULL;
  }
  DM_LIST_FOREACH(&g_stWsSessions, pstNode)
  {
    dm__ws_session_st *pstSess = DM_LIST_ENTRY(pstNode, dm__ws_session_st, stNode);
    if (pstSess->u64ConnID == u64ConnID)
    {
      return pstSess;
    }
  }
  return NULL;
}

/* ============================ 帧编码与发送 ============================ */

static void dm__ws_on_write_done(dm_in dm_write_st *pstReq, dm_in int iStatus)
{
  dm__ws_write_st *pstWrite = (dm__ws_write_st *)pstReq->data;
  dm_conn_id_t u64ConnID = DM_CONN_ID_INVALID;
  int iCloseReason = DM_SUCCESS;
  uint8 u8CloseAfter = 0u;

  (void)iStatus;
  if (NULL == pstWrite)
  {
    return;
  }
  u64ConnID = pstWrite->u64ConnID;
  iCloseReason = pstWrite->iCloseReason;
  u8CloseAfter = pstWrite->u8CloseAfter;
  if (0u != pstWrite->u8Sensitive)
  {
    dm_mem_zeroize(pstWrite->au8Data, (size_t)pstWrite->u32Total);
  }
  dm_free_tag(pstWrite);
  if ((0u != u8CloseAfter) && (DM_CONN_ID_INVALID != u64ConnID))
  {
    dm__http_conn_close_by_id(u64ConnID, iCloseReason);
  }
  return;
}

static uint32 dm__ws_encode_hdr(dm_in uint8 u8Op, dm_in uint32 u32Len, dm_out uint8 au8Hdr[10])
{
  au8Hdr[0] = (uint8)(0x80u | (u8Op & 0x0Fu));
  if (u32Len <= 125u)
  {
    au8Hdr[1] = (uint8)u32Len;
    return 2u;
  }
  if (u32Len <= 65535u)
  {
    au8Hdr[1] = 126u;
    au8Hdr[2] = (uint8)((u32Len >> 8u) & 0xFFu);
    au8Hdr[3] = (uint8)(u32Len & 0xFFu);
    return 4u;
  }
  au8Hdr[1] = 127u;
  au8Hdr[2] = 0u;
  au8Hdr[3] = 0u;
  au8Hdr[4] = 0u;
  au8Hdr[5] = 0u;
  dm__ws_be32_store(au8Hdr + 6u, u32Len);
  return 10u;
}

static int dm__ws_send_frame(dm_io dm__ws_session_st *pstSess, dm_in uint8 u8Op,
                             dm_in const void *pvData, dm_in uint32 u32Len, dm_in uint8 u8Sensitive,
                             dm_in uint8 u8CloseAfter)
{
  uint8 au8Hdr[10];
  uint32 u32HdrLen = 0u;
  uint32 u32Total = 0u;
  dm__ws_write_st *pstWrite = NULL;
  dm_buf_st stBuf;
  int iRc = DM_OK;

  if ((NULL == pstSess) || (NULL == pstSess->pstStream))
  {
    return DM_LINK_ERR_STATE;
  }
  if ((0u == u8CloseAfter) && (pstSess->pstStream->write_queue_size >= DM__WS_TX_HIGH_WATER))
  {
    return DM_BUSY;
  }
  u32HdrLen = dm__ws_encode_hdr(u8Op, u32Len, au8Hdr);
  if (u32Len > (UINT_MAX - u32HdrLen))
  {
    return DM_RANGE;
  }
  u32Total = u32HdrLen + u32Len;
  pstWrite =
      (dm__ws_write_st *)dm_malloc_tag(sizeof(dm__ws_write_st) + (size_t)u32Total, DM_MEM_TAG_WS);
  if (NULL == pstWrite)
  {
    return DM_ALLOC;
  }
  memset(&pstWrite->stReq, 0, sizeof(pstWrite->stReq));
  pstWrite->u64ConnID = pstSess->u64ConnID;
  pstWrite->u32Total = u32Total;
  pstWrite->iCloseReason = (0u != u8CloseAfter) ? DM_HTTP_BAD_REQ : DM_SUCCESS;
  pstWrite->u8Sensitive = u8Sensitive;
  pstWrite->u8CloseAfter = u8CloseAfter;
  memcpy(pstWrite->au8Data, au8Hdr, (size_t)u32HdrLen);
  if ((u32Len > 0u) && (NULL != pvData))
  {
    memcpy(pstWrite->au8Data + u32HdrLen, pvData, (size_t)u32Len);
  }
  stBuf = dm_buf_init((char *)pstWrite->au8Data, u32Total);
  pstWrite->stReq.data = pstWrite;

  iRc = dm_write(&pstWrite->stReq, pstSess->pstStream, &stBuf, 1u, dm__ws_on_write_done);
  if (DM_SUCCESS != iRc)
  {
    if (0u != u8Sensitive)
    {
      dm_mem_zeroize(pstWrite->au8Data, (size_t)u32Total);
    }
    dm_free_tag(pstWrite);
    return iRc;
  }
  return DM_OK;
}

static void dm__ws_notify_close(dm_io dm__ws_session_st *pstSess, dm_in uint16 u16Code)
{
  if ((NULL == pstSess) || (0u != pstSess->u8CloseNotified))
  {
    return;
  }
  pstSess->u8CloseNotified = 1u;
  if (NULL != pstSess->pfOnClose)
  {
    pstSess->pfOnClose(pstSess->u64ConnID, u16Code, pstSess->pvUser);
  }
  return;
}

static void dm__ws_send_close_and_drop(dm_io dm__ws_session_st *pstSess, dm_in uint16 u16Code)
{
  uint8 au8Code[2];
  int iRc = DM_OK;

  if ((NULL == pstSess) || (0u != pstSess->u8Closing))
  {
    return;
  }
  pstSess->u8Closing = 1u;
  dm__ws_notify_close(pstSess, u16Code);
  au8Code[0] = (uint8)(((uint32)u16Code >> 8u) & 0xFFu);
  au8Code[1] = (uint8)((uint32)u16Code & 0xFFu);
  iRc = dm__ws_send_frame(pstSess, DM__WS_OP_CLOSE, au8Code, 2u, 0u, 1u);
  if (DM_OK != iRc)
  {
    dm__http_conn_close_by_id(pstSess->u64ConnID, DM_HTTP_BAD_REQ);
  }
  return;
}

/* ============================ RFC 6455 帧解码与分片重组 ============================ */

static int dm__ws_buf_append(dm_io uint8 **ppu8Buf, dm_io uint32 *pu32Len, dm_io uint32 *pu32Cap,
                             dm_in const uint8 *pu8Data, dm_in uint32 u32Add)
{
  uint32 u32Need = 0u;

  if (0u == u32Add)
  {
    return DM_OK;
  }
  if (u32Add > (UINT_MAX - *pu32Len))
  {
    return DM_OVERFLOW;
  }
  u32Need = *pu32Len + u32Add;
  if (u32Need > *pu32Cap)
  {
    uint32 u32NewCap = (*pu32Cap > 0u) ? *pu32Cap : 256u;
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
    pu8New = (uint8 *)dm_malloc_tag((size_t)u32NewCap, DM_MEM_TAG_WS);
    if (NULL == pu8New)
    {
      return DM_ALLOC;
    }
    if (NULL != *ppu8Buf)
    {
      if (*pu32Len > 0u)
      {
        memcpy(pu8New, *ppu8Buf, (size_t)*pu32Len);
      }
      dm_mem_zeroize(*ppu8Buf, (size_t)*pu32Cap);
      dm_free_tag(*ppu8Buf);
    }
    *ppu8Buf = pu8New;
    *pu32Cap = u32NewCap;
  }
  memcpy(*ppu8Buf + *pu32Len, pu8Data, (size_t)u32Add);
  *pu32Len += u32Add;
  return DM_OK;
}

static int dm__ws_parse_hdr(dm_in const uint8 *pu8Buf, dm_in uint32 u32Len,
                            dm_out dm__ws_frame_hdr_st *pstHdr)
{
  uint8 u8Len7 = 0u;
  uint32 u32Pos = 2u;

  if (u32Len < 2u)
  {
    return 0; /* 需要更多字节 */
  }
  memset(pstHdr, 0, sizeof(*pstHdr));
  pstHdr->u8Fin = (uint8)(((uint32)pu8Buf[0] >> 7u) & 1u);
  pstHdr->u8Rsv = (uint8)(((uint32)pu8Buf[0] >> 4u) & 7u);
  pstHdr->u8Op = (uint8)((uint32)pu8Buf[0] & 0x0Fu);
  pstHdr->u8Mask = (uint8)(((uint32)pu8Buf[1] >> 7u) & 1u);
  u8Len7 = (uint8)((uint32)pu8Buf[1] & 0x7Fu);

  if (u8Len7 <= 125u)
  {
    pstHdr->u64PayLen = (uint64)u8Len7;
  }
  else if (126u == u8Len7)
  {
    if (u32Len < 4u)
    {
      return 0;
    }
    pstHdr->u64PayLen = ((uint64)pu8Buf[2] << 8u) | (uint64)pu8Buf[3];
    u32Pos = 4u;
  }
  else
  {
    uint32 u32Hi = 0u;
    uint32 u32Lo = 0u;
    if (u32Len < 10u)
    {
      return 0;
    }
    u32Hi = dm__ws_be32_load(pu8Buf + 2u);
    u32Lo = dm__ws_be32_load(pu8Buf + 6u);
    if (0u != (u32Hi & 0x80000000u))
    {
      return -1;
    }
    pstHdr->u64PayLen = ((uint64)u32Hi << 32u) | (uint64)u32Lo;
    u32Pos = 10u;
  }
  if (0u != pstHdr->u8Mask)
  {
    if (u32Len < (u32Pos + 4u))
    {
      return 0;
    }
    memcpy(pstHdr->au8MaskKey, pu8Buf + u32Pos, 4u);
    u32Pos += 4u;
  }
  pstHdr->u32HdrLen = u32Pos;
  return 1;
}

static int dm__ws_validate_hdr(dm_in const dm__ws_session_st *pstSess,
                               dm_in const dm__ws_frame_hdr_st *pstHdr, dm_out uint16 *pu16Code)
{
  uint8 u8Op = pstHdr->u8Op;

  *pu16Code = 1002u;
  if ((0u != pstHdr->u8Rsv) || (0u == pstHdr->u8Mask))
  {
    return DM_HTTP_BAD_REQ;
  }
  if (u8Op >= 0x8u)
  {
    if ((DM__WS_OP_CLOSE != u8Op) && (DM__WS_OP_PING != u8Op) && (DM__WS_OP_PONG != u8Op))
    {
      return DM_HTTP_BAD_REQ;
    }
    if ((0u == pstHdr->u8Fin) || (pstHdr->u64PayLen > DM__WS_CTRL_MAX_PAYLOAD))
    {
      return DM_HTTP_BAD_REQ;
    }
    return DM_OK;
  }
  if ((DM__WS_OP_CONT != u8Op) && (DM__WS_OP_TEXT != u8Op) && (DM__WS_OP_BIN != u8Op))
  {
    return DM_HTTP_BAD_REQ;
  }
  if ((DM__WS_OP_CONT == u8Op) && (0u == pstSess->u8InFrag))
  {
    return DM_HTTP_BAD_REQ;
  }
  if ((DM__WS_OP_CONT != u8Op) && (0u != pstSess->u8InFrag))
  {
    return DM_HTTP_BAD_REQ;
  }
  if ((pstHdr->u64PayLen > (uint64)pstSess->u32MaxFrame) ||
      ((0u != pstSess->u8InFrag) &&
       (pstHdr->u64PayLen > (uint64)(pstSess->u32MaxFrame - pstSess->u32FragLen))))
  {
    *pu16Code = 1009u;
    return DM_OVERFLOW;
  }
  return DM_OK;
}

static int dm__ws_payload_is_sensitive(dm_in const uint8 *pu8Pay, dm_in uint32 u32Len)
{
  dm_frame_head_st stHead;

  if ((NULL == pu8Pay) || (u32Len < DM_FRAME_HEAD))
  {
    return 0;
  }
  if (0 != dm_frame_get(pu8Pay, &stHead))
  {
    return 0;
  }
  return (0u != (stHead.u8Flag & (uint8)DM_FRAME_F_SENSITIVE)) ? 1 : 0;
}

static int dm__ws_handle_data_frame(dm_io dm__ws_session_st *pstSess,
                                    dm_in const dm__ws_frame_hdr_st *pstHdr, dm_io uint8 *pu8Pay,
                                    dm_in uint32 u32PayLen)
{
  if ((0u == pstSess->u8InFrag) && (0u != pstHdr->u8Fin))
  {
    int iSens = dm__ws_payload_is_sensitive(pu8Pay, u32PayLen);
    bool_t bBin = (DM__WS_OP_BIN == pstHdr->u8Op) ? DM_TRUE : DM_FALSE;
    if (NULL != pstSess->pfOnMsg)
    {
      pstSess->pfOnMsg(pstSess->u64ConnID, bBin, (u32PayLen > 0u) ? pu8Pay : NULL, u32PayLen,
                       pstSess->pvUser);
    }
    if (0 != iSens)
    {
      dm_mem_zeroize(pu8Pay, (size_t)u32PayLen);
    }
    return DM_OK;
  }
  if (0u == pstSess->u8InFrag)
  {
    pstSess->u8InFrag = 1u;
    pstSess->u8FragOp = pstHdr->u8Op;
    pstSess->u32FragLen = 0u;
  }
  if (DM_OK != dm__ws_buf_append(&pstSess->pu8Frag, &pstSess->u32FragLen, &pstSess->u32FragCap,
                                 pu8Pay, u32PayLen))
  {
    dm__ws_send_close_and_drop(pstSess, 1011u);
    return DM_ALLOC;
  }
  if (0u != pstHdr->u8Fin)
  {
    bool_t bBin = (DM__WS_OP_BIN == pstSess->u8FragOp) ? DM_TRUE : DM_FALSE;
    uint32 u32MsgLen = pstSess->u32FragLen;

    pstSess->u8InFrag = 0u;
    pstSess->u32FragLen = 0u;
    if (NULL != pstSess->pfOnMsg)
    {
      pstSess->pfOnMsg(pstSess->u64ConnID, bBin, (u32MsgLen > 0u) ? pstSess->pu8Frag : NULL,
                       u32MsgLen, pstSess->pvUser);
    }
    if ((NULL != pstSess->pu8Frag) && (u32MsgLen > 0u))
    {
      dm_mem_zeroize(pstSess->pu8Frag, (size_t)u32MsgLen);
    }
  }
  return DM_OK;
}

static int dm__ws_dispatch_frame(dm_io dm__ws_session_st *pstSess,
                                 dm_in const dm__ws_frame_hdr_st *pstHdr, dm_io uint8 *pu8Pay,
                                 dm_in uint32 u32PayLen)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < u32PayLen; u32I++)
  {
    pu8Pay[u32I] ^= pstHdr->au8MaskKey[u32I & 3u];
  }
  if (DM__WS_OP_PING == pstHdr->u8Op)
  {
    return dm__ws_send_frame(pstSess, DM__WS_OP_PONG, pu8Pay, u32PayLen, 0u, 0u);
  }
  if (DM__WS_OP_PONG == pstHdr->u8Op)
  {
    return DM_OK;
  }
  if (DM__WS_OP_CLOSE == pstHdr->u8Op)
  {
    if (0u == u32PayLen)
    {
      int iRc = DM_OK;
      pstSess->u8Closing = 1u;
      dm__ws_notify_close(pstSess, 1005u);
      /* RFC 6455 §7.4.1: 1005 禁止写入线协议，空 Close 帧仅回空 Close 帧 */
      iRc = dm__ws_send_frame(pstSess, DM__WS_OP_CLOSE, NULL, 0u, 0u, 1u);
      if (DM_OK != iRc)
      {
        dm__http_conn_close_by_id(pstSess->u64ConnID, DM_SUCCESS);
      }
      return DM_OK;
    }
    if (1u == u32PayLen)
    {
      dm__ws_send_close_and_drop(pstSess, 1002u);
      return DM_OK;
    }
    {
      uint16 u16Code = (uint16)(((uint32)pu8Pay[0] << 8u) | (uint32)pu8Pay[1]);
      if ((u16Code < 1000u) || (1005u == u16Code) || (1006u == u16Code) || (1015u == u16Code))
      {
        dm__ws_send_close_and_drop(pstSess, 1002u);
      }
      else
      {
        dm__ws_send_close_and_drop(pstSess, u16Code);
      }
    }
    return DM_OK;
  }
  return dm__ws_handle_data_frame(pstSess, pstHdr, pu8Pay, u32PayLen);
}

/* ============================ 供 http.c 调用的会话生命周期 ============================ */

void *dm__ws_session_open(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcPath,
                          dm_io dm_stream_st *pstStream, dm_io void *pvHttpConn)
{
  dm__ws_route_ent_st *pstRoute = dm__ws_route_find(pcPath);
  dm__ws_session_st *pstSess = NULL;

  if ((NULL == pstRoute) || (NULL == pstStream))
  {
    return NULL;
  }
  dm__ws_ensure_list();
  pstSess = (dm__ws_session_st *)dm_malloc_tag(sizeof(dm__ws_session_st), DM_MEM_TAG_WS);
  if (NULL == pstSess)
  {
    return NULL;
  }
  memset(pstSess, 0, sizeof(*pstSess));
  dm_list_node_init(&pstSess->stNode);
  pstSess->u64ConnID = u64ConnID;
  pstSess->pstStream = pstStream;
  pstSess->pvHttpConn = pvHttpConn;
  pstSess->pfOnMsg = pstRoute->pfOnMsg;
  pstSess->pfOnClose = pstRoute->pfOnClose;
  pstSess->pvUser = pstRoute->pvUser;
  pstSess->u32MaxFrame = dm__http_max_ws_frame_get();
  dm_list_add_tail(&g_stWsSessions, &pstSess->stNode);
  return pstSess;
}

void dm__ws_session_mark_closing(dm_io void *pvSess)
{
  dm__ws_session_st *pstSess = (dm__ws_session_st *)pvSess;

  if (NULL != pstSess)
  {
    pstSess->u8Closing = 1u;
  }
  return;
}

int dm__ws_session_feed(dm_io void *pvSess, dm_in const uint8 *pu8Data, dm_in uint32 u32Len)
{
  dm__ws_session_st *pstSess = (dm__ws_session_st *)pvSess;
  uint32 u32Off = 0u;

  if ((NULL == pstSess) || (0u != pstSess->u8Closing))
  {
    return DM_OK;
  }
  if (DM_OK !=
      dm__ws_buf_append(&pstSess->pu8Rx, &pstSess->u32RxLen, &pstSess->u32RxCap, pu8Data, u32Len))
  {
    dm__ws_send_close_and_drop(pstSess, 1011u);
    return DM_ALLOC;
  }

  while ((u32Off < pstSess->u32RxLen) && (0u == pstSess->u8Closing))
  {
    dm__ws_frame_hdr_st stHdr;
    uint16 u16ErrCode = 1002u;
    uint32 u32Avail = pstSess->u32RxLen - u32Off;
    uint64 u64Total = 0u;
    uint32 u32Total = 0u;
    uint8 *pu8Pay = NULL;
    uint32 u32PayLen = 0u;
    int iParsed = dm__ws_parse_hdr(pstSess->pu8Rx + u32Off, u32Avail, &stHdr);

    if (0 == iParsed)
    {
      break;
    }
    if ((iParsed < 0) || (DM_OK != dm__ws_validate_hdr(pstSess, &stHdr, &u16ErrCode)))
    {
      dm_link_wire_err_inc();
      dm__ws_send_close_and_drop(pstSess, u16ErrCode);
      break;
    }
    u64Total = (uint64)stHdr.u32HdrLen + stHdr.u64PayLen;
    if ((uint64)u32Avail < u64Total)
    {
      break;
    }
    u32Total = (uint32)u64Total;
    pu8Pay = pstSess->pu8Rx + u32Off + stHdr.u32HdrLen;
    u32PayLen = (uint32)stHdr.u64PayLen;
    (void)dm__ws_dispatch_frame(pstSess, &stHdr, pu8Pay, u32PayLen);
    if (u32PayLen > 0u)
    {
      dm_mem_zeroize(pu8Pay, (size_t)u32PayLen);
    }
    u32Off += u32Total;
  }

  if (u32Off >= pstSess->u32RxLen)
  {
    pstSess->u32RxLen = 0u;
  }
  else if (u32Off > 0u)
  {
    uint32 u32Rem = pstSess->u32RxLen - u32Off;
    memmove(pstSess->pu8Rx, pstSess->pu8Rx + u32Off, (size_t)u32Rem);
    pstSess->u32RxLen = u32Rem;
  }
  return DM_OK;
}

void dm__ws_session_close(dm_io void *pvSess, dm_in int iReason)
{
  dm__ws_session_st *pstSess = (dm__ws_session_st *)pvSess;

  if (NULL == pstSess)
  {
    return;
  }
  pstSess->u8Closing = 1u;
  dm_list_del_node(&pstSess->stNode);
  dm__ws_notify_close(pstSess, (DM_SUCCESS == iReason) ? 1000u : 1006u);
  if (NULL != pstSess->pu8Rx)
  {
    dm_mem_zeroize(pstSess->pu8Rx, (size_t)pstSess->u32RxCap);
    dm_free_tag(pstSess->pu8Rx);
    pstSess->pu8Rx = NULL;
  }
  if (NULL != pstSess->pu8Frag)
  {
    dm_mem_zeroize(pstSess->pu8Frag, (size_t)pstSess->u32FragCap);
    dm_free_tag(pstSess->pu8Frag);
    pstSess->pu8Frag = NULL;
  }
  dm_free_tag(pstSess);
  return;
}

/* ============================ DM_LINK_PROTO_WS(7) 注册 ============================ */

static int dm__ws_proto_send(dm_io void *pvProtoConn, dm_in const dm_link_out_msg_st *pstOut)
{
  dm__ws_session_st *pstSess = (dm__ws_session_st *)pvProtoConn;
  uint8 u8Sens = 0u;

  if ((NULL == pstSess) || (NULL == pstOut))
  {
    return DM_LINK_ERR_ARG;
  }
  u8Sens = (0u != (pstOut->u8Flag & (uint8)DM_FRAME_F_SENSITIVE)) ? 1u : 0u;
  return dm__ws_send_frame(pstSess, DM__WS_OP_BIN, pstOut->pu8Body, pstOut->u32BodyLen, u8Sens, 0u);
}

static void dm__ws_proto_close(dm_io void *pvProtoConn)
{
  dm__ws_session_st *pstSess = (dm__ws_session_st *)pvProtoConn;

  if ((NULL != pstSess) && (DM_CONN_ID_INVALID != pstSess->u64ConnID))
  {
    dm__http_conn_close_by_id(pstSess->u64ConnID, DM_SUCCESS);
  }
  return;
}

int dm__ext_ws_register(void)
{
  static const dm_link_proto_st s_stWsProto = {
      DM_LINK_PROTO_WS, "ws", NULL, NULL, dm__ws_proto_send, dm__ws_proto_close, NULL,
  };
  if (NULL != dm_link_proto_find(DM_LINK_PROTO_WS))
  {
    return DM_OK;
  }
  return dm_link_proto_register(&s_stWsProto);
}

/* ============================ 公开 API 实现 ============================ */

int dm_ws_route(dm_in const char *pcPath, dm_in dm_ws_msg_cb pfOnMsg,
                dm_in dm_ws_close_cb pfOnClose, dm_io void *pvUser)
{
  size_t uLen = 0u;
  uint32 u32I = 0u;
  uint32 u32FreeIdx = DM_HTTP_ROUTE_MAX;

  if ((NULL == pcPath) || ('/' != pcPath[0]) || (NULL == pfOnMsg))
  {
    return DM_INVALID;
  }
  uLen = strlen(pcPath);
  if (uLen >= DM__WS_PATH_MAX)
  {
    return DM_OVERFLOW;
  }
  for (u32I = 0u; u32I < DM_HTTP_ROUTE_MAX; u32I++)
  {
    if (0u != g_astWsRoutes[u32I].u8Used)
    {
      if (0 == strcmp(g_astWsRoutes[u32I].acPath, pcPath))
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
  g_astWsRoutes[u32FreeIdx].u8Used = 1u;
  memcpy(g_astWsRoutes[u32FreeIdx].acPath, pcPath, uLen + 1u);
  g_astWsRoutes[u32FreeIdx].pfOnMsg = pfOnMsg;
  g_astWsRoutes[u32FreeIdx].pfOnClose = pfOnClose;
  g_astWsRoutes[u32FreeIdx].pvUser = pvUser;
  return DM_OK;
}

int dm_ws_send(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bBinary, dm_in const void *pvData,
               dm_in uint32 u32Len)
{
  dm__ws_session_st *pstSess = dm__ws_session_find(u64ConnID);
  uint8 u8Op = (DM_FALSE != bBinary) ? DM__WS_OP_BIN : DM__WS_OP_TEXT;

  if ((u32Len > 0u) && (NULL == pvData))
  {
    return DM_INVALID;
  }
  if ((NULL == pstSess) || (0u != pstSess->u8Closing))
  {
    return DM_LINK_ERR_STATE;
  }
  return dm__ws_send_frame(pstSess, u8Op, pvData, u32Len, 0u, 0u);
}

int dm_ws_send_sensitive(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bBinary,
                         dm_in const void *pvData, dm_in uint32 u32Len)
{
  dm__ws_session_st *pstSess = dm__ws_session_find(u64ConnID);
  uint8 u8Op = (DM_FALSE != bBinary) ? DM__WS_OP_BIN : DM__WS_OP_TEXT;

  if ((u32Len > 0u) && (NULL == pvData))
  {
    return DM_INVALID;
  }
  if ((NULL == pstSess) || (0u != pstSess->u8Closing))
  {
    return DM_LINK_ERR_STATE;
  }
  return dm__ws_send_frame(pstSess, u8Op, pvData, u32Len, 1u, 0u);
}
