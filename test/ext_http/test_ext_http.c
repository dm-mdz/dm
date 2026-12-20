/**
 ******************************************************************************
 * @file    test_ext_http.c
 * @brief   DM 可选扩展 dm_ext_http（DM_EXT_HTTP=ON）全量单元测试。
 *          覆盖 HTTP/1.1 Keep-Alive/chunked/限额/Slowloris/DNS 重绑定、
 *          流式大请求体路由、自定义 X- 头、port=0 回读、WebSocket RFC 6455 与 SSE 背压。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/http.h>
#include <dm/link.h>
#include <dm/link_http.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <signal.h>
#endif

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

static uint64 test__mod_live_bytes(void)
{
  static const int s_aiTags[] = {
      DM_MEM_TAG_EXT_2,   DM_MEM_TAG_EXT_3,      DM_MEM_TAG_LINK_CONN, DM_MEM_TAG_LINK_TX,
      DM_MEM_TAG_LINK_RX, DM_MEM_TAG_LINK_FRAME, DM_MEM_TAG_UV_TIMER,
  };
  uint64 u64Total = 0u;
  size_t uI = 0u;

  for (uI = 0u; uI < ARRAY_SIZE(s_aiTags); uI++)
  {
    dm_mem_tag_stat_st stS;
    memset(&stS, 0, sizeof(stS));
    dm_mem_tag_stat(s_aiTags[uI], &stS);
    u64Total += stS.u64LiveBytes;
  }
  return u64Total;
}

#define TEST_HTTP_PORT_1 18421u
#define TEST_HTTP_PORT_2 18422u
#define TEST_HTTP_PORT_3 18423u
#define TEST_HTTP_PORT_4 18424u
#define TEST_HTTP_PORT_5 18425u

typedef struct test__cli_buf
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  uint8 *pu8Send;
  uint32 u32SendLen;
  uint8 *pu8Rx;
  uint32 u32RxLen;
  uint32 u32RxCap;
  uint32 u32WantRx;
  int iWaitEof;
  int iDone;
  int iErr;
  int iCloseWhenReady;
  int iShutWrAfterSend;
  dm_shutdown_st stShutdown;
  uint64 u64OpenMs;
  uint64 u64CloseMs;
} test__cli_buf_st;

typedef struct test__cli_write
{
  dm_write_st stReq;
  test__cli_buf_st *pstCli;
  uint8 *pu8Data;
} test__cli_write_st;

static void test__cli_on_alloc(dm_in dm_handle_st *pstHandle, dm_in size_t uSuggested,
                               dm_out dm_buf_st *pstBuf)
{
  (void)pstHandle;
  if (uSuggested > 65536u)
  {
    uSuggested = 65536u;
  }
  pstBuf->base = (char *)dm_malloc(uSuggested);
  pstBuf->len = (NULL != pstBuf->base) ? (unsigned int)uSuggested : 0u;
  return;
}

static void test__cli_on_shutdown(dm_in dm_shutdown_st *pstReq, dm_in int iStatus)
{
  (void)pstReq;
  (void)iStatus;
}

static void test__cli_on_write(dm_in dm_write_st *pstReq, dm_in int iStatus)
{
  test__cli_write_st *pstW = (test__cli_write_st *)pstReq->data;
  test__cli_buf_st *pstCli = NULL;

  (void)iStatus;
  if (NULL != pstW)
  {
    pstCli = pstW->pstCli;
    dm_free(pstW->pu8Data);
    dm_free(pstW);
    if ((NULL != pstCli) && (0 != pstCli->iShutWrAfterSend) &&
        (!dm_is_closing((dm_handle_st *)&pstCli->stTcp)))
    {
      pstCli->iShutWrAfterSend = 0;
      (void)dm_shutdown(&pstCli->stShutdown, (dm_stream_st *)&pstCli->stTcp, test__cli_on_shutdown);
    }
  }
  return;
}

static void test__cli_send_raw(test__cli_buf_st *pstCli, const uint8 *pu8Data, uint32 u32Len)
{
  test__cli_write_st *pstW = (test__cli_write_st *)dm_malloc(sizeof(test__cli_write_st));
  dm_buf_st stBuf;

  if (NULL == pstW)
  {
    return;
  }
  memset(pstW, 0, sizeof(*pstW));
  pstW->pstCli = pstCli;
  pstW->pu8Data = (uint8 *)dm_malloc((size_t)u32Len);
  if (NULL == pstW->pu8Data)
  {
    dm_free(pstW);
    return;
  }
  memcpy(pstW->pu8Data, pu8Data, (size_t)u32Len);
  pstW->stReq.data = pstW;
  stBuf = dm_buf_init((char *)pstW->pu8Data, u32Len);
  if (DM_SUCCESS !=
      dm_write(&pstW->stReq, (dm_stream_st *)&pstCli->stTcp, &stBuf, 1u, test__cli_on_write))
  {
    dm_free(pstW->pu8Data);
    dm_free(pstW);
  }
  return;
}

static void test__cli_on_close(dm_in dm_handle_st *pstHandle)
{
  test__cli_buf_st *pstCli = (test__cli_buf_st *)pstHandle;
  pstCli->u64CloseMs = dm_now(dm_default_loop());
  pstCli->iDone = 1;
  return;
}

static void test__cli_close(test__cli_buf_st *pstCli)
{
  if (!dm_is_closing((dm_handle_st *)&pstCli->stTcp))
  {
    dm_close((dm_handle_st *)&pstCli->stTcp, test__cli_on_close);
  }
  return;
}

static void test__cli_on_read(dm_in dm_stream_st *pstStream, dm_in ssize_t iNRead,
                              dm_in const dm_buf_st *pstBuf)
{
  test__cli_buf_st *pstCli = (test__cli_buf_st *)pstStream;

  if (iNRead > 0)
  {
    uint32 u32Add = (uint32)iNRead;
    if ((pstCli->u32RxLen + u32Add + 1u) > pstCli->u32RxCap)
    {
      uint32 u32NewCap = (pstCli->u32RxCap > 0u) ? (pstCli->u32RxCap * 2u) : 1024u;
      while (u32NewCap < (pstCli->u32RxLen + u32Add + 1u))
      {
        u32NewCap *= 2u;
      }
      pstCli->pu8Rx = (uint8 *)dm_realloc(pstCli->pu8Rx, (size_t)u32NewCap);
      pstCli->u32RxCap = u32NewCap;
    }
    memcpy(pstCli->pu8Rx + pstCli->u32RxLen, pstBuf->base, (size_t)u32Add);
    pstCli->u32RxLen += u32Add;
    pstCli->pu8Rx[pstCli->u32RxLen] = '\0';
    if ((0 == pstCli->iWaitEof) && (pstCli->u32WantRx > 0u) &&
        (pstCli->u32RxLen >= pstCli->u32WantRx) && (0 != pstCli->iCloseWhenReady))
    {
      test__cli_close(pstCli);
    }
  }
  else if (iNRead < 0)
  {
    pstCli->iErr = (int)iNRead;
    test__cli_close(pstCli);
  }
  if (NULL != pstBuf->base)
  {
    dm_free(pstBuf->base);
  }
  return;
}

static void test__cli_on_connect(dm_in dm_connect_st *pstReq, dm_in int iStatus)
{
  test__cli_buf_st *pstCli = (test__cli_buf_st *)pstReq->data;

  if (DM_SUCCESS != iStatus)
  {
    pstCli->iErr = iStatus;
    test__cli_close(pstCli);
    return;
  }
  pstCli->u64OpenMs = dm_now(dm_default_loop());
  (void)dm_read_start((dm_stream_st *)&pstCli->stTcp, test__cli_on_alloc, test__cli_on_read);
  if ((NULL != pstCli->pu8Send) && (pstCli->u32SendLen > 0u))
  {
    test__cli_send_raw(pstCli, pstCli->pu8Send, pstCli->u32SendLen);
  }
  return;
}

static void test__cli_run_once(uint16 u16Port, const uint8 *pu8Send, uint32 u32SendLen,
                               int iWaitEof, uint32 u32WantRx, test__cli_buf_st *pstCli)
{
  struct sockaddr_in stAddr;

  memset(pstCli, 0, sizeof(*pstCli));
  pstCli->pu8Send = (uint8 *)pu8Send;
  pstCli->u32SendLen = u32SendLen;
  pstCli->iWaitEof = iWaitEof;
  pstCli->u32WantRx = u32WantRx;
  pstCli->iCloseWhenReady = (0 == iWaitEof) ? 1 : 0;

  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_init(dm_default_loop(), &pstCli->stTcp);
  pstCli->stConn.data = pstCli;
  (void)dm_tcp_connect(&pstCli->stConn, &pstCli->stTcp, (const struct sockaddr *)&stAddr,
                       test__cli_on_connect);
  while (0 == pstCli->iDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  return;
}

static void test__cli_free(test__cli_buf_st *pstCli)
{
  if (NULL != pstCli->pu8Rx)
  {
    dm_free(pstCli->pu8Rx);
    pstCli->pu8Rx = NULL;
  }
  return;
}

/* ---- TC-DM-007 回调与状态 ---- */
static dm_conn_id_t g_u64KaConnID = DM_CONN_ID_INVALID;
static uint32 g_u32KaHits = 0u;
static uint32 g_u32KaSameConn = 0u;
static int g_iChunkedOk = 0;

static void test__http_echo_cb(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  char acResp[64];
  int iLen = 0;

  (void)pvUser;
  if (0 == strcmp(pstReq->pcPath, "/api/ka"))
  {
    g_u32KaHits++;
    if (DM_CONN_ID_INVALID == g_u64KaConnID)
    {
      g_u64KaConnID = pstReq->u64ConnID;
      g_u32KaSameConn = 1u;
    }
    else if (g_u64KaConnID == pstReq->u64ConnID)
    {
      g_u32KaSameConn++;
    }
    if ((NULL != pstReq->pu8Body) && (11u == pstReq->u32BodyLen) &&
        (0 == memcmp(pstReq->pu8Body, "hello-chunk", 11u)))
    {
      g_iChunkedOk = 1;
    }
    iLen = snprintf(acResp, sizeof(acResp), "ok-%u", g_u32KaHits);
    (void)dm_http_reply(pstReq->u64ConnID, 200, "text/plain", acResp, (uint32)iLen);
    return;
  }
  (void)dm_http_reply(pstReq->u64ConnID, 200, "text/plain", "pong", 4u);
  return;
}

static void test__tc_dm_007_keepalive_and_limits(void)
{
  test__cli_buf_st stCli;
  char acKaReqs[1024];
  int iOff = 0;
  char *pcBigHdr = NULL;
  char *pcBigBody = NULL;
  int iLen = 0;

  TEST_CASE("TC-DM-007: HTTP Keep-Alive x5, chunked, >16KB hdr, >1MB body, traversal & %00");
  TEST_CHECK(DM_OK == dm_link_init());
  TEST_CHECK(DM_OK == dm_http_config_set(NULL));
  TEST_CHECK(DM_OK == dm_ext_http_register());
  TEST_CHECK(DM_OK == dm_ext_http_register()); /* 幂等 */
  TEST_CHECK(NULL != dm_link_proto_find(DM_LINK_PROTO_HTTP));
  TEST_CHECK(NULL != dm_link_proto_find(DM_LINK_PROTO_WS));
  TEST_CHECK(DM_OK == dm_http_route("/api", test__http_echo_cb, NULL));
  TEST_CHECK(DM_EXISTS == dm_http_route("/api", test__http_echo_cb, NULL));
  TEST_CHECK(DM_OK == dm_link_listen(DM_LINK_PROTO_HTTP, "127.0.0.1", TEST_HTTP_PORT_1));

  /* 1) 同连接 5 次 Keep-Alive（含 1 次 chunked POST + 1 次 Authorization 敏感头） */
  g_u64KaConnID = DM_CONN_ID_INVALID;
  g_u32KaHits = 0u;
  g_u32KaSameConn = 0u;
  g_iChunkedOk = 0;
  iOff =
      snprintf(acKaReqs, sizeof(acKaReqs),
               "GET /api/ka?n=1 HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer topsec\r\n\r\n"
               "GET /api/ka?n=2 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
               "POST /api/ka HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\n\r\n"
               "5\r\nhello\r\n6\r\n-chunk\r\n0\r\n\r\n"
               "GET /api/ka?n=4 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
               "GET /api/ka?n=5 HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
  test__cli_run_once(TEST_HTTP_PORT_1, (const uint8 *)acKaReqs, (uint32)iOff, 1, 0u, &stCli);
  TEST_CHECK(5u == g_u32KaHits);
  TEST_CHECK(5u == g_u32KaSameConn);
  TEST_CHECK(1 == g_iChunkedOk);
  TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "ok-5")));
  test__cli_free(&stCli);

  /* 2) 20 KB 请求头 -> 431 并关连 */
  pcBigHdr = (char *)dm_malloc(21000u);
  TEST_CHECK(NULL != pcBigHdr);
  iLen = snprintf(pcBigHdr, 21000u, "GET /api/ping HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Big: ");
  memset(pcBigHdr + iLen, 'A', 20000u);
  memcpy(pcBigHdr + iLen + 20000u, "\r\n\r\n", 4u);
  test__cli_run_once(TEST_HTTP_PORT_1, (const uint8 *)pcBigHdr, (uint32)(iLen + 20004), 1, 0u,
                     &stCli);
  TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "431")));
  test__cli_free(&stCli);
  dm_free(pcBigHdr);

  /* 3) 1.5 MB 请求体 -> 413 Payload Too Large 并关连 */
  pcBigBody = (char *)dm_malloc(1024u);
  TEST_CHECK(NULL != pcBigBody);
  iLen = snprintf(pcBigBody, 1024u,
                  "POST /api/ping HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                  "Content-Length: 1572864\r\n\r\nhello");
  test__cli_run_once(TEST_HTTP_PORT_1, (const uint8 *)pcBigBody, (uint32)iLen, 1, 0u, &stCli);
  TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "413")));
  test__cli_free(&stCli);
  dm_free(pcBigBody);

  /* 4) 路径穿越 .. 与 %00 与畸形报文 -> 400 Bad Request */
  {
    const char *pcTrav = "GET /api/../secret HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    const char *pcNull = "GET /api/a%00b HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    const char *pcBad = "BADMETHOD_BROKEN\r\n\r\n";

    test__cli_run_once(TEST_HTTP_PORT_1, (const uint8 *)pcTrav, (uint32)strlen(pcTrav), 1, 0u,
                       &stCli);
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "400")));
    test__cli_free(&stCli);

    test__cli_run_once(TEST_HTTP_PORT_1, (const uint8 *)pcNull, (uint32)strlen(pcNull), 1, 0u,
                       &stCli);
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "400")));
    test__cli_free(&stCli);

    test__cli_run_once(TEST_HTTP_PORT_1, (const uint8 *)pcBad, (uint32)strlen(pcBad), 1, 0u,
                       &stCli);
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "400")));
    test__cli_free(&stCli);
  }

  dm_link_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK(0u == test__mod_live_bytes());
  return;
}

/* ---- TC-DM-008: Slowloris 与 DNS 重绑定 ---- */
static void test__tc_dm_008_slowloris_and_dns_rebind(void)
{
  dm_http_opt_st stOpt;
  test__cli_buf_st stCli;
  uint64 u64Elapsed = 0u;

  TEST_CASE("TC-DM-008: Slowloris header timeout & localhost-only Host/Origin 403");
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u32HeaderTimeoutMs = 1000u;
  stOpt.bLocalhostOnly = DM_TRUE;
  TEST_CHECK(DM_OK == dm_http_config_set(&stOpt));
  TEST_CHECK(DM_OK == dm_link_init());
  TEST_CHECK(DM_OK == dm_ext_http_register());
  TEST_CHECK(DM_OK == dm_http_route("/api", test__http_echo_cb, NULL));
  TEST_CHECK(DM_OK == dm_link_listen(DM_LINK_PROTO_HTTP, "127.0.0.1", TEST_HTTP_PORT_2));

  /* 1) 半包请求头静默等待 -> 1000ms~1400ms 服务端主动断连 */
  {
    const char *pcHalf = "GET /api/ping HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    test__cli_run_once(TEST_HTTP_PORT_2, (const uint8 *)pcHalf, (uint32)strlen(pcHalf), 1, 0u,
                       &stCli);
    u64Elapsed = stCli.u64CloseMs - stCli.u64OpenMs;
    TEST_CHECK((u64Elapsed >= 900u) && (u64Elapsed <= 1500u));
    test__cli_free(&stCli);
  }

  /* 2) 非本机 Host 与非白名单 Origin -> 403；合法 127.0.0.1 -> 200 */
  {
    const char *pcEvilHost = "GET /api/ping HTTP/1.1\r\nHost: evil.com\r\n\r\n";
    const char *pcEvilOrig = "GET /api/ping HTTP/1.1\r\nHost: 127.0.0.1:18422\r\n"
                             "Origin: https://evil.com\r\n\r\n";
    const char *pcGood = "GET /api/ping HTTP/1.1\r\nHost: 127.0.0.1:18422\r\n"
                         "Origin: http://localhost:3000\r\nConnection: close\r\n\r\n";

    test__cli_run_once(TEST_HTTP_PORT_2, (const uint8 *)pcEvilHost, (uint32)strlen(pcEvilHost), 1,
                       0u, &stCli);
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "403")));
    test__cli_free(&stCli);

    test__cli_run_once(TEST_HTTP_PORT_2, (const uint8 *)pcEvilOrig, (uint32)strlen(pcEvilOrig), 1,
                       0u, &stCli);
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "403")));
    test__cli_free(&stCli);

    test__cli_run_once(TEST_HTTP_PORT_2, (const uint8 *)pcGood, (uint32)strlen(pcGood), 1, 0u,
                       &stCli);
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "200 OK")));
    test__cli_free(&stCli);
  }

  TEST_CHECK(DM_OK == dm_http_config_set(NULL));
  dm_link_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK(0u == test__mod_live_bytes());
  return;
}

/* ---- TC-DM-009: WebSocket RFC 6455 分片/大包/掩码/超限/Ping/敏感帧 ---- */
static uint32 g_u32WsMsgs = 0u;
static int g_iWsFragOk = 0;
static int g_iWsBigOk = 0;
static uint16 g_u16WsLastClose = 0u;

static void test__ws_on_msg(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bBinary,
                            dm_in const uint8 *pu8Data, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)pvUser;
  g_u32WsMsgs++;
  if ((DM_FALSE == bBinary) && (15u == u32Len) && (0 == memcmp(pu8Data, "part1part2part3", 15u)))
  {
    g_iWsFragOk = 1;
    (void)dm_ws_send_sensitive(u64ConnID, DM_FALSE, "secret-ack", 10u);
    return;
  }
  if ((DM_TRUE == bBinary) && (70000u == u32Len))
  {
    g_iWsBigOk = (0x5Au == pu8Data[0]) && (0x5Au == pu8Data[69999]) ? 1 : 0;
    (void)dm_ws_send(u64ConnID, DM_TRUE, pu8Data, u32Len);
  }
  return;
}

static void test__ws_on_close(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16Code,
                              dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)pvUser;
  g_u16WsLastClose = u16Code;
  return;
}

static uint32 test__ws_build_client_frame(uint8 *pu8Out, uint8 u8Fin, uint8 u8Op, uint8 u8Mask,
                                          const uint8 *pu8Pay, uint32 u32Len)
{
  static const uint8 s_au8Mask[4] = {0x37u, 0xFAu, 0x21u, 0x3Du};
  uint32 u32Pos = 0u;
  uint32 u32I = 0u;

  pu8Out[u32Pos++] = (uint8)(((u8Fin ? 0x80u : 0u) | (u8Op & 0x0Fu)));
  if (u32Len <= 125u)
  {
    pu8Out[u32Pos++] = (uint8)((u8Mask ? 0x80u : 0u) | u32Len);
  }
  else if (u32Len <= 65535u)
  {
    pu8Out[u32Pos++] = (uint8)((u8Mask ? 0x80u : 0u) | 126u);
    pu8Out[u32Pos++] = (uint8)((u32Len >> 8u) & 0xFFu);
    pu8Out[u32Pos++] = (uint8)(u32Len & 0xFFu);
  }
  else
  {
    pu8Out[u32Pos++] = (uint8)((u8Mask ? 0x80u : 0u) | 127u);
    pu8Out[u32Pos++] = 0u;
    pu8Out[u32Pos++] = 0u;
    pu8Out[u32Pos++] = 0u;
    pu8Out[u32Pos++] = 0u;
    pu8Out[u32Pos++] = (uint8)((u32Len >> 24u) & 0xFFu);
    pu8Out[u32Pos++] = (uint8)((u32Len >> 16u) & 0xFFu);
    pu8Out[u32Pos++] = (uint8)((u32Len >> 8u) & 0xFFu);
    pu8Out[u32Pos++] = (uint8)(u32Len & 0xFFu);
  }
  if (0u != u8Mask)
  {
    memcpy(pu8Out + u32Pos, s_au8Mask, 4u);
    u32Pos += 4u;
  }
  for (u32I = 0u; u32I < u32Len; u32I++)
  {
    pu8Out[u32Pos + u32I] =
        (0u != u8Mask) ? (uint8)(pu8Pay[u32I] ^ s_au8Mask[u32I & 3u]) : pu8Pay[u32I];
  }
  return u32Pos + u32Len;
}

static void test__tc_dm_009_ws_rfc6455(void)
{
  static const char s_acWsReq[] = "GET /ws/echo HTTP/1.1\r\n"
                                  "Host: 127.0.0.1\r\n"
                                  "Upgrade: websocket\r\n"
                                  "Connection: Upgrade\r\n"
                                  "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                  "Sec-WebSocket-Version: 13\r\n\r\n";
  test__cli_buf_st stCli;
  uint8 *pu8Pkt = NULL;
  uint32 u32Off = 0u;
  uint8 *pu8Big = NULL;

  TEST_CASE("TC-DM-009: WS RFC 6455 accept, 3-frag, 70KB, Ping->Pong, MASK=0(1002), >1MB(1009)");
  TEST_CHECK(DM_OK == dm_link_init());
  TEST_CHECK(DM_OK == dm_ext_http_register());
  TEST_CHECK(DM_OK == dm_ws_route("/ws/echo", test__ws_on_msg, test__ws_on_close, NULL));
  TEST_CHECK(DM_OK == dm_link_listen(DM_LINK_PROTO_HTTP, "127.0.0.1", TEST_HTTP_PORT_3));

  /* 1) 握手 + 3 片分片 + 70KB 大载荷 + Ping + Close(1000) 一次性粘包流测试 */
  g_u32WsMsgs = 0u;
  g_iWsFragOk = 0;
  g_iWsBigOk = 0;
  g_u16WsLastClose = 0u;

  pu8Pkt = (uint8 *)dm_malloc(80000u);
  pu8Big = (uint8 *)dm_malloc(70000u);
  TEST_CHECK((NULL != pu8Pkt) && (NULL != pu8Big));
  memset(pu8Big, 0x5A, 70000u);

  memcpy(pu8Pkt, s_acWsReq, sizeof(s_acWsReq) - 1u);
  u32Off = (uint32)(sizeof(s_acWsReq) - 1u);
  u32Off += test__ws_build_client_frame(pu8Pkt + u32Off, 0u, 1u, 1u, (const uint8 *)"part1", 5u);
  u32Off += test__ws_build_client_frame(pu8Pkt + u32Off, 0u, 0u, 1u, (const uint8 *)"part2", 5u);
  u32Off += test__ws_build_client_frame(pu8Pkt + u32Off, 1u, 0u, 1u, (const uint8 *)"part3", 5u);
  u32Off += test__ws_build_client_frame(pu8Pkt + u32Off, 1u, 2u, 1u, pu8Big, 70000u);
  u32Off += test__ws_build_client_frame(pu8Pkt + u32Off, 1u, 9u, 1u, (const uint8 *)"ping!", 5u);
  {
    uint8 au8Close1000[2] = {0x03u, 0xE8u};
    u32Off += test__ws_build_client_frame(pu8Pkt + u32Off, 1u, 8u, 1u, au8Close1000, 2u);
  }
  test__cli_run_once(TEST_HTTP_PORT_3, pu8Pkt, u32Off, 1, 0u, &stCli);
  TEST_CHECK(1 == g_iWsFragOk);
  TEST_CHECK(1 == g_iWsBigOk);
  TEST_CHECK(1000u == g_u16WsLastClose);
  TEST_CHECK((NULL != stCli.pu8Rx) &&
             (NULL != strstr((const char *)stCli.pu8Rx, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=")));
  /* 验证收到敏感回包 "secret-ack"、70KB 回包与 Pong "ping!" */
  {
    const char *pcHdrEnd =
        (NULL != stCli.pu8Rx) ? strstr((const char *)stCli.pu8Rx, "\r\n\r\n") : NULL;
    TEST_CHECK(NULL != pcHdrEnd);
    if (NULL != pcHdrEnd)
    {
      const uint8 *pu8F = (const uint8 *)(pcHdrEnd + 4u);
      size_t uRem = stCli.u32RxLen - (size_t)(pu8F - stCli.pu8Rx);
      /* 帧 1: text "secret-ack" (2 + 10 = 12B) */
      TEST_CHECK((uRem >= 12u) && (0x81u == pu8F[0]) && (10u == pu8F[1]) &&
                 (0 == memcmp(pu8F + 2u, "secret-ack", 10u)));
      pu8F += 12u;
      uRem -= 12u;
      /* 帧 2: binary 70000B (10 + 70000 = 70010B) */
      TEST_CHECK((uRem >= 70010u) && (0x82u == pu8F[0]) && (127u == pu8F[1]) &&
                 (0x5Au == pu8F[10]) && (0x5Au == pu8F[70009]));
      pu8F += 70010u;
      uRem -= 70010u;
      /* 帧 3: Pong "ping!" (2 + 5 = 7B) */
      TEST_CHECK((uRem >= 7u) && (0x8Au == pu8F[0]) && (5u == pu8F[1]) &&
                 (0 == memcmp(pu8F + 2u, "ping!", 5u)));
    }
  }
  test__cli_free(&stCli);
  dm_free(pu8Big);

  /* 2) 无掩码帧 MASK=0 -> Close 1002 并断连 */
  g_u16WsLastClose = 0u;
  memcpy(pu8Pkt, s_acWsReq, sizeof(s_acWsReq) - 1u);
  u32Off = (uint32)(sizeof(s_acWsReq) - 1u);
  u32Off += test__ws_build_client_frame(pu8Pkt + u32Off, 1u, 1u, 0u, (const uint8 *)"bad", 3u);
  test__cli_run_once(TEST_HTTP_PORT_3, pu8Pkt, u32Off, 1, 0u, &stCli);
  TEST_CHECK(1002u == g_u16WsLastClose);
  {
    const char *pcEnd =
        (NULL != stCli.pu8Rx) ? strstr((const char *)stCli.pu8Rx, "\r\n\r\n") : NULL;
    TEST_CHECK((NULL != pcEnd) && ((size_t)(stCli.u32RxLen - (size_t)((const uint8 *)(pcEnd + 4u) -
                                                                      stCli.pu8Rx)) >= 4u));
    if (NULL != pcEnd)
    {
      const uint8 *pu8C = (const uint8 *)(pcEnd + 4u);
      TEST_CHECK((0x88u == pu8C[0]) && (2u == pu8C[1]) && (0x03u == pu8C[2]) && (0xEAu == pu8C[3]));
    }
  }
  test__cli_free(&stCli);

  /* 3) 超 1MB 帧声明 -> Close 1009 并断连 */
  g_u16WsLastClose = 0u;
  memcpy(pu8Pkt, s_acWsReq, sizeof(s_acWsReq) - 1u);
  u32Off = (uint32)(sizeof(s_acWsReq) - 1u);
  /* 手工构造 MASK=1、长度声明为 1MB + 1 (0x00100001) 的帧头（14 字节） */
  pu8Pkt[u32Off++] = 0x82u;
  pu8Pkt[u32Off++] = 0xFFu;
  pu8Pkt[u32Off++] = 0x00u;
  pu8Pkt[u32Off++] = 0x00u;
  pu8Pkt[u32Off++] = 0x00u;
  pu8Pkt[u32Off++] = 0x00u;
  pu8Pkt[u32Off++] = 0x00u;
  pu8Pkt[u32Off++] = 0x10u;
  pu8Pkt[u32Off++] = 0x00u;
  pu8Pkt[u32Off++] = 0x01u;
  pu8Pkt[u32Off++] = 0x11u;
  pu8Pkt[u32Off++] = 0x22u;
  pu8Pkt[u32Off++] = 0x33u;
  pu8Pkt[u32Off++] = 0x44u;
  test__cli_run_once(TEST_HTTP_PORT_3, pu8Pkt, u32Off, 1, 0u, &stCli);
  TEST_CHECK(1009u == g_u16WsLastClose);
  {
    const char *pcEnd =
        (NULL != stCli.pu8Rx) ? strstr((const char *)stCli.pu8Rx, "\r\n\r\n") : NULL;
    if (NULL != pcEnd)
    {
      const uint8 *pu8C = (const uint8 *)(pcEnd + 4u);
      TEST_CHECK((0x88u == pu8C[0]) && (2u == pu8C[1]) && (0x03u == pu8C[2]) && (0xF1u == pu8C[3]));
    }
  }
  test__cli_free(&stCli);
  dm_free(pu8Pkt);

  dm_link_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK(0u == test__mod_live_bytes());
  return;
}

/* ---- TC-DM-010: SSE 流式与 2MB 背压 ---- */
static dm_conn_id_t g_u64SseConnID = DM_CONN_ID_INVALID;
static int g_iSseStarted = 0;

static void test__sse_route_cb(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  (void)pvUser;
  if (DM_OK == dm_http_sse_begin(pstReq->u64ConnID))
  {
    g_u64SseConnID = pstReq->u64ConnID;
    g_iSseStarted = 1;
    (void)dm_http_sse_send(pstReq->u64ConnID, "init", "ready");
  }
  return;
}

static void test__tc_dm_010_sse_backpressure(void)
{
  static const char s_acSseReq[] = "GET /sse/events HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
  test__cli_buf_st stCli;
  struct sockaddr_in stAddr;
  char *pcChunk = NULL;
  int iHitBusy = 0;
  uint32 u32I = 0u;

  TEST_CASE("TC-DM-010: SSE streaming & >2MB backpressure returns DM_BUSY");
  TEST_CHECK(DM_OK == dm_link_init());
  TEST_CHECK(DM_OK == dm_ext_http_register());
  TEST_CHECK(DM_OK == dm_http_route("/sse", test__sse_route_cb, NULL));
  TEST_CHECK(DM_OK == dm_link_listen(DM_LINK_PROTO_HTTP, "127.0.0.1", TEST_HTTP_PORT_4));

  g_u64SseConnID = DM_CONN_ID_INVALID;
  g_iSseStarted = 0;

  memset(&stCli, 0, sizeof(stCli));
  stCli.pu8Send = (uint8 *)s_acSseReq;
  stCli.u32SendLen = (uint32)(sizeof(s_acSseReq) - 1u);
  stCli.iWaitEof = 1;
  (void)dm_ip4_addr("127.0.0.1", (int)TEST_HTTP_PORT_4, &stAddr);
  (void)dm_tcp_init(dm_default_loop(), &stCli.stTcp);
  stCli.stConn.data = &stCli;
  (void)dm_tcp_connect(&stCli.stConn, &stCli.stTcp, (const struct sockaddr *)&stAddr,
                       test__cli_on_connect);

  /* 等待客户端收到 SSE 响应头与首条事件 */
  while ((0 == stCli.iDone) &&
         ((NULL == stCli.pu8Rx) || (NULL == strstr((const char *)stCli.pu8Rx, "data: ready"))))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  TEST_CHECK(1 == g_iSseStarted);
  TEST_CHECK((NULL != stCli.pu8Rx) &&
             (NULL != strstr((const char *)stCli.pu8Rx, "text/event-stream")));
  TEST_CHECK((NULL != stCli.pu8Rx) &&
             (NULL != strstr((const char *)stCli.pu8Rx, "event: init\ndata: ready\n\n")));

  /* 客户端暂停读取 TCP 缓冲，服务端持续灌入 > 2.5MB 直到触发 DM_BUSY */
  (void)dm_read_stop((dm_stream_st *)&stCli.stTcp);
  pcChunk = (char *)dm_malloc(16385u);
  TEST_CHECK(NULL != pcChunk);
  memset(pcChunk, 'X', 16384u);
  pcChunk[16384] = '\0';

  for (u32I = 0u; u32I < 400u; u32I++)
  {
    int iRc = dm_http_sse_send(g_u64SseConnID, "tick", pcChunk);
    if (DM_BUSY == iRc)
    {
      iHitBusy = 1;
      break;
    }
    TEST_CHECK(DM_OK == iRc);
  }
  TEST_CHECK(1 == iHitBusy);
  dm_free(pcChunk);

  test__cli_close(&stCli);
  dm_link_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  test__cli_free(&stCli);
  TEST_CHECK(0u == test__mod_live_bytes());
  return;
}

/* ---- 红队审计回归：管线化 SSE/CLOSING、非 GET WS、空 Close、WS 关态拦截与敏感擦零探针 ---- */
static uint32 g_u32CloseMidHits = 0u;
static int g_iSendAfterCloseRc = DM_OK;
static const uint8 *g_pu8SensProbePtr = NULL;
static uint32 g_u32SensProbeLen = 0u;
static int g_iSensWipedOk = 0;

static void test__ws_close_mid_msg(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bBinary,
                                   dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                                   dm_io void *pvUser)
{
  (void)bBinary;
  (void)pu8Data;
  (void)u32Len;
  (void)pvUser;
  g_u32CloseMidHits++;
  (void)dm_link_close(u64ConnID);
  g_iSendAfterCloseRc = dm_ws_send(u64ConnID, DM_FALSE, "nope", 4u);
  return;
}

static void test__ws_sens_probe_msg(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bBinary,
                                    dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                                    dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)bBinary;
  (void)pvUser;
  if (NULL == g_pu8SensProbePtr)
  {
    g_pu8SensProbePtr = pu8Data;
    g_u32SensProbeLen = u32Len;
    return;
  }
  if ((NULL != g_pu8SensProbePtr) && (g_u32SensProbeLen > 0u))
  {
    uint32 u32I = 0u;
    int iAllZero = 1;
    for (u32I = 0u; u32I < g_u32SensProbeLen; u32I++)
    {
      if (0u != g_pu8SensProbePtr[u32I])
      {
        iAllZero = 0;
        break;
      }
    }
    g_iSensWipedOk = iAllZero;
  }
  return;
}

static void test__tc_redteam_regressions(void)
{
  test__cli_buf_st stCli;
  struct sockaddr_in stAddr;
  uint8 *pu8Pkt = NULL;
  uint32 u32Off = 0u;

  TEST_CASE("RedTeam regressions: pipelined SSE/close, non-GET WS, empty Close, mid-close, wipe");
  TEST_CHECK(DM_OK == dm_link_init());
  TEST_CHECK(DM_OK == dm_ext_http_register());
  TEST_CHECK(DM_OK == dm_http_route("/api", test__http_echo_cb, NULL));
  TEST_CHECK(DM_OK == dm_http_route("/sse", test__sse_route_cb, NULL));
  TEST_CHECK(DM_OK == dm_ws_route("/ws/closemid", test__ws_close_mid_msg, test__ws_on_close, NULL));
  TEST_CHECK(DM_OK == dm_ws_route("/ws/sens", test__ws_sens_probe_msg, test__ws_on_close, NULL));
  TEST_CHECK(DM_OK == dm_link_listen(DM_LINK_PROTO_HTTP, "127.0.0.1", TEST_HTTP_PORT_5));

  /* 1) P0-4: 管线化 GET /sse/events + GET /api/ka 同包发送：SSE 不被劫持、后续请求不触发 */
  g_u32KaHits = 0u;
  g_u64SseConnID = DM_CONN_ID_INVALID;
  g_iSseStarted = 0;
  {
    static const char s_acPipeSse[] = "GET /sse/events HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                                      "GET /api/ka HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    memset(&stCli, 0, sizeof(stCli));
    stCli.pu8Send = (uint8 *)s_acPipeSse;
    stCli.u32SendLen = (uint32)(sizeof(s_acPipeSse) - 1u);
    stCli.iWaitEof = 1;
    (void)dm_ip4_addr("127.0.0.1", (int)TEST_HTTP_PORT_5, &stAddr);
    (void)dm_tcp_init(dm_default_loop(), &stCli.stTcp);
    stCli.stConn.data = &stCli;
    (void)dm_tcp_connect(&stCli.stConn, &stCli.stTcp, (const struct sockaddr *)&stAddr,
                         test__cli_on_connect);
    while ((0 == stCli.iDone) &&
           ((NULL == stCli.pu8Rx) || (NULL == strstr((const char *)stCli.pu8Rx, "data: ready"))))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    TEST_CHECK(1 == g_iSseStarted);
    TEST_CHECK(0u == g_u32KaHits);
    TEST_CHECK(DM_OK == dm_http_sse_send(g_u64SseConnID, "after", "still-sse"));
    while ((0 == stCli.iDone) &&
           ((NULL == stCli.pu8Rx) || (NULL == strstr((const char *)stCli.pu8Rx, "still-sse"))))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL == strstr((const char *)stCli.pu8Rx, "400")));
    test__cli_close(&stCli);
    while (0 == stCli.iDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    test__cli_free(&stCli);
  }

  /* 2) P0-4: 管线化 Connection: close 后跟第 2 请求不触发、不回 400 */
  g_u32KaHits = 0u;
  {
    const char *pcPipeClose =
        "GET /api/ping HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"
        "GET /api/ka HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    test__cli_run_once(TEST_HTTP_PORT_5, (const uint8 *)pcPipeClose, (uint32)strlen(pcPipeClose), 1,
                       0u, &stCli);
    TEST_CHECK(0u == g_u32KaHits);
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "pong")) &&
               (NULL == strstr((const char *)stCli.pu8Rx, "400")));
    test__cli_free(&stCli);
  }

  /* 3) P2-3: 非 GET 的 WebSocket 升级 -> 405 Method Not Allowed */
  {
    const char *pcPostWs = "POST /ws/sens HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
                           "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                           "Sec-WebSocket-Version: 13\r\n\r\n";
    test__cli_run_once(TEST_HTTP_PORT_5, (const uint8 *)pcPostWs, (uint32)strlen(pcPostWs), 1, 0u,
                       &stCli);
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "405")));
    test__cli_free(&stCli);
  }

  pu8Pkt = (uint8 *)dm_malloc(2048u);
  TEST_CHECK(NULL != pu8Pkt);

  /* 4) P1-4: WS 回调内 dm_link_close 立即阻断同包后续帧与写操作 */
  {
    static const char s_acWsCloseMid[] =
        "GET /ws/closemid HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    g_u32CloseMidHits = 0u;
    g_iSendAfterCloseRc = DM_OK;
    memcpy(pu8Pkt, s_acWsCloseMid, sizeof(s_acWsCloseMid) - 1u);
    u32Off = (uint32)(sizeof(s_acWsCloseMid) - 1u);
    u32Off += test__ws_build_client_frame(pu8Pkt + u32Off, 1u, 1u, 1u, (const uint8 *)"first", 5u);
    u32Off += test__ws_build_client_frame(pu8Pkt + u32Off, 1u, 1u, 1u, (const uint8 *)"second", 6u);
    test__cli_run_once(TEST_HTTP_PORT_5, pu8Pkt, u32Off, 1, 0u, &stCli);
    TEST_CHECK(1u == g_u32CloseMidHits);
    TEST_CHECK(DM_LINK_ERR_STATE == g_iSendAfterCloseRc);
    test__cli_free(&stCli);
  }

  /* 5) P1-4 + P2-3: 敏感帧消费后立即擦零 pu8Rx 探针 + 空 Close 帧回空 Close(不发 1005) */
  {
    static const char s_acWsSens[] =
        "GET /ws/sens HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    g_pu8SensProbePtr = NULL;
    g_u32SensProbeLen = 0u;
    g_iSensWipedOk = 0;
    g_u16WsLastClose = 0u;
    memcpy(pu8Pkt, s_acWsSens, sizeof(s_acWsSens) - 1u);
    u32Off = (uint32)(sizeof(s_acWsSens) - 1u);
    u32Off += test__ws_build_client_frame(pu8Pkt + u32Off, 1u, 1u, 1u,
                                          (const uint8 *)"TOPSECRET_WS_RX_PAYLOAD_12345678", 32u);
    u32Off += test__ws_build_client_frame(pu8Pkt + u32Off, 1u, 1u, 1u, (const uint8 *)"probe", 5u);
    u32Off += test__ws_build_client_frame(pu8Pkt + u32Off, 1u, 8u, 1u, NULL, 0u);
    test__cli_run_once(TEST_HTTP_PORT_5, pu8Pkt, u32Off, 1, 0u, &stCli);
    TEST_CHECK(1 == g_iSensWipedOk);
    TEST_CHECK(1005u == g_u16WsLastClose);
    {
      const char *pcEnd =
          (NULL != stCli.pu8Rx) ? strstr((const char *)stCli.pu8Rx, "\r\n\r\n") : NULL;
      TEST_CHECK(NULL != pcEnd);
      if (NULL != pcEnd)
      {
        const uint8 *pu8C = (const uint8 *)(pcEnd + 4u);
        size_t uRem = stCli.u32RxLen - (size_t)(pu8C - stCli.pu8Rx);
        /* 仅回 2 字节空 Close 帧 (0x88, 0x00)，严禁在线协议发送 1005 */
        TEST_CHECK((2u == uRem) && (0x88u == pu8C[0]) && (0x00u == pu8C[1]));
      }
    }
    test__cli_free(&stCli);
  }

  dm_free(pu8Pkt);
  dm_link_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK(0u == test__mod_live_bytes());
  return;
}

typedef struct test__stream_ctx
{
  dm_conn_id_t u64ConnID;
  uint64 u64Bytes;
  uint32 u32Chunks;
  uint32 u32XorSum;
  char acToken[64];
} test__stream_ctx_st;

static int test__stream_on_head(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser,
                                dm_out void **ppvStreamCtx)
{
  test__stream_ctx_st *pstCtx = (test__stream_ctx_st *)pvUser;
  const char *pcTok = NULL;

  if ((NULL == pstReq) || (NULL == pstCtx) || (NULL == ppvStreamCtx))
  {
    return DM_INVALID;
  }
  memset(pstCtx, 0, sizeof(*pstCtx));
  pstCtx->u64ConnID = pstReq->u64ConnID;
  pcTok = dm_http_req_header_get(pstReq, "x-custom-token");
  if (NULL != pcTok)
  {
    (void)snprintf(pstCtx->acToken, sizeof(pstCtx->acToken), "%s", pcTok);
  }
  *ppvStreamCtx = pstCtx;
  return DM_OK;
}

static int test__stream_on_chunk(dm_io void *pvStreamCtx, dm_in const uint8 *pu8Data,
                                 dm_in uint32 u32Len)
{
  test__stream_ctx_st *pstCtx = (test__stream_ctx_st *)pvStreamCtx;
  uint32 u32I = 0u;

  if (NULL == pstCtx)
  {
    return DM_INVALID;
  }
  pstCtx->u64Bytes += (uint64)u32Len;
  pstCtx->u32Chunks++;
  for (u32I = 0u; u32I < u32Len; u32I++)
  {
    pstCtx->u32XorSum ^= (uint32)pu8Data[u32I];
  }
  return DM_OK;
}

static void test__stream_on_end(dm_io void *pvStreamCtx, dm_in int iRc)
{
  test__stream_ctx_st *pstCtx = (test__stream_ctx_st *)pvStreamCtx;
  char acResp[128];

  if (NULL == pstCtx)
  {
    return;
  }
  if (DM_OK == iRc)
  {
    int iN = snprintf(acResp, sizeof(acResp), "ok:%llu:%s", (unsigned long long)pstCtx->u64Bytes,
                      pstCtx->acToken);
    (void)dm_http_reply(pstCtx->u64ConnID, 200, "text/plain", acResp, (uint32)iN);
  }
  return;
}

static void test__tc_v350_stream_headers_and_bound_port(void)
{
  dm_http_opt_st stHttpOpt;
  dm_http_stream_opt_st stStreamOpt;
  test__stream_ctx_st stCtx;
  test__cli_buf_st stCli;
  uint16 u16Port = 0u;
  uint8 *pu8Req = NULL;
  size_t uBodyLen = 128u * 1024u;
  size_t uHdrLen = 0u;
  char acHdr[256];
  const char *pcTagHttp = NULL;
  const char *pcTagWs = NULL;

  TEST_CASE("v3.5.0: bound_port(0), 2-param dm_http_stream_route, custom X- header lookup");
  TEST_CHECK(DM_OK == dm_link_init());
  TEST_CHECK(DM_OK == dm_ext_http_register());

  pcTagHttp = dm_mem_tag_get_name(DM_MEM_TAG_EXT_2);
  pcTagWs = dm_mem_tag_get_name(DM_MEM_TAG_EXT_3);
  TEST_CHECK((NULL != pcTagHttp) && (0 == strcmp(pcTagHttp, "ext.http")));
  TEST_CHECK((NULL != pcTagWs) && (0 == strcmp(pcTagWs, "ext.ws")));

  /* 设置普通路由上限仅 4KB，验证流式路由 128KB > 4KB 正常通过，且 > 256KB 返回 413 */
  memset(&stHttpOpt, 0, sizeof(stHttpOpt));
  stHttpOpt.u32MaxBodyBytes = 4096u;
  TEST_CHECK(DM_OK == dm_http_config_set(&stHttpOpt));

  /* 参数校验 */
  TEST_CHECK(DM_INVALID == dm_http_stream_route("/upload", NULL));
  memset(&stStreamOpt, 0, sizeof(stStreamOpt));
  stStreamOpt.u64MaxBodyBytes = 256u * 1024u;
  stStreamOpt.pfOnHead = test__stream_on_head;
  stStreamOpt.pfOnChunk = NULL;
  stStreamOpt.pfOnEnd = test__stream_on_end;
  stStreamOpt.pvUser = &stCtx;
  TEST_CHECK(DM_INVALID == dm_http_stream_route("/upload", &stStreamOpt));

  stStreamOpt.pfOnChunk = test__stream_on_chunk;
  TEST_CHECK(DM_OK == dm_http_stream_route("/upload", &stStreamOpt));
  TEST_CHECK(DM_EXISTS == dm_http_stream_route("/upload", &stStreamOpt));

  /* 端口 0 自动分配 + dm_http_last_bound_port() 回读 */
  TEST_CHECK(DM_OK == dm_link_listen(DM_LINK_PROTO_HTTP, "127.0.0.1", 0u));
  u16Port = dm_http_last_bound_port();
  TEST_CHECK(u16Port > 0u);

  /* 1) 128KB 流式上传 + 大小写混合自定义头 X-Custom-Token */
  uHdrLen = (size_t)snprintf(
      acHdr, sizeof(acHdr),
      "POST /upload/big HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Custom-Token: v350-tok\r\n"
      "Content-Length: %zu\r\nConnection: close\r\n\r\n",
      uBodyLen);
  pu8Req = (uint8 *)dm_malloc(uHdrLen + uBodyLen);
  TEST_CHECK(NULL != pu8Req);
  if (NULL != pu8Req)
  {
    memcpy(pu8Req, acHdr, uHdrLen);
    memset(pu8Req + uHdrLen, 'A', uBodyLen);
    memset(&stCli, 0, sizeof(stCli));
    test__cli_run_once(u16Port, pu8Req, (uint32)(uHdrLen + uBodyLen), 1, 0u, &stCli);
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "200 OK")));
    TEST_CHECK((NULL != stCli.pu8Rx) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "ok:131072:v350-tok")));
    TEST_CHECK(stCtx.u32Chunks >= 1u);
    test__cli_free(&stCli);
    dm_free(pu8Req);
    pu8Req = NULL;
  }

  /* 2) 超过流式上限 (256KB) 的 Content-Length 立即返 413 */
  {
    const char *pcTooBig = "POST /upload/huge HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                           "Content-Length: 300000\r\nConnection: close\r\n\r\n";
    memset(&stCli, 0, sizeof(stCli));
    test__cli_run_once(u16Port, (const uint8 *)pcTooBig, (uint32)strlen(pcTooBig), 1, 0u, &stCli);
    TEST_CHECK((NULL != stCli.pu8Rx) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "413 Payload Too Large")));
    test__cli_free(&stCli);
  }

  (void)dm_http_config_set(NULL);
  dm_link_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK(0u == test__mod_live_bytes());
  return;
}

/* ---- DM-016: Host 透出、dm_http_reply_ex 自定义头与安全拦截、5 状态码短语、dm_ext_http_reset ----
 */
static char g_acV352HostSeen[128];
static char g_acV352Hdr15Seen[64];
static uint32 g_u32V352HdrCount = 0u;
static int g_iV352NegAllPass = 0;

static void test__v352_check_reply_ex_negatives(dm_in dm_conn_id_t u64ConnID)
{
  static const dm_http_hdr_kv_st s_astBadNameCr[] = {{"X-Bad\r\nInj", "1"}};
  static const dm_http_hdr_kv_st s_astBadNameLf[] = {{"X-Bad\nName", "1"}};
  static const dm_http_hdr_kv_st s_astBadNameCol[] = {{"X-Bad:Name", "1"}};
  static const dm_http_hdr_kv_st s_astBadNameSp[] = {{"X-Bad Name", "1"}};
  static const dm_http_hdr_kv_st s_astBadValCrlf[] = {{"X-Test", "ok\r\nSet-Cookie: evil=1"}};
  static const dm_http_hdr_kv_st s_astBadValCtrl[] = {{"X-Test", "bad\x01val"}};
  static const dm_http_hdr_kv_st s_astBadValDel[] = {{"X-Test", "bad\x7fval"}};
  static const dm_http_hdr_kv_st s_astDupCl[] = {{"Content-Length", "99"}};
  static const dm_http_hdr_kv_st s_astDupClLo[] = {{"content-length", "0"}};
  static const dm_http_hdr_kv_st s_astDupTe[] = {{"Transfer-Encoding", "chunked"}};
  static const dm_http_hdr_kv_st s_astDupConn[] = {{"CONNECTION", "keep-alive"}};
  static const dm_http_hdr_kv_st s_astDupCt[] = {{"Content-Type", "text/html"}};
  static const dm_http_hdr_kv_st s_astDupCtLo[] = {{"content-type", "application/json"}};
  static const dm_http_hdr_kv_st s_astEmptyName[] = {{"", "v"}};
  static const dm_http_hdr_kv_st s_astNullVal[] = {{"X-Null", NULL}};
  dm_http_resp_st stResp;
  char *pcHuge = NULL;
  int iOk = 1;

  memset(&stResp, 0, sizeof(stResp));
  stResp.iStatus = 200;
  stResp.pcContentType = "text/plain";
  stResp.pvBody = "x";
  stResp.u32BodyLen = 1u;

  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, NULL));

  stResp.pastExtraHdrs = NULL;
  stResp.u32ExtraHdrCount = 1u;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));

  stResp.u32ExtraHdrCount = 1u;
  stResp.pastExtraHdrs = s_astBadNameCr;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astBadNameLf;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astBadNameCol;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astBadNameSp;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astEmptyName;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astNullVal;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astBadValCrlf;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astBadValCtrl;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astBadValDel;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astDupCl;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astDupClLo;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astDupTe;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astDupConn;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astDupCt;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pastExtraHdrs = s_astDupCtLo;
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));

  stResp.pastExtraHdrs = NULL;
  stResp.u32ExtraHdrCount = 0u;
  stResp.pcContentType = "text/plain\r\nX-Injected: 1";
  iOk = iOk && (DM_INVALID == dm_http_reply_ex(u64ConnID, &stResp));
  stResp.pcContentType = "text/plain";

  pcHuge = (char *)dm_malloc(DM_HTTP_MAX_HEADER_BYTES + 64u);
  if (NULL != pcHuge)
  {
    dm_http_hdr_kv_st stHugeHdr;
    memset(pcHuge, 'Z', DM_HTTP_MAX_HEADER_BYTES + 32u);
    pcHuge[DM_HTTP_MAX_HEADER_BYTES + 32u] = '\0';
    stHugeHdr.pcName = "X-Huge";
    stHugeHdr.pcValue = pcHuge;
    stResp.pastExtraHdrs = &stHugeHdr;
    stResp.u32ExtraHdrCount = 1u;
    iOk = iOk && (DM_OVERFLOW == dm_http_reply_ex(u64ConnID, &stResp));
    dm_free(pcHuge);
  }
  else
  {
    iOk = 0;
  }

  g_iV352NegAllPass = iOk;
  return;
}

static void test__v352_http_cb(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  const char *pcHost = dm_http_req_header_get(pstReq, "Host");
  const char *pcHostLo = dm_http_req_header_get(pstReq, "host");
  const char *pcH15 = dm_http_req_header_get(pstReq, "X-H-15");
  dm_http_resp_st stResp;

  (void)pvUser;
  memset(&stResp, 0, sizeof(stResp));
  g_u32V352HdrCount = pstReq->u32HeaderCount;
  if (NULL != pcH15)
  {
    (void)snprintf(g_acV352Hdr15Seen, sizeof(g_acV352Hdr15Seen), "%s", pcH15);
  }
  else
  {
    g_acV352Hdr15Seen[0] = '\0';
  }
  if ((NULL != pcHost) && (pcHost == pcHostLo))
  {
    (void)snprintf(g_acV352HostSeen, sizeof(g_acV352HostSeen), "%s", pcHost);
  }
  else
  {
    g_acV352HostSeen[0] = '\0';
  }

  if (0 == strcmp(pstReq->pcPath, "/v352/ex"))
  {
    static const dm_http_hdr_kv_st s_astExtra[] = {
        {"Access-Control-Allow-Origin", "*"},
        {"Cache-Control", "no-store, max-age=0"},
        {"X-Content-Type-Options", "nosniff"},
        {"Content-Security-Policy",
         "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
         "img-src 'self' data: blob:; font-src 'self' data:; connect-src 'self' ws: wss:; "
         "frame-ancestors 'none'; base-uri 'self'; form-action 'self'; "
         "object-src 'none'; upgrade-insecure-requests; "
         "worker-src 'self' blob:; media-src 'self' blob:; manifest-src 'self'; "
         "child-src 'self' blob:; frame-src 'none'; sandbox allow-scripts allow-same-origin"},
    };
    test__v352_check_reply_ex_negatives(pstReq->u64ConnID);
    stResp.iStatus = 200;
    stResp.pcContentType = "application/json";
    stResp.pastExtraHdrs = s_astExtra;
    stResp.u32ExtraHdrCount = (uint32)ARRAY_SIZE(s_astExtra);
    stResp.pvBody = "{\"ok\":true}";
    stResp.u32BodyLen = 11u;
    (void)dm_http_reply_ex(pstReq->u64ConnID, &stResp);
    return;
  }

  if (0 == strncmp(pstReq->pcPath, "/v352/status/", 13u))
  {
    int iCode = (int)strtol(pstReq->pcPath + 13u, NULL, 10);
    stResp.iStatus = iCode;
    stResp.pcContentType = "text/plain";
    stResp.pvBody = "st";
    stResp.u32BodyLen = 2u;
    (void)dm_http_reply_ex(pstReq->u64ConnID, &stResp);
    return;
  }

  (void)dm_http_reply(pstReq->u64ConnID, 200, "text/plain", g_acV352HostSeen,
                      (uint32)strlen(g_acV352HostSeen));
  return;
}

static void test__tc_dm_016_v352_http_ex(void)
{
  static const struct
  {
    int iCode;
    const char *pcLine;
  } s_astStatuses[] = {
      {409, "HTTP/1.1 409 Conflict\r\n"},        {422, "HTTP/1.1 422 Unprocessable Entity\r\n"},
      {502, "HTTP/1.1 502 Bad Gateway\r\n"},     {503, "HTTP/1.1 503 Service Unavailable\r\n"},
      {504, "HTTP/1.1 504 Gateway Timeout\r\n"},
  };
  test__cli_buf_st stCli;
  uint16 u16Port = 0u;
  size_t uI = 0u;

  TEST_CASE("DM-016: Host header, dm_http_reply_ex + security guards, 5 statuses, reset");
  TEST_CHECK(DM_OK == dm_link_init());
  TEST_CHECK(DM_OK == dm_ext_http_register());

  /* 1) 空闲态 dm_ext_http_reset 清空路由表并允许同前缀重新注册 */
  TEST_CHECK(DM_OK == dm_http_route("/v352", test__v352_http_cb, NULL));
  TEST_CHECK(DM_EXISTS == dm_http_route("/v352", test__v352_http_cb, NULL));
  TEST_CHECK(DM_OK == dm_ext_http_reset());
  TEST_CHECK(0u == dm_http_last_bound_port());
  TEST_CHECK(DM_OK == dm_http_route("/v352", test__v352_http_cb, NULL));

  /* 2) 动态端口 0 监听；活跃监听期间 dm_ext_http_reset 必须返回 DM_BUSY */
  TEST_CHECK(DM_OK == dm_link_listen(DM_LINK_PROTO_HTTP, "127.0.0.1", 0u));
  u16Port = dm_http_last_bound_port();
  TEST_CHECK(u16Port > 0u);
  TEST_CHECK(DM_BUSY == dm_ext_http_reset());
  TEST_CHECK(u16Port == dm_http_last_bound_port());

  /* 3) Host 头透出 + >512B 多自定义响应头 + 安全负测拦截 */
  g_acV352HostSeen[0] = '\0';
  g_u32V352HdrCount = 0u;
  g_iV352NegAllPass = 0;
  {
    char acReq[256];
    int iN = snprintf(acReq, sizeof(acReq),
                      "GET /v352/ex HTTP/1.1\r\n"
                      "Host: 127.0.0.1:%u\r\n"
                      "X-Extra-A: alpha\r\n"
                      "Connection: close\r\n\r\n",
                      (unsigned)u16Port);
    char acExpectHost[64];
    (void)snprintf(acExpectHost, sizeof(acExpectHost), "127.0.0.1:%u", (unsigned)u16Port);
    test__cli_run_once(u16Port, (const uint8 *)acReq, (uint32)iN, 1, 0u, &stCli);
    TEST_CHECK(0 == strcmp(g_acV352HostSeen, acExpectHost));
    TEST_CHECK(2u == g_u32V352HdrCount);
    TEST_CHECK(1 == g_iV352NegAllPass);
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "200 OK")));
    TEST_CHECK((NULL != stCli.pu8Rx) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "Access-Control-Allow-Origin: *\r\n")));
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx,
                                                        "Cache-Control: no-store, max-age=0\r\n")));
    TEST_CHECK((NULL != stCli.pu8Rx) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "X-Content-Type-Options: nosniff\r\n")));
    TEST_CHECK(
        (NULL != stCli.pu8Rx) &&
        (NULL != strstr((const char *)stCli.pu8Rx, "sandbox allow-scripts allow-same-origin\r\n")));
    TEST_CHECK((NULL != stCli.pu8Rx) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "\r\n\r\n{\"ok\":true}")));
    test__cli_free(&stCli);
  }

  /* 4) 16 个 X- 头 + Host 共 17 槽不截断第 16 个自定义头且 Host 可命中 */
  g_acV352HostSeen[0] = '\0';
  g_acV352Hdr15Seen[0] = '\0';
  g_u32V352HdrCount = 0u;
  {
    char acMany[1024];
    size_t uOff = 0u;
    int iN =
        snprintf(acMany, sizeof(acMany), "GET /v352/host HTTP/1.1\r\nHost: localhost:9090\r\n");
    uOff = (iN > 0) ? (size_t)iN : 0u;
    for (uI = 0u; uI < DM_HTTP_CUSTOM_HDR_MAX; uI++)
    {
      int iAdd = snprintf(acMany + uOff, sizeof(acMany) - uOff, "X-H-%u: v%u\r\n", (unsigned)uI,
                          (unsigned)uI);
      if ((iAdd > 0) && ((size_t)iAdd < (sizeof(acMany) - uOff)))
      {
        uOff += (size_t)iAdd;
      }
    }
    iN = snprintf(acMany + uOff, sizeof(acMany) - uOff, "Connection: close\r\n\r\n");
    if ((iN > 0) && ((size_t)iN < (sizeof(acMany) - uOff)))
    {
      uOff += (size_t)iN;
    }
    test__cli_run_once(u16Port, (const uint8 *)acMany, (uint32)uOff, 1, 0u, &stCli);
    TEST_CHECK(0 == strcmp(g_acV352HostSeen, "localhost:9090"));
    TEST_CHECK(0 == strcmp(g_acV352Hdr15Seen, "v15"));
    TEST_CHECK((DM_HTTP_CUSTOM_HDR_MAX + 1u) == g_u32V352HdrCount);
    TEST_CHECK((NULL != stCli.pu8Rx) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "\r\n\r\nlocalhost:9090")));
    test__cli_free(&stCli);
  }

  /* 5) 409 / 422 / 502 / 503 / 504 标准状态码短语验证 */
  for (uI = 0u; uI < ARRAY_SIZE(s_astStatuses); uI++)
  {
    char acReq[160];
    int iN = snprintf(acReq, sizeof(acReq),
                      "GET /v352/status/%d HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                      "Connection: close\r\n\r\n",
                      s_astStatuses[uI].iCode);
    test__cli_run_once(u16Port, (const uint8 *)acReq, (uint32)iN, 1, 0u, &stCli);
    TEST_CHECK((NULL != stCli.pu8Rx) &&
               (NULL != strstr((const char *)stCli.pu8Rx, s_astStatuses[uI].pcLine)));
    test__cli_free(&stCli);
  }

  /* 6) 关闭监听后 dm_ext_http_reset 返 DM_OK，端口归零且路由可重新注册 */
  dm_link_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK(DM_OK == dm_ext_http_reset());
  TEST_CHECK(0u == dm_http_last_bound_port());
  TEST_CHECK(DM_OK == dm_http_route("/v352", test__v352_http_cb, NULL));
  TEST_CHECK(DM_OK == dm_ext_http_reset());
  TEST_CHECK(0u == test__mod_live_bytes());
  return;
}

/* ---- DM-018: 异步 dm_queue_work 防 Slowloris/SHUT_WR、重复 Host 400、bForceClose、Win32 413 ----
 */
typedef struct test__v353_async_job
{
  dm_work_st stWork;
  dm_conn_id_t u64ConnID;
  uint32 u32DelayMs;
} test__v353_async_job_st;

static uint32 g_u32V353EchoHits = 0u;
static uint32 g_u32V353AsyncHits = 0u;

static void test__v353_work_cb(dm_in dm_work_st *pstReq)
{
  test__v353_async_job_st *pstJob = (test__v353_async_job_st *)pstReq->data;

  if (NULL != pstJob)
  {
    dm_sleep(pstJob->u32DelayMs);
  }
}

static void test__v353_after_work_cb(dm_in dm_work_st *pstReq, dm_in int iStatus)
{
  test__v353_async_job_st *pstJob = (test__v353_async_job_st *)pstReq->data;
  dm_http_resp_st stResp;

  (void)iStatus;
  if (NULL == pstJob)
  {
    return;
  }
  memset(&stResp, 0, sizeof(stResp));
  stResp.iStatus = 200;
  stResp.pcContentType = "text/plain";
  stResp.pvBody = "async-ok";
  stResp.u32BodyLen = 8u;
  stResp.bForceClose = DM_FALSE;
  (void)dm_http_reply_ex(pstJob->u64ConnID, &stResp);
  dm_free(pstJob);
}

static void test__v353_http_cb(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  (void)pvUser;
  if (0 == strcmp(pstReq->pcPath, "/v353/async"))
  {
    test__v353_async_job_st *pstJob =
        (test__v353_async_job_st *)dm_malloc(sizeof(test__v353_async_job_st));
    if (NULL == pstJob)
    {
      (void)dm_http_reply(pstReq->u64ConnID, 500, "text/plain", "oom", 3u);
      return;
    }
    memset(pstJob, 0, sizeof(*pstJob));
    pstJob->u64ConnID = pstReq->u64ConnID;
    pstJob->u32DelayMs = 450u;
    pstJob->stWork.data = pstJob;
    g_u32V353AsyncHits++;
    if (DM_SUCCESS != dm_queue_work(dm_default_loop(), &pstJob->stWork, test__v353_work_cb,
                                    test__v353_after_work_cb))
    {
      dm_free(pstJob);
      (void)dm_http_reply(pstReq->u64ConnID, 500, "text/plain", "queue-fail", 10u);
    }
    return;
  }
  if (0 == strcmp(pstReq->pcPath, "/v353/force-close"))
  {
    dm_http_resp_st stResp;
    memset(&stResp, 0, sizeof(stResp));
    stResp.iStatus = 200;
    stResp.pcContentType = "text/plain";
    stResp.pvBody = "bye-now";
    stResp.u32BodyLen = 7u;
    stResp.bForceClose = DM_TRUE;
    (void)dm_http_reply_ex(pstReq->u64ConnID, &stResp);
    return;
  }
  g_u32V353EchoHits++;
  (void)dm_http_reply(pstReq->u64ConnID, 200, "text/plain", "echo-ok", 7u);
}

static void test__tc_dm_018_v353_http_fixes(void)
{
  dm_http_opt_st stOpt;
  test__cli_buf_st stCli;
  struct sockaddr_in stAddr;
  uint16 u16Port = 0u;

  TEST_CASE("DM-018: async queue_work >timeout & SHUT_WR, dup Host 400, bForceClose, 413 body");
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u32HeaderTimeoutMs = 250u;
  stOpt.u32MaxBodyBytes = 4096u;
  stOpt.bLocalhostOnly = DM_TRUE;
  TEST_CHECK(DM_OK == dm_http_config_set(&stOpt));
  TEST_CHECK(DM_OK == dm_link_init());
  TEST_CHECK(DM_OK == dm_ext_http_register());
  TEST_CHECK(DM_OK == dm_http_route("/v353", test__v353_http_cb, NULL));
  TEST_CHECK(DM_OK == dm_link_listen(DM_LINK_PROTO_HTTP, "127.0.0.1", 0u));
  u16Port = dm_http_last_bound_port();
  TEST_CHECK(u16Port > 0u);

  /* 1) 异步 dm_queue_work 延迟 450ms > 250ms 慢头阈值不被杀，且同连接可续发第 2 请求 */
  g_u32V353AsyncHits = 0u;
  g_u32V353EchoHits = 0u;
  {
    static const char s_acReq1[] = "GET /v353/async HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    static const char s_acReq2[] =
        "GET /v353/echo HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    memset(&stCli, 0, sizeof(stCli));
    stCli.pu8Send = (uint8 *)s_acReq1;
    stCli.u32SendLen = (uint32)(sizeof(s_acReq1) - 1u);
    stCli.iWaitEof = 1;
    (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
    (void)dm_tcp_init(dm_default_loop(), &stCli.stTcp);
    stCli.stConn.data = &stCli;
    (void)dm_tcp_connect(&stCli.stConn, &stCli.stTcp, (const struct sockaddr *)&stAddr,
                         test__cli_on_connect);
    while ((0 == stCli.iDone) &&
           ((NULL == stCli.pu8Rx) || (NULL == strstr((const char *)stCli.pu8Rx, "async-ok"))))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    TEST_CHECK((0 == stCli.iDone) && (NULL != stCli.pu8Rx) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "Connection: keep-alive\r\n")) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "async-ok")));
    test__cli_send_raw(&stCli, (const uint8 *)s_acReq2, (uint32)(sizeof(s_acReq2) - 1u));
    while (0 == stCli.iDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    TEST_CHECK((1u == g_u32V353AsyncHits) && (1u == g_u32V353EchoHits));
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "echo-ok")));
    test__cli_free(&stCli);
  }

  /* 2) 同包管线化：异步请求 + 后续请求，异步回复后自动续解析第 2 请求 */
  g_u32V353AsyncHits = 0u;
  g_u32V353EchoHits = 0u;
  {
    const char *pcPipe = "GET /v353/async HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                         "GET /v353/echo HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    test__cli_run_once(u16Port, (const uint8 *)pcPipe, (uint32)strlen(pcPipe), 1, 0u, &stCli);
    TEST_CHECK((1u == g_u32V353AsyncHits) && (1u == g_u32V353EchoHits));
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "async-ok")) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "echo-ok")));
    test__cli_free(&stCli);
  }

  /* 3) 异步回包期间客户端立刻 SHUT_WR (UV_EOF) 半关闭，仍能完整收到延迟响应与 EOF */
  {
    static const char s_acHalf[] = "GET /v353/async HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    memset(&stCli, 0, sizeof(stCli));
    stCli.pu8Send = (uint8 *)s_acHalf;
    stCli.u32SendLen = (uint32)(sizeof(s_acHalf) - 1u);
    stCli.iWaitEof = 1;
    stCli.iShutWrAfterSend = 1;
    (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
    (void)dm_tcp_init(dm_default_loop(), &stCli.stTcp);
    stCli.stConn.data = &stCli;
    (void)dm_tcp_connect(&stCli.stConn, &stCli.stTcp, (const struct sockaddr *)&stAddr,
                         test__cli_on_connect);
    while (0 == stCli.iDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    TEST_CHECK(DM_EOF == stCli.iErr);
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "200 OK")) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "Connection: close\r\n")) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "\r\n\r\nasync-ok")));
    test__cli_free(&stCli);
  }

  /* 4) 重复 Host 头（含大小写混合）立即拒收 400 Bad Request，不命中路由 */
  g_u32V353EchoHits = 0u;
  {
    const char *pcDup1 = "GET /v353/echo HTTP/1.1\r\nHost: evil.com\r\nHost: 127.0.0.1\r\n\r\n";
    const char *pcDup2 = "GET /v353/echo HTTP/1.1\r\nHost: 127.0.0.1\r\nhost: 127.0.0.1\r\n\r\n";
    test__cli_run_once(u16Port, (const uint8 *)pcDup1, (uint32)strlen(pcDup1), 1, 0u, &stCli);
    TEST_CHECK((NULL != stCli.pu8Rx) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "400 Bad Request")));
    test__cli_free(&stCli);

    test__cli_run_once(u16Port, (const uint8 *)pcDup2, (uint32)strlen(pcDup2), 1, 0u, &stCli);
    TEST_CHECK((NULL != stCli.pu8Rx) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "400 Bad Request")));
    test__cli_free(&stCli);
    TEST_CHECK(0u == g_u32V353EchoHits);
  }

  /* 5) bForceClose=DM_TRUE 即使请求带 keep-alive 也回 Connection: close 并主动关连读到 EOF */
  {
    const char *pcFc = "GET /v353/force-close HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                       "Connection: keep-alive\r\n\r\n";
    uint64 u64Elapsed = 0u;
    test__cli_run_once(u16Port, (const uint8 *)pcFc, (uint32)strlen(pcFc), 1, 0u, &stCli);
    u64Elapsed = stCli.u64CloseMs - stCli.u64OpenMs;
    TEST_CHECK(DM_EOF == stCli.iErr);
    TEST_CHECK(u64Elapsed < 200u);
    TEST_CHECK((NULL != stCli.pu8Rx) && (NULL != strstr((const char *)stCli.pu8Rx, "200 OK")) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "Connection: close\r\n")) &&
               (NULL != strstr((const char *)stCli.pu8Rx, "\r\n\r\nbye-now")));
    test__cli_free(&stCli);
  }

  /* 6) 真实大包体 413 拒收（发送 128KB 负载 > 4KB 上限），经 dm_shutdown 半关闭仍拿到完整 413 */
  {
    char acHdr[256];
    size_t uBodyLen = 128u * 1024u;
    int iHdrLen = snprintf(acHdr, sizeof(acHdr),
                           "POST /v353/echo HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                           "Content-Length: %zu\r\n\r\n",
                           uBodyLen);
    uint8 *pu8Req = (uint8 *)dm_malloc((size_t)iHdrLen + uBodyLen);
    TEST_CHECK(NULL != pu8Req);
    if (NULL != pu8Req)
    {
      memcpy(pu8Req, acHdr, (size_t)iHdrLen);
      memset(pu8Req + iHdrLen, 'B', uBodyLen);
      test__cli_run_once(u16Port, pu8Req, (uint32)((size_t)iHdrLen + uBodyLen), 1, 0u, &stCli);
      TEST_CHECK((NULL != stCli.pu8Rx) &&
                 (NULL != strstr((const char *)stCli.pu8Rx, "HTTP/1.1 413 Payload Too Large")) &&
                 (NULL != strstr((const char *)stCli.pu8Rx, "\r\n\r\nPayload Too Large")));
      test__cli_free(&stCli);
      dm_free(pu8Req);
    }
  }

  TEST_CHECK(DM_OK == dm_http_config_set(NULL));
  dm_link_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK(DM_OK == dm_ext_http_reset());
  TEST_CHECK(0u == test__mod_live_bytes());
}

/* ---- DM-022: RFC 7230 §6.6 5 MiB 超限 POST 413 优雅排空防 RST + 卡死客户端 1s 排空上限 ---- */
#define TEST_DM022_CAP_BYTES (4u * 1024u * 1024u)
#define TEST_DM022_BODY_BYTES (5u * 1024u * 1024u)
#define TEST_DM022_CHUNK_BYTES (128u * 1024u)
#define TEST_DM022_CHUNKS (TEST_DM022_BODY_BYTES / TEST_DM022_CHUNK_BYTES)
#define TEST_DM022_RUNS 10u

typedef struct test__dm022_pump
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  const uint8 *pu8Chunk;
  uint32 u32ChunkLen;
  uint32 u32ChunksLeft;
  uint8 *pu8Rx;
  uint32 u32RxLen;
  uint32 u32RxCap;
  int iReadStarted;
  int iKeepOpenAfterEof;
  int iEofSeen;
  int iDone;
  int iErr;
  uint64 u64OpenMs;
  uint64 u64EofMs;
  char acHdr[256];
  uint32 u32HdrLen;
} test__dm022_pump_st;

typedef struct test__dm022_srv_obs
{
  dm_conn_id_t u64TargetConnID;
  int iServerClosed;
  int iCloseErr;
  uint64 u64ServerCloseMs;
} test__dm022_srv_obs_st;

static uint32 g_u32Dm022Hits = 0u;

static void test__dm022_http_cb(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  (void)pvUser;
  g_u32Dm022Hits++;
  (void)dm_http_reply(pstReq->u64ConnID, 200, "text/plain", "ok", 2u);
}

static void test__dm022_conn_cb(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                                dm_in int iErr, dm_io void *pvUser)
{
  test__dm022_srv_obs_st *pstObs = (test__dm022_srv_obs_st *)pvUser;

  if (NULL == pstObs)
  {
    return;
  }
  if ((DM_LINK_EV_OPEN == eEv) && (DM_CONN_ID_INVALID == pstObs->u64TargetConnID))
  {
    pstObs->u64TargetConnID = u64ConnID;
  }
  else if ((DM_LINK_EV_CLOSE == eEv) && (u64ConnID == pstObs->u64TargetConnID))
  {
    pstObs->iServerClosed = 1;
    pstObs->iCloseErr = iErr;
    pstObs->u64ServerCloseMs = dm_now(dm_default_loop());
  }
}

static void test__dm022_on_close(dm_in dm_handle_st *pstHandle)
{
  test__dm022_pump_st *pstP = (test__dm022_pump_st *)pstHandle;
  pstP->iDone = 1;
}

static void test__dm022_close(dm_io test__dm022_pump_st *pstP)
{
  if (!dm_is_closing((dm_handle_st *)&pstP->stTcp))
  {
    dm_close((dm_handle_st *)&pstP->stTcp, test__dm022_on_close);
  }
}

static void test__dm022_on_read(dm_in dm_stream_st *pstStream, dm_in ssize_t iNRead,
                                dm_in const dm_buf_st *pstBuf)
{
  test__dm022_pump_st *pstP = (test__dm022_pump_st *)pstStream;

  if (iNRead > 0)
  {
    uint32 u32Add = (uint32)iNRead;
    if ((pstP->u32RxLen + u32Add + 1u) > pstP->u32RxCap)
    {
      uint32 u32NewCap = (pstP->u32RxCap > 0u) ? (pstP->u32RxCap * 2u) : 1024u;
      while (u32NewCap < (pstP->u32RxLen + u32Add + 1u))
      {
        u32NewCap *= 2u;
      }
      pstP->pu8Rx = (uint8 *)dm_realloc(pstP->pu8Rx, (size_t)u32NewCap);
      pstP->u32RxCap = u32NewCap;
    }
    memcpy(pstP->pu8Rx + pstP->u32RxLen, pstBuf->base, (size_t)u32Add);
    pstP->u32RxLen += u32Add;
    pstP->pu8Rx[pstP->u32RxLen] = '\0';
  }
  else if (iNRead < 0)
  {
    pstP->iErr = (int)iNRead;
    pstP->iEofSeen = 1;
    pstP->u64EofMs = dm_now(dm_default_loop());
    if (0 != pstP->iKeepOpenAfterEof)
    {
      (void)dm_read_stop((dm_stream_st *)&pstP->stTcp);
    }
    else
    {
      test__dm022_close(pstP);
    }
  }
  if (NULL != pstBuf->base)
  {
    dm_free(pstBuf->base);
  }
}

static void test__dm022_start_read(dm_io test__dm022_pump_st *pstP)
{
  if ((0 == pstP->iReadStarted) && (!dm_is_closing((dm_handle_st *)&pstP->stTcp)))
  {
    int iRc = dm_read_start((dm_stream_st *)&pstP->stTcp, test__cli_on_alloc, test__dm022_on_read);
    pstP->iReadStarted = 1;
    if (DM_SUCCESS != iRc)
    {
      pstP->iErr = iRc;
      test__dm022_close(pstP);
    }
  }
}

static void test__dm022_on_write(dm_in dm_write_st *pstReq, dm_in int iStatus)
{
  test__dm022_pump_st *pstP = (test__dm022_pump_st *)pstReq->data;

  if (NULL == pstP)
  {
    return;
  }
  if ((DM_SUCCESS == iStatus) && (pstP->u32ChunksLeft > 0u) &&
      (!dm_is_closing((dm_handle_st *)&pstP->stTcp)))
  {
    dm_buf_st stBuf = dm_buf_init((char *)pstP->pu8Chunk, pstP->u32ChunkLen);
    pstP->u32ChunksLeft--;
    memset(&pstP->stWrite, 0, sizeof(pstP->stWrite));
    pstP->stWrite.data = pstP;
    if (DM_SUCCESS ==
        dm_write(&pstP->stWrite, (dm_stream_st *)&pstP->stTcp, &stBuf, 1u, test__dm022_on_write))
    {
      return;
    }
  }
  test__dm022_start_read(pstP);
}

static void test__dm022_on_connect(dm_in dm_connect_st *pstReq, dm_in int iStatus)
{
  test__dm022_pump_st *pstP = (test__dm022_pump_st *)pstReq->data;
  dm_buf_st astBufs[2];
  uint32 u32NBufs = 1u;

  if (DM_SUCCESS != iStatus)
  {
    pstP->iErr = iStatus;
    test__dm022_close(pstP);
    return;
  }
  pstP->u64OpenMs = dm_now(dm_default_loop());
  astBufs[0] = dm_buf_init(pstP->acHdr, pstP->u32HdrLen);
  if (pstP->u32ChunksLeft > 0u)
  {
    astBufs[1] = dm_buf_init((char *)pstP->pu8Chunk, pstP->u32ChunkLen);
    u32NBufs = 2u;
    pstP->u32ChunksLeft--;
  }
  memset(&pstP->stWrite, 0, sizeof(pstP->stWrite));
  pstP->stWrite.data = pstP;
  if (DM_SUCCESS != dm_write(&pstP->stWrite, (dm_stream_st *)&pstP->stTcp, astBufs, u32NBufs,
                             test__dm022_on_write))
  {
    test__dm022_start_read(pstP);
  }
}

static void test__dm022_guard_cb(dm_in dm_timer_st *pstTimer)
{
  int *piFired = (int *)pstTimer->data;
  if (NULL != piFired)
  {
    *piFired = 1;
  }
}

static void test__dm022_guard_close_cb(dm_in dm_handle_st *pstHandle)
{
  int *piClosed = (int *)pstHandle->data;
  if (NULL != piClosed)
  {
    *piClosed = 1;
  }
}

static void test__tc_dm_022_linger_drain_413(void)
{
  dm_http_opt_st stOpt;
  uint8 *pu8Chunk = NULL;
  uint16 u16Port = 0u;
  uint32 u32Run = 0u;
  struct sockaddr_in stAddr;

  TEST_CASE("DM-022: 5MiB oversized POST->413 x10 (0 RST) & stuck-client 1s linger cap");
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u32MaxBodyBytes = TEST_DM022_CAP_BYTES;
  TEST_CHECK(DM_OK == dm_http_config_set(&stOpt));
  TEST_CHECK(DM_OK == dm_link_init());
  TEST_CHECK(DM_OK == dm_ext_http_register());
  TEST_CHECK(DM_OK == dm_http_route("/dm022", test__dm022_http_cb, NULL));
  TEST_CHECK(DM_OK == dm_link_listen(DM_LINK_PROTO_HTTP, "127.0.0.1", 0u));
  u16Port = dm_http_last_bound_port();
  TEST_CHECK(u16Port > 0u);
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);

  pu8Chunk = (uint8 *)dm_malloc(TEST_DM022_CHUNK_BYTES);
  TEST_CHECK(NULL != pu8Chunk);
  if (NULL != pu8Chunk)
  {
    memset(pu8Chunk, 'X', TEST_DM022_CHUNK_BYTES);
    g_u32Dm022Hits = 0u;

    /* 1) 连续 10 次 5 MiB 超限 POST（> 4 MiB 上限）：写完全体后再读响应，10/10 完整收 413 零 RST */
    for (u32Run = 0u; u32Run < TEST_DM022_RUNS; u32Run++)
    {
      test__dm022_pump_st stPump;
      memset(&stPump, 0, sizeof(stPump));
      stPump.pu8Chunk = pu8Chunk;
      stPump.u32ChunkLen = TEST_DM022_CHUNK_BYTES;
      stPump.u32ChunksLeft = TEST_DM022_CHUNKS;
      stPump.u32HdrLen = (uint32)snprintf(stPump.acHdr, sizeof(stPump.acHdr),
                                          "POST /dm022/upload HTTP/1.1\r\n"
                                          "Host: 127.0.0.1\r\n"
                                          "Content-Length: %u\r\n\r\n",
                                          TEST_DM022_BODY_BYTES);
      (void)dm_tcp_init(dm_default_loop(), &stPump.stTcp);
      stPump.stConn.data = &stPump;
      (void)dm_tcp_connect(&stPump.stConn, &stPump.stTcp, (const struct sockaddr *)&stAddr,
                           test__dm022_on_connect);
      while (0 == stPump.iDone)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      TEST_CHECK(DM_EOF == stPump.iErr);
      TEST_CHECK((NULL != stPump.pu8Rx) &&
                 (NULL != strstr((const char *)stPump.pu8Rx, "HTTP/1.1 413 Payload Too Large")) &&
                 (NULL != strstr((const char *)stPump.pu8Rx, "Connection: close\r\n")) &&
                 (NULL != strstr((const char *)stPump.pu8Rx, "\r\n\r\nPayload Too Large")));
      if (NULL != stPump.pu8Rx)
      {
        dm_free(stPump.pu8Rx);
      }
    }
    TEST_CHECK(0u == g_u32Dm022Hits);

    /* 2) 卡死客户端排空上限：收齐 413 + FIN 后故意不关套接字，服务端约 1000ms 超时收口零泄漏 */
    {
      test__dm022_pump_st stPump;
      test__dm022_srv_obs_st stObs;
      dm_timer_st stGuard;
      int iGuardFired = 0;
      int iGuardClosed = 0;
      uint64 u64LingerMs = 0u;

      /* 先排干上一轮连接在服务端可能尚未回调的 close 事件 */
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      memset(&stPump, 0, sizeof(stPump));
      memset(&stObs, 0, sizeof(stObs));
      stPump.pu8Chunk = pu8Chunk;
      stPump.u32ChunkLen = TEST_DM022_CHUNK_BYTES;
      stPump.u32ChunksLeft = 1u;
      stPump.iKeepOpenAfterEof = 1;
      stPump.u32HdrLen = (uint32)snprintf(stPump.acHdr, sizeof(stPump.acHdr),
                                          "POST /dm022/stuck HTTP/1.1\r\n"
                                          "Host: 127.0.0.1\r\n"
                                          "Content-Length: %u\r\n\r\n",
                                          TEST_DM022_BODY_BYTES);
      dm_link_conn_cb_set(test__dm022_conn_cb, &stObs);
      (void)dm_timer_init(dm_default_loop(), &stGuard);
      stGuard.data = &iGuardFired;
      (void)dm_timer_start(&stGuard, test__dm022_guard_cb, 1800u, 0u);

      (void)dm_tcp_init(dm_default_loop(), &stPump.stTcp);
      stPump.stConn.data = &stPump;
      (void)dm_tcp_connect(&stPump.stConn, &stPump.stTcp, (const struct sockaddr *)&stAddr,
                           test__dm022_on_connect);
      while ((0 == stObs.iServerClosed) && (0 == iGuardFired))
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      (void)dm_timer_stop(&stGuard);
      stGuard.data = &iGuardClosed;
      dm_close((dm_handle_st *)&stGuard, test__dm022_guard_close_cb);
      test__dm022_close(&stPump);
      while ((0 == stPump.iDone) || (0 == iGuardClosed))
      {
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      }
      dm_link_conn_cb_set(NULL, NULL);

      TEST_CHECK(1 == stPump.iEofSeen);
      TEST_CHECK(DM_EOF == stPump.iErr);
      TEST_CHECK((NULL != stPump.pu8Rx) &&
                 (NULL != strstr((const char *)stPump.pu8Rx, "HTTP/1.1 413 Payload Too Large")) &&
                 (NULL != strstr((const char *)stPump.pu8Rx, "Connection: close\r\n")));
      TEST_CHECK(1 == stObs.iServerClosed);
      TEST_CHECK(DM_HTTP_BAD_REQ == stObs.iCloseErr);
      TEST_CHECK(0 == iGuardFired);
      if ((0 != stPump.iEofSeen) && (0 != stObs.iServerClosed))
      {
        u64LingerMs = stObs.u64ServerCloseMs - stPump.u64EofMs;
        TEST_CHECK((u64LingerMs >= 850u) && (u64LingerMs <= 1500u));
      }
      if (NULL != stPump.pu8Rx)
      {
        dm_free(stPump.pu8Rx);
      }
    }
    dm_free(pu8Chunk);
  }

  TEST_CHECK(DM_OK == dm_http_config_set(NULL));
  dm_link_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK(DM_OK == dm_ext_http_reset());
  TEST_CHECK(0u == test__mod_live_bytes());
}

int main(void)
{
#if !defined(_WIN32)
  (void)signal(SIGPIPE, SIG_IGN);
#endif
  dm_mem_tag_init();
  test__tc_dm_007_keepalive_and_limits();
  test__tc_dm_008_slowloris_and_dns_rebind();
  test__tc_dm_009_ws_rfc6455();
  test__tc_dm_010_sse_backpressure();
  test__tc_redteam_regressions();
  test__tc_v350_stream_headers_and_bound_port();
  test__tc_dm_016_v352_http_ex();
  test__tc_dm_018_v353_http_fixes();
  test__tc_dm_022_linger_drain_413();

  TEST_CHECK(0 == dm_loop_close(dm_default_loop()));
  dm_mem_dump();
  TEST_CHECK(0u == dm_mem_leaked_bytes());
  TEST_CHECK(0u == dm_mem_bad_free_count());
  printf("==== test_ext_http: %d passed, %d failed ====\n", g_iPass, g_iFail);
  return (0 == g_iFail) ? 0 : 1;
}
