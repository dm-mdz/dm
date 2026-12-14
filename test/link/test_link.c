/**
 ******************************************************************************
 * @file    test_link.c
 * @brief   Wave 1 通信内核全量测试（16B 复用帧头/hlen>4/flag 拒收、路由事务回滚、
 *          TCP/UDP/IPC/TLS+mTLS+错证拒收+证书热更新、DM↔DM 双向、1:N 跨协议广播与系统场景）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/frame.h>
#include <dm/link.h>
#ifdef DM_ENABLE_PROTO_IPC
#include <dm/link_ipc.h>
#endif
#ifdef DM_ENABLE_TLS
#include <dm/link_tls.h>
#endif
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sys_proto.h>
#include <dm/tlv.h>

#include "../../public/core/dm/src/link/link_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <signal.h>
#ifdef DM_ENABLE_PROTO_IPC
#include <sys/stat.h>
#endif
#endif

#ifdef DM_ENABLE_SYS_SCENE
typedef void (*dm__sys_shutdown_cb)(dm_in int iExitCode, dm_in uint32 u32DrainMs);
extern int dm__sys_scene_init(dm_in dm__sys_shutdown_cb pfOnShutdown);
#endif

/* ============================ 迷你断言 ============================ */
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

#define TEST_PORT_TCP 17421u
#define TEST_PORT_PUB 17422u
#define TEST_PORT_UDP 17423u
#define TEST_PORT_TLS 17424u
#define TEST_PORT_TLS_BAD 17425u
#define TEST_PORT_SYS 17426u

/* ============================ 公共安全停止定时器 ============================ */
#if defined(DM_ENABLE_PROTO_TCP) || defined(DM_ENABLE_PROTO_UDP) ||                                \
    defined(DM_ENABLE_PROTO_IPC) || defined(DM_ENABLE_TLS)
static dm_timer_st g_stWatchdog;
static int g_iTimedOut = 0;

static void test__watchdog_cb(dm_in dm_timer_st *pstTimer)
{
  (void)pstTimer;
  g_iTimedOut = 1;
  dm_link_fini();
  if (!dm_is_closing((dm_handle_st *)&g_stWatchdog))
  {
    dm_close((dm_handle_st *)&g_stWatchdog, NULL);
  }
  return;
}

static void test__watchdog_start(dm_in uint64 u64Ms)
{
  g_iTimedOut = 0;
  (void)dm_timer_init(dm_default_loop(), &g_stWatchdog);
  (void)dm_timer_start(&g_stWatchdog, test__watchdog_cb, u64Ms, 0u);
  return;
}

static void test__watchdog_stop(void)
{
  if (!dm_is_closing((dm_handle_st *)&g_stWatchdog))
  {
    (void)dm_timer_stop(&g_stWatchdog);
    dm_close((dm_handle_st *)&g_stWatchdog, NULL);
  }
  return;
}
#endif

/* ============================ 1. 16B 复用帧头 ============================ */
static void test_frame_header(void)
{
  uint8 au8[DM_FRAME_HEAD];
  dm_frame_head_st stIn;
  dm_frame_head_st stOut;

  TEST_CASE("frame.h: 16B multiplexed REQ/RESP/NOTIFY, hlen>4, reject bad ver/hlen/type/flag");

  /* REQ */
  memset(&stIn, 0, sizeof(stIn));
  stIn.u16Magic = (uint16)DM_FRAME_MAGIC;
  stIn.u8Ver = (uint8)DM_FRAME_VER;
  stIn.u8Hlen = (uint8)DM_FRAME_HLEN_MIN;
  stIn.u8Type = (uint8)DM_FRAME_T_REQ;
  stIn.u8Flag = 0u;
  stIn.u.stReq.u16OpID = 0x1234u;
  stIn.u.stReq.u16SubOp = 0x0056u;
  stIn.u.stReq.u32ReqID = 0xAABBCCDDu;
  stIn.u32Len = 1024u;
  TEST_CHECK(0 == dm_frame_put(au8, &stIn));
  TEST_CHECK((0xD4u == au8[0]) && (0x4Du == au8[1]) && (0x14u == au8[2]) && (0x20u == au8[3]));
  memset(&stOut, 0, sizeof(stOut));
  TEST_CHECK(0 == dm_frame_get(au8, &stOut));
  TEST_CHECK((0x1234u == stOut.u.stReq.u16OpID) && (0x0056u == stOut.u.stReq.u16SubOp) &&
             (0xAABBCCDDu == stOut.u.stReq.u32ReqID) && (1024u == stOut.u32Len));

  /* RESP */
  memset(&stIn, 0, sizeof(stIn));
  stIn.u16Magic = (uint16)DM_FRAME_MAGIC;
  stIn.u8Ver = (uint8)DM_FRAME_VER;
  stIn.u8Hlen = 6u; /* 24B 含 8B 扩展头 */
  stIn.u8Type = (uint8)DM_FRAME_T_RESP;
  stIn.u.stResp.i32Status = -100005;
  stIn.u.stResp.u32ReqID = 42u;
  stIn.u32Len = 12u;
  TEST_CHECK(0 == dm_frame_put(au8, &stIn));
  TEST_CHECK(0 == dm_frame_get(au8, &stOut));
  TEST_CHECK((6u == stOut.u8Hlen) && (24u == dm_frame_head_bytes(&stOut)) &&
             (-100005 == stOut.u.stResp.i32Status) && (42u == stOut.u.stResp.u32ReqID));

  /* NOTIFY */
  memset(&stIn, 0, sizeof(stIn));
  stIn.u16Magic = (uint16)DM_FRAME_MAGIC;
  stIn.u8Ver = (uint8)DM_FRAME_VER;
  stIn.u8Hlen = (uint8)DM_FRAME_HLEN_MIN;
  stIn.u8Type = (uint8)DM_FRAME_T_NOTIFY;
  stIn.u.stNotify.u16TopicID = 0x2001u;
  stIn.u.stNotify.u16SubID = 0x0009u;
  stIn.u.stNotify.u32Seq = 777u;
  stIn.u32Len = 5u;
  TEST_CHECK(0 == dm_frame_put(au8, &stIn));
  TEST_CHECK(0 == dm_frame_get(au8, &stOut));
  TEST_CHECK((0x2001u == stOut.u.stNotify.u16TopicID) && (9u == stOut.u.stNotify.u16SubID) &&
             (777u == stOut.u.stNotify.u32Seq));

  /* 放行 DM_FRAME_F_SENSITIVE(0x04)，严格拒收 ENCRYPT / COMPRESS / 未知 bit / 非法 ver/hlen/type */
  au8[3] = (uint8)((DM_FRAME_T_REQ << 5u) | DM_FRAME_F_SENSITIVE);
  TEST_CHECK(0 == dm_frame_get(au8, &stOut));
  TEST_CHECK(DM_FRAME_F_SENSITIVE == stOut.u8Flag);
  au8[3] = (uint8)((DM_FRAME_T_REQ << 5u) | DM_FRAME_F_ENCRYPT);
  TEST_CHECK(-1 == dm_frame_get(au8, &stOut));
  au8[3] = (uint8)((DM_FRAME_T_REQ << 5u) | DM_FRAME_F_COMPRESS);
  TEST_CHECK(-1 == dm_frame_get(au8, &stOut));
  au8[3] = (uint8)((DM_FRAME_T_REQ << 5u) | 0x10u);
  TEST_CHECK(-1 == dm_frame_get(au8, &stOut));
  au8[3] = (uint8)(DM_FRAME_T_REQ << 5u);
  au8[2] = 0x24u; /* ver = 2 */
  TEST_CHECK(-1 == dm_frame_get(au8, &stOut));
  au8[2] = 0x13u; /* hlen = 3 < 4 */
  TEST_CHECK(-1 == dm_frame_get(au8, &stOut));
  au8[2] = 0x14u;
  au8[3] = (uint8)(4u << 5u); /* type = 4 */
  TEST_CHECK(-1 == dm_frame_get(au8, &stOut));
  return;
}

/* ============================ 2. 路由事务与跨 owner 保护 ============================ */
static int test__noop_before(dm_in void *pvArg)
{
  (void)pvArg;
  return DM_SUCCESS;
}

static void test_route_tx_and_owner(void)
{
  TEST_CASE("link route_tx: static snapshot commit/rollback, cross-owner DM_EXISTS, owner purge");
  TEST_CHECK(DM_SUCCESS == dm_link_init());
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x00F1u, test__noop_before, NULL, NULL));

  /* 首次动态加载事务（owner=100）：禁止覆盖系统静态路由（owner=0） */
  TEST_CHECK(DM_SUCCESS == dm__link_route_tx_begin(0u, 100u));
  TEST_CHECK(DM_BUSY == dm__link_route_tx_begin(0u, 101u)); /* 防重入 */
  TEST_CHECK(DM_EXISTS == dm_link_request_register(0x00F1u, test__noop_before, NULL, NULL));
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x1001u, test__noop_before, NULL, NULL));
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x1002u, test__noop_before, NULL, NULL));
  dm__link_route_tx_commit();
  TEST_CHECK(1 == dm_link_request_is_registered(0x1001u));
  TEST_CHECK(1 == dm_link_request_is_registered(0x1002u));

  /* 热替换失败回滚（100 -> 101）：瞬时恢复旧表 */
  TEST_CHECK(DM_SUCCESS == dm__link_route_tx_begin(100u, 101u));
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x1001u, test__noop_before, NULL, NULL));
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x1003u, test__noop_before, NULL, NULL));
  dm__link_route_tx_rollback();
  TEST_CHECK(1 == dm_link_request_is_registered(0x1001u));
  TEST_CHECK(1 == dm_link_request_is_registered(0x1002u));
  TEST_CHECK(0 == dm_link_request_is_registered(0x1003u));

  /* 热替换成功提交（100 -> 101）：自动清掉新版删除的孤儿路由 0x1002 */
  TEST_CHECK(DM_SUCCESS == dm__link_route_tx_begin(100u, 101u));
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x1001u, test__noop_before, NULL, NULL));
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x1003u, test__noop_before, NULL, NULL));
  dm__link_route_tx_commit();
  TEST_CHECK(1 == dm_link_request_is_registered(0x1001u));
  TEST_CHECK(0 == dm_link_request_is_registered(0x1002u));
  TEST_CHECK(1 == dm_link_request_is_registered(0x1003u));

  /* 卸载归属 101：全部路由摘除，静态路由 0x00F1 完好 */
  dm__link_owner_unregister(101u);
  TEST_CHECK(0 == dm_link_request_is_registered(0x1001u));
  TEST_CHECK(0 == dm_link_request_is_registered(0x1003u));
  TEST_CHECK(1 == dm_link_request_is_registered(0x00F1u));

  dm_link_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  return;
}

static void test_pruned_proto_unreg(void)
{
  TEST_CASE("pruned protocols: disabled built-in transports return DM_LINK_ERR_PROTO_UNREG");
  TEST_CHECK(DM_SUCCESS == dm_link_init());
#ifndef DM_ENABLE_PROTO_TCP
  TEST_CHECK(DM_LINK_ERR_PROTO_UNREG ==
             dm_link_listen(DM_LINK_PROTO_TCP, "127.0.0.1", TEST_PORT_TCP));
#endif
#ifndef DM_ENABLE_PROTO_UDP
  TEST_CHECK(DM_LINK_ERR_PROTO_UNREG ==
             dm_link_listen(DM_LINK_PROTO_UDP, "127.0.0.1", TEST_PORT_UDP));
#endif
#ifndef DM_ENABLE_PROTO_IPC
  TEST_CHECK(DM_LINK_ERR_PROTO_UNREG == dm_link_listen(DM_LINK_PROTO_IPC, "dm_unreg.sock", 0u));
#endif
#ifndef DM_ENABLE_TLS
  TEST_CHECK(DM_LINK_ERR_PROTO_UNREG ==
             dm_link_listen(DM_LINK_PROTO_TLS, "127.0.0.1", TEST_PORT_TLS));
#endif
  dm_link_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  return;
}

/* ============================ 3. TCP DM↔DM 全双工 + work/after + hlen>4 + 坏 flag
 * ============================ */
#ifdef DM_ENABLE_PROTO_TCP
typedef struct test_bidir_ctx
{
  dm_conn_id_t u64SrvConn;
  dm_conn_id_t u64CliConn;
  int iDir1Ok;
  int iDir2Ok;
  int iCancelOk;
  int iHlenExtOk;
  int iBadFlagClosed;
} test_bidir_ctx_st;

static test_bidir_ctx_st g_stBidir;

typedef struct test_work_arg
{
  dm_conn_id_t u64ConnID;
  uint32 u32ReqID;
  uint16 u16SubOp;
  uint32 u32Sum;
  uint8 au8Buf[32];
  uint32 u32Len;
} test_work_arg_st;

static int test__bidir_srv_before(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  test_work_arg_st *pstTask =
      (test_work_arg_st *)dm_malloc_tag(sizeof(test_work_arg_st), DM_MEM_TAG_SCENARIO);

  if (NULL == pstTask)
  {
    return DM_ALLOC;
  }
  memset(pstTask, 0, sizeof(*pstTask));
  pstTask->u64ConnID = pstMsg->u64ConnID;
  pstTask->u32ReqID = pstMsg->u32Seq;
  pstTask->u16SubOp = pstMsg->u16SubID;
  pstTask->u32Len = (pstMsg->u32Len <= sizeof(pstTask->au8Buf)) ? pstMsg->u32Len : 0u;
  if (pstTask->u32Len > 0u)
  {
    memcpy(pstTask->au8Buf, pstMsg->pu8Data, pstTask->u32Len);
  }
  return dm_link_work_submit(pstMsg, pstTask);
}

static void test__bidir_srv_work(dm_in void *pvArg)
{
  test_work_arg_st *pstTask = (test_work_arg_st *)pvArg;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < pstTask->u32Len; u32I++)
  {
    pstTask->u32Sum += pstTask->au8Buf[u32I];
  }
  pstTask->u32Sum += pstTask->u16SubOp;
  return;
}

static void test__bidir_srv_after(dm_in void *pvArg, dm_in int iStatus)
{
  test_work_arg_st *pstTask = (test_work_arg_st *)pvArg;
  uint8 au8Out[4];

  if (DM_SUCCESS == iStatus)
  {
    dm_frame_wr32(au8Out, pstTask->u32Sum);
    (void)dm_link_response(pstTask->u64ConnID, pstTask->u32ReqID, DM_SUCCESS, au8Out, 4u);
  }
  dm_free_tag(pstTask);
  return;
}

static int test__bidir_rev_before(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, "pong", 4u);
}

static int test__bidir_ext_before(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  if ((5u == pstMsg->u32Len) && (0 == memcmp(pstMsg->pu8Data, "hello", 5u)))
  {
    g_stBidir.iHlenExtOk = 1;
  }
  return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, "ok", 2u);
}

static void test__bidir_on_dir2_resp(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  (void)pvUser;
  if ((DM_SUCCESS == pstResp->i32Status) && (4u == pstResp->u32Len) &&
      (0 == memcmp(pstResp->pu8Data, "pong", 4u)))
  {
    g_stBidir.iDir2Ok = 1;
  }
  test__watchdog_stop();
  dm_link_fini();
  return;
}

static void test__bidir_on_dir1_resp(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  dm_link_req_opt_st stOpt;
  uint32 u32CancelID = 0u;

  (void)pvUser;
  /* "abc" = 97+98+99=294, + subOp(7) = 301 */
  if ((DM_SUCCESS == pstResp->i32Status) && (4u == pstResp->u32Len) &&
      (301u == dm_frame_rd32(pstResp->pu8Data)))
  {
    g_stBidir.iDir1Ok = 1;
  }

  /* 测试 cancel：发一条永不回包请求后立即取消 */
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u64ConnID = g_stBidir.u64CliConn;
  stOpt.u16OpID = 0x1199u;
  stOpt.u32TimeoutMs = 2000u;
  stOpt.pfOnResp = test__bidir_on_dir2_resp;
  stOpt.pu32ReqIDOut = &u32CancelID;
  if ((DM_SUCCESS == dm_link_request(&stOpt)) &&
      (DM_SUCCESS == dm_link_request_cancel(u32CancelID)))
  {
    g_stBidir.iCancelOk = 1;
  }

  /* 方向 2：由服务端连接向客户端反向发 REQ（对等全双工） */
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u64ConnID = g_stBidir.u64SrvConn;
  stOpt.u16OpID = 0x1102u;
  stOpt.pvData = "ping";
  stOpt.u32Len = 4u;
  stOpt.pfOnResp = test__bidir_on_dir2_resp;
  (void)dm_link_request(&stOpt);
  return;
}

static void test__bidir_on_conn(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                                dm_in int iErr, dm_io void *pvUser)
{
  (void)iErr;
  (void)pvUser;
  if (DM_LINK_EV_OPEN != eEv)
  {
    return;
  }
  if (NULL != dm_link_conn_user_get(u64ConnID))
  {
    g_stBidir.u64CliConn = u64ConnID;
  }
  else
  {
    g_stBidir.u64SrvConn = u64ConnID;
  }
  if ((DM_CONN_ID_INVALID != g_stBidir.u64CliConn) && (DM_CONN_ID_INVALID != g_stBidir.u64SrvConn))
  {
    dm_link_req_opt_st stOpt;
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.u64ConnID = g_stBidir.u64CliConn;
    stOpt.u16OpID = 0x1101u;
    stOpt.u16SubOp = 7u;
    stOpt.pvData = "abc";
    stOpt.u32Len = 3u;
    stOpt.pfOnResp = test__bidir_on_dir1_resp;
    (void)dm_link_request(&stOpt);
  }
  return;
}

/* 原始 TCP 探针：测 hlen=6 扩展头跳过 + 坏 flag 立即断连 */
typedef struct test_raw_probe
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWr;
  uint8 au8Send[64];
  uint32 u32SendLen;
  int iSendBadFlag;
} test_raw_probe_st;

static test_raw_probe_st g_stProbe;
static uint8 g_au8ProbeRx[64];

static void test__probe_alloc(dm_in dm_handle_st *pstH, dm_in size_t uS, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uS;
  pstB->base = (char *)g_au8ProbeRx;
  pstB->len = sizeof(g_au8ProbeRx);
  return;
}

static void test__probe_read(dm_in dm_stream_st *pstS, dm_in ssize_t iN,
                             dm_in const dm_buf_st *pstB)
{
  (void)pstB;
  if ((iN > 0) && (0 == g_stProbe.iSendBadFlag))
  {
    /* 收到 hlen=6 扩展帧的 RESP -> 再发一帧带 ENCRYPT 标志的非法帧，验证立即被断连 */
    dm_frame_head_st stBad;
    dm_buf_st stBuf;

    memset(&stBad, 0, sizeof(stBad));
    stBad.u16Magic = (uint16)DM_FRAME_MAGIC;
    stBad.u8Ver = (uint8)DM_FRAME_VER;
    stBad.u8Hlen = (uint8)DM_FRAME_HLEN_MIN;
    stBad.u8Type = (uint8)DM_FRAME_T_REQ;
    stBad.u8Flag = (uint8)DM_FRAME_F_ENCRYPT;
    stBad.u.stReq.u16OpID = 0x1103u;
    stBad.u.stReq.u32ReqID = 2u;
    (void)dm_frame_put(g_stProbe.au8Send, &stBad);
    g_stProbe.iSendBadFlag = 1;
    stBuf = dm_buf_init((char *)g_stProbe.au8Send, DM_FRAME_HEAD);
    (void)dm_write(&g_stProbe.stWr, pstS, &stBuf, 1u, NULL);
    return;
  }
  if (iN < 0)
  {
    if (0 != g_stProbe.iSendBadFlag)
    {
      g_stBidir.iBadFlagClosed = 1;
    }
    dm_close((dm_handle_st *)pstS, NULL);
    test__watchdog_stop();
    dm_link_fini();
  }
  return;
}

static void test__probe_on_conn(dm_in dm_connect_st *pstReq, dm_in int iStatus)
{
  dm_buf_st stBuf;
  if (DM_SUCCESS != iStatus)
  {
    dm_close((dm_handle_st *)pstReq->handle, NULL);
    test__watchdog_stop();
    dm_link_fini();
    return;
  }
  (void)dm_read_start((dm_stream_st *)pstReq->handle, test__probe_alloc, test__probe_read);
  stBuf = dm_buf_init((char *)g_stProbe.au8Send, g_stProbe.u32SendLen);
  (void)dm_write(&g_stProbe.stWr, (dm_stream_st *)pstReq->handle, &stBuf, 1u, NULL);
  return;
}

static void test_tcp_e2e_bidir_and_hlen_ext(void)
{
  static int s_iCliMarker = 1;
  dm_link_stats_st stStats;
  struct sockaddr_in stAddr;
  dm_frame_head_st stExt;

  TEST_CASE("TCP E2E: DM<->DM bidirectional REQ/RESP + work/after + cancel + hlen=6 + bad flag");
  memset(&g_stBidir, 0, sizeof(g_stBidir));

  /* 子测试 A：双向对等 + 线程池 + cancel */
  TEST_CHECK(DM_SUCCESS == dm_link_init());
  dm_link_conn_cb_set(test__bidir_on_conn, NULL);
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x1101u, test__bidir_srv_before,
                                                    test__bidir_srv_work, test__bidir_srv_after));
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x1102u, test__bidir_rev_before, NULL, NULL));
  TEST_CHECK(DM_SUCCESS == dm_link_listen(DM_LINK_PROTO_TCP, "127.0.0.1", TEST_PORT_TCP));
  TEST_CHECK(DM_SUCCESS ==
             dm_link_dial(DM_LINK_PROTO_TCP, "127.0.0.1", TEST_PORT_TCP, &s_iCliMarker));

  test__watchdog_start(4000u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK((0 == g_iTimedOut) && (1 == g_stBidir.iDir1Ok) && (1 == g_stBidir.iDir2Ok) &&
             (1 == g_stBidir.iCancelOk));
  TEST_CHECK(0u == dm__link_total_inflight_get());

  /* 子测试 B：hlen=6 扩展头跳过 + 非法 flag 立即断连 + wire_errs 计数 */
  TEST_CHECK(DM_SUCCESS == dm_link_init());
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x1103u, test__bidir_ext_before, NULL, NULL));
  TEST_CHECK(DM_SUCCESS == dm_link_listen(DM_LINK_PROTO_TCP, "127.0.0.1", TEST_PORT_TCP));

  memset(&g_stProbe, 0, sizeof(g_stProbe));
  memset(&stExt, 0, sizeof(stExt));
  stExt.u16Magic = (uint16)DM_FRAME_MAGIC;
  stExt.u8Ver = (uint8)DM_FRAME_VER;
  stExt.u8Hlen = 6u; /* 24B = 16B 基本头 + 8B 未知扩展头 */
  stExt.u8Type = (uint8)DM_FRAME_T_REQ;
  stExt.u.stReq.u16OpID = 0x1103u;
  stExt.u.stReq.u32ReqID = 1u;
  stExt.u32Len = 5u;
  (void)dm_frame_put(g_stProbe.au8Send, &stExt);
  memset(g_stProbe.au8Send + 16, 0xEE, 8u); /* 8B 未知扩展区 */
  memcpy(g_stProbe.au8Send + 24, "hello", 5u);
  g_stProbe.u32SendLen = 29u;

  (void)dm_ip4_addr("127.0.0.1", (int)TEST_PORT_TCP, &stAddr);
  (void)dm_tcp_init(dm_default_loop(), &g_stProbe.stTcp);
  test__watchdog_start(4000u);
  (void)dm_tcp_connect(&g_stProbe.stConn, &g_stProbe.stTcp, (const struct sockaddr *)&stAddr,
                       test__probe_on_conn);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);

  dm_link_stats_get(&stStats);
  TEST_CHECK((0 == g_iTimedOut) && (1 == g_stBidir.iHlenExtOk) && (1 == g_stBidir.iBadFlagClosed));
  TEST_CHECK(stStats.u64WireErrs >= 1u);
  return;
}
#endif /* DM_ENABLE_PROTO_TCP */

/* ============================ 4. IPC + TCP + UDP 跨协议 1:N 广播 ============================ */
#if defined(DM_ENABLE_PROTO_TCP) && defined(DM_ENABLE_PROTO_UDP) && defined(DM_ENABLE_PROTO_IPC)
static int g_iPubSubCount = 0;
static int g_iPubRecvCount = 0;
static int g_iPubReadyConns = 0;

static int test__pub_on_notify(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  if ((0x2001u == pstMsg->u16ID) && (pstMsg->u32Seq > 0u) && (9u == pstMsg->u32Len) &&
      (0 == memcmp(pstMsg->pu8Data, "broadcast", 9u)))
  {
    g_iPubRecvCount++;
    if (g_iPubRecvCount >= 3)
    {
      test__watchdog_stop();
      dm_link_fini();
    }
  }
  return DM_SUCCESS;
}

static int test__pub_on_hello_req(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  if (DM_SUCCESS == dm_link_sub(pstMsg->u64ConnID, 0x2001u))
  {
    g_iPubSubCount++;
  }
  (void)dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, NULL, 0u);
  if (g_iPubSubCount >= 3)
  {
    (void)dm_link_publish(0x2001u, "broadcast", 9u);
  }
  return DM_SUCCESS;
}

static void test__pub_on_resp(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  (void)pstResp;
  (void)pvUser;
  return;
}

static void test__pub_on_conn(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                              dm_in int iErr, dm_io void *pvUser)
{
  (void)iErr;
  (void)pvUser;
  if ((DM_LINK_EV_OPEN == eEv) && (NULL != dm_link_conn_user_get(u64ConnID)))
  {
    dm_link_req_opt_st stOpt;
    g_iPubReadyConns++;
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.u64ConnID = u64ConnID;
    stOpt.u16OpID = 0x2000u;
    stOpt.pfOnResp = test__pub_on_resp;
    (void)dm_link_request(&stOpt);
  }
  return;
}

static void test_ipc_and_cross_proto_publish(void)
{
  static int s_iMark = 1;
  char acSock[320] = {0};

  TEST_CASE("TCP + IPC + UDP: 1:N cross-protocol dm_link_publish(topic=0x2001)");
#if defined(_WIN32)
  (void)snprintf(acSock, sizeof(acSock), "\\\\.\\pipe\\dm_test_ipc_%d", (int)dm_os_getpid());
#else
  {
    char acTmp[256] = {0};
    size_t uTmpLen = sizeof(acTmp);
    TEST_CHECK(0 == dm_os_tmpdir(acTmp, &uTmpLen));
    (void)snprintf(acSock, sizeof(acSock), "%s/dm_test_ipc_%d.sock", acTmp, (int)dm_os_getpid());
  }
#endif

  g_iPubSubCount = 0;
  g_iPubRecvCount = 0;
  g_iPubReadyConns = 0;
  TEST_CHECK(DM_SUCCESS == dm_link_init());
  dm_link_conn_cb_set(test__pub_on_conn, NULL);
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x2000u, test__pub_on_hello_req, NULL, NULL));
  TEST_CHECK(DM_SUCCESS == dm_link_notify_register(0x2001u, test__pub_on_notify, NULL, NULL));

  TEST_CHECK(DM_SUCCESS == dm_link_listen(DM_LINK_PROTO_TCP, "127.0.0.1", TEST_PORT_PUB));
  TEST_CHECK(DM_SUCCESS == dm_link_listen(DM_LINK_PROTO_UDP, "127.0.0.1", TEST_PORT_PUB));
  TEST_CHECK(DM_SUCCESS == dm_link_listen(DM_LINK_PROTO_IPC, acSock, 0u));

  TEST_CHECK(DM_SUCCESS == dm_link_dial(DM_LINK_PROTO_TCP, "127.0.0.1", TEST_PORT_PUB, &s_iMark));
  TEST_CHECK(DM_SUCCESS == dm_link_dial(DM_LINK_PROTO_UDP, "127.0.0.1", TEST_PORT_PUB, &s_iMark));
  TEST_CHECK(DM_SUCCESS == dm_link_dial(DM_LINK_PROTO_IPC, acSock, 0u, &s_iMark));

  test__watchdog_start(4000u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK((0 == g_iTimedOut) && (3 == g_iPubReadyConns) && (3 == g_iPubSubCount) &&
             (3 == g_iPubRecvCount));
  return;
}
#endif /* TCP && UDP && IPC */

/* ============================ 5. UDP 上限 / 空闲老化 / pfStopEp 清理 ============================
 */
#ifdef DM_ENABLE_PROTO_UDP
static dm_conn_id_t g_u64UdpCliConn = DM_CONN_ID_INVALID;
static int g_iUdpAgedClosed = 0;
static int g_iUdpRespOk = 0;

static int test__udp_on_req(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, pstMsg->pu8Data,
                          pstMsg->u32Len);
}

static void test__udp_on_resp(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  (void)pvUser;
  if ((DM_SUCCESS == pstResp->i32Status) && (3u == pstResp->u32Len) &&
      (0 == memcmp(pstResp->pu8Data, "udp", 3u)))
  {
    g_iUdpRespOk = 1;
  }
  return;
}

static void test__udp_on_conn(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                              dm_in int iErr, dm_io void *pvUser)
{
  (void)pvUser;
  if ((DM_LINK_EV_OPEN == eEv) && (NULL != dm_link_conn_user_get(u64ConnID)))
  {
    g_u64UdpCliConn = u64ConnID;
  }
  else if ((DM_LINK_EV_CLOSE == eEv) && (DM_TIMEOUT == iErr))
  {
    g_iUdpAgedClosed = 1;
    test__watchdog_stop();
    dm_link_fini();
  }
  return;
}

static void test_udp_limits_and_aging(void)
{
  static int s_iMark = 1;
  static uint8 s_au8TooBig[65500];
  dm_link_req_opt_st stOpt;

  TEST_CASE("UDP: 65507B oversize DM_RANGE, round-trip, idle aging auto-close");
  g_u64UdpCliConn = DM_CONN_ID_INVALID;
  g_iUdpAgedClosed = 0;
  g_iUdpRespOk = 0;

  TEST_CHECK(DM_SUCCESS == dm_link_init());
  dm__link_udp_idle_timeout_set(60u);
  dm_link_conn_cb_set(test__udp_on_conn, NULL);
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x3001u, test__udp_on_req, NULL, NULL));
  TEST_CHECK(DM_SUCCESS == dm_link_listen(DM_LINK_PROTO_UDP, "127.0.0.1", TEST_PORT_UDP));
  TEST_CHECK(DM_SUCCESS == dm_link_dial(DM_LINK_PROTO_UDP, "127.0.0.1", TEST_PORT_UDP, &s_iMark));
  TEST_CHECK(DM_CONN_ID_INVALID != g_u64UdpCliConn);

  /* 超 65507B（16B 头 + 65500B > 65507B）必须立刻返回 DM_RANGE */
  TEST_CHECK(DM_RANGE ==
             dm_link_notify(g_u64UdpCliConn, 0x3002u, s_au8TooBig, sizeof(s_au8TooBig)));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u64ConnID = g_u64UdpCliConn;
  stOpt.u16OpID = 0x3001u;
  stOpt.pvData = "udp";
  stOpt.u32Len = 3u;
  stOpt.pfOnResp = test__udp_on_resp;
  TEST_CHECK(DM_SUCCESS == dm_link_request(&stOpt));

  test__watchdog_start(3000u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK((0 == g_iTimedOut) && (1 == g_iUdpRespOk) && (1 == g_iUdpAgedClosed));
  return;
}
#endif /* DM_ENABLE_PROTO_UDP */

/* ============================ 6. TLS + mTLS + 错证拒收 + 证书热更新 ============================
 */
#ifdef DM_ENABLE_TLS
typedef struct test_tls_ctx
{
  dm_conn_id_t u64Conn1;
  dm_conn_id_t u64Conn2;
  int iStep;
  int iBigOk;
  int iHotOldConnOk;
  int iHotNewConnOk;
  int iBadCertRejected;
  char acCert2[384];
  char acKey2[384];
  char acCa[384];
} test_tls_ctx_st;

static test_tls_ctx_st g_stTls;
static uint8 g_au8TlsBig[16384];

static int test__tls_on_req(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, pstMsg->pu8Data,
                          pstMsg->u32Len);
}

static void test__tls_on_resp3(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  (void)pvUser;
  if ((DM_SUCCESS == pstResp->i32Status) && (5u == pstResp->u32Len) &&
      (0 == memcmp(pstResp->pu8Data, "newOK", 5u)))
  {
    g_stTls.iHotNewConnOk = 1;
  }
  test__watchdog_stop();
  dm_link_fini();
  return;
}

static void test__tls_on_resp2(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  static int s_iMark2 = 2;
  (void)pvUser;
  if ((DM_SUCCESS == pstResp->i32Status) && (5u == pstResp->u32Len) &&
      (0 == memcmp(pstResp->pu8Data, "oldOK", 5u)))
  {
    g_stTls.iHotOldConnOk = 1;
  }
  /* 再用热更新后的新证书建第二条连接 */
  (void)dm_link_dial(DM_LINK_PROTO_TLS, "127.0.0.1", TEST_PORT_TLS, &s_iMark2);
  return;
}

static void test__tls_on_resp1(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  dm_link_tls_opt_st stReload;
  dm_link_req_opt_st stOpt;

  (void)pvUser;
  if ((DM_SUCCESS == pstResp->i32Status) && (sizeof(g_au8TlsBig) == pstResp->u32Len) &&
      (0x5Au == pstResp->pu8Data[0]) && (0x5Au == pstResp->pu8Data[sizeof(g_au8TlsBig) - 1u]))
  {
    g_stTls.iBigOk = 1;
  }
  /* 活跃连接存在期间热更新 TLS 证书（验证引用计数不可变配置 0 UAF） */
  memset(&stReload, 0, sizeof(stReload));
  stReload.pcCaPem = g_stTls.acCa;
  stReload.pcCertPem = g_stTls.acCert2;
  stReload.pcKeyPem = g_stTls.acKey2;
  stReload.pcServerName = "localhost";
  stReload.bVerifyPeer = 1u;
  if (DM_SUCCESS == dm_link_tls_config_set(&stReload))
  {
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.u64ConnID = g_stTls.u64Conn1;
    stOpt.u16OpID = 0x4001u;
    stOpt.pvData = "oldOK";
    stOpt.u32Len = 5u;
    stOpt.pfOnResp = test__tls_on_resp2;
    (void)dm_link_request(&stOpt);
  }
  return;
}

static void test__tls_on_conn(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                              dm_in int iErr, dm_io void *pvUser)
{
  int *piMark = NULL;
  dm_link_req_opt_st stOpt;

  (void)iErr;
  (void)pvUser;
  if (DM_LINK_EV_OPEN != eEv)
  {
    return;
  }
  piMark = (int *)dm_link_conn_user_get(u64ConnID);
  if (NULL == piMark)
  {
    return;
  }
  if (1 == *piMark)
  {
    g_stTls.u64Conn1 = u64ConnID;
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.u64ConnID = u64ConnID;
    stOpt.u16OpID = 0x4001u;
    stOpt.pvData = g_au8TlsBig;
    stOpt.u32Len = (uint32)sizeof(g_au8TlsBig);
    stOpt.pfOnResp = test__tls_on_resp1;
    (void)dm_link_request(&stOpt);
  }
  else if (2 == *piMark)
  {
    g_stTls.u64Conn2 = u64ConnID;
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.u64ConnID = u64ConnID;
    stOpt.u16OpID = 0x4001u;
    stOpt.pvData = "newOK";
    stOpt.u32Len = 5u;
    stOpt.pfOnResp = test__tls_on_resp3;
    (void)dm_link_request(&stOpt);
  }
  return;
}

static void test__tls_bad_on_conn(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                                  dm_in int iErr, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)pvUser;
  if ((DM_LINK_EV_OPEN_FAIL == eEv) && (DM_LINK_ERR_TLS == iErr))
  {
    g_stTls.iBadCertRejected = 1;
    test__watchdog_stop();
    dm_link_fini();
  }
  return;
}

static int test__tls_gen_certs(dm_in const char *pcDir)
{
  dm_fs_st stFs;
  char acExt[384];
  char acCmd[2048];
  FILE *fp = NULL;
  int iMkRc = 0;
  int iRc = 0;

  memset(&stFs, 0, sizeof(stFs));
  iMkRc = dm_fs_mkdir(NULL, &stFs, pcDir, 0700, NULL);
  dm_fs_req_cleanup(&stFs);
  if ((0 != iMkRc) && (DM_EEXIST != iMkRc))
  {
    return -1;
  }

  (void)snprintf(acExt, sizeof(acExt), "%s/ext.cnf", pcDir);
  fp = fopen(acExt, "wb");
  if (NULL == fp)
  {
    return -1;
  }
  (void)fputs("subjectAltName=DNS:localhost,IP:127.0.0.1\n", fp);
  (void)fclose(fp);

#if defined(_WIN32)
  (void)snprintf(acCmd, sizeof(acCmd),
                 "cd /d \"%s\" && "
                 "openssl req -x509 -newkey rsa:2048 -nodes -keyout ca.key -out ca.pem "
                 "  -days 1 -subj \"/CN=DM-Test-CA\" >nul 2>&1 && "
                 "openssl req -newkey rsa:2048 -nodes -keyout leaf1.key -out leaf1.csr "
                 "  -subj \"/CN=localhost\" >nul 2>&1 && "
                 "openssl x509 -req -in leaf1.csr -CA ca.pem -CAkey ca.key "
                 "  -CAcreateserial -out leaf1.pem -days 1 -extfile ext.cnf >nul 2>&1 && "
                 "openssl req -newkey rsa:2048 -nodes -keyout leaf2.key -out leaf2.csr "
                 "  -subj \"/CN=localhost\" >nul 2>&1 && "
                 "openssl x509 -req -in leaf2.csr -CA ca.pem -CAkey ca.key "
                 "  -CAcreateserial -out leaf2.pem -days 1 -extfile ext.cnf >nul 2>&1 && "
                 "openssl req -x509 -newkey rsa:2048 -nodes -keyout bad.key -out bad.pem "
                 "  -days 1 -subj \"/CN=evil\" >nul 2>&1",
                 pcDir);
#else
  (void)snprintf(acCmd, sizeof(acCmd),
                 "cd '%s' && "
                 "openssl req -x509 -newkey rsa:2048 -nodes -keyout ca.key -out ca.pem "
                 "  -days 1 -subj '/CN=DM-Test-CA' >/dev/null 2>&1 && "
                 "openssl req -newkey rsa:2048 -nodes -keyout leaf1.key -out leaf1.csr "
                 "  -subj '/CN=localhost' >/dev/null 2>&1 && "
                 "openssl x509 -req -in leaf1.csr -CA ca.pem -CAkey ca.key "
                 "  -CAcreateserial -out leaf1.pem -days 1 -extfile ext.cnf >/dev/null 2>&1 && "
                 "openssl req -newkey rsa:2048 -nodes -keyout leaf2.key -out leaf2.csr "
                 "  -subj '/CN=localhost' >/dev/null 2>&1 && "
                 "openssl x509 -req -in leaf2.csr -CA ca.pem -CAkey ca.key "
                 "  -CAcreateserial -out leaf2.pem -days 1 -extfile ext.cnf >/dev/null 2>&1 && "
                 "openssl req -x509 -newkey rsa:2048 -nodes -keyout bad.key -out bad.pem "
                 "  -days 1 -subj '/CN=evil' >/dev/null 2>&1",
                 pcDir);
#endif
  iRc = system(acCmd);
  return (0 == iRc) ? 0 : -1;
}

static void test__tls_rmdir_rf(dm_in const char *pcDir)
{
  char acRm[400] = {0};
  int iRmRc = 0;

#if defined(_WIN32)
  (void)snprintf(acRm, sizeof(acRm), "rmdir /s /q \"%s\" >nul 2>&1", pcDir);
#else
  (void)snprintf(acRm, sizeof(acRm), "rm -rf '%s'", pcDir);
#endif
  iRmRc = system(acRm);
  (void)iRmRc;
  return;
}

static void test_tls_mtls_and_hot_reload(void)
{
  static int s_iMark1 = 1;
  char acTmp[256] = {0};
  char acDir[320] = {0};
  char acCert1[384] = {0};
  char acKey1[384] = {0};
  char acBadCert[384] = {0};
  char acBadKey[384] = {0};
  size_t uTmpLen = sizeof(acTmp);
  dm_link_tls_opt_st stOpt;
  dm_link_stats_st stStats;

  TEST_CASE("TLS(5): mTLS 16KB frame + live hot cert reload (0 UAF) + bad cert rejection");
  TEST_CHECK(0 == dm_os_tmpdir(acTmp, &uTmpLen));
  (void)snprintf(acDir, sizeof(acDir), "%s/dm_tls_test_%d", acTmp, (int)dm_os_getpid());
  TEST_CHECK(0 == test__tls_gen_certs(acDir));

  memset(&g_stTls, 0, sizeof(g_stTls));
  memset(g_au8TlsBig, 0x5A, sizeof(g_au8TlsBig));
  (void)snprintf(g_stTls.acCa, sizeof(g_stTls.acCa), "%s/ca.pem", acDir);
  (void)snprintf(acCert1, sizeof(acCert1), "%s/leaf1.pem", acDir);
  (void)snprintf(acKey1, sizeof(acKey1), "%s/leaf1.key", acDir);
  (void)snprintf(g_stTls.acCert2, sizeof(g_stTls.acCert2), "%s/leaf2.pem", acDir);
  (void)snprintf(g_stTls.acKey2, sizeof(g_stTls.acKey2), "%s/leaf2.key", acDir);
  (void)snprintf(acBadCert, sizeof(acBadCert), "%s/bad.pem", acDir);
  (void)snprintf(acBadKey, sizeof(acBadKey), "%s/bad.key", acDir);

  /* 子测试 A+B：mTLS 16KB + 活跃连接中证书热更新 */
  TEST_CHECK(DM_SUCCESS == dm_link_init());
  dm_link_conn_cb_set(test__tls_on_conn, NULL);
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x4001u, test__tls_on_req, NULL, NULL));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcCaPem = g_stTls.acCa;
  stOpt.pcCertPem = acCert1;
  stOpt.pcKeyPem = acKey1;
  stOpt.pcServerName = "localhost";
  stOpt.bVerifyPeer = 1u;
  TEST_CHECK(DM_SUCCESS == dm_link_tls_config_set(&stOpt));
  TEST_CHECK(DM_SUCCESS == dm_link_listen(DM_LINK_PROTO_TLS, "127.0.0.1", TEST_PORT_TLS));
  TEST_CHECK(DM_SUCCESS == dm_link_dial(DM_LINK_PROTO_TLS, "127.0.0.1", TEST_PORT_TLS, &s_iMark1));

  test__watchdog_start(5000u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK((0 == g_iTimedOut) && (1 == g_stTls.iBigOk) && (1 == g_stTls.iHotOldConnOk) &&
             (1 == g_stTls.iHotNewConnOk));

  /* 子测试 C：伪造/非信任 CA 证书必须被 mTLS 立即拒收 */
  TEST_CHECK(DM_SUCCESS == dm_link_init());
  dm_link_conn_cb_set(test__tls_bad_on_conn, NULL);
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcCaPem = g_stTls.acCa; /* CA 信任 DM-Test-CA，但服务器与客户端挂自签 evil 证书 */
  stOpt.pcCertPem = acBadCert;
  stOpt.pcKeyPem = acBadKey;
  stOpt.pcServerName = "localhost";
  stOpt.bVerifyPeer = 1u;
  TEST_CHECK(DM_SUCCESS == dm_link_tls_config_set(&stOpt));
  TEST_CHECK(DM_SUCCESS == dm_link_listen(DM_LINK_PROTO_TLS, "127.0.0.1", TEST_PORT_TLS_BAD));
  TEST_CHECK(DM_SUCCESS ==
             dm_link_dial(DM_LINK_PROTO_TLS, "127.0.0.1", TEST_PORT_TLS_BAD, &s_iMark1));

  test__watchdog_start(5000u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  dm_link_stats_get(&stStats);
  TEST_CHECK((0 == g_iTimedOut) && (1 == g_stTls.iBadCertRejected) && (stStats.u64WireErrs >= 1u));

  test__tls_rmdir_rf(acDir);
  return;
}
#endif /* DM_ENABLE_TLS */

/* ============================ 7. 内置系统场景 sys_scene ============================ */
#ifdef DM_ENABLE_SYS_SCENE
#if defined(DM_ENABLE_PROTO_TCP) || defined(DM_ENABLE_PROTO_IPC)
static int g_iSysEchoOk = 0;
static int g_iSysStatOk = 0;
static int g_iSysMemOk = 0;
static int g_iSysLogOk = 0;
static int g_iSysModUnsup = 0;
static dm_conn_id_t g_u64SysCli = DM_CONN_ID_INVALID;

static void test__sys_on_mod_resp(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  (void)pvUser;
#ifdef DM_ENABLE_MOD
  if (DM_SUCCESS == pstResp->i32Status)
#else
  if (DM_UNSUPPORTED == pstResp->i32Status)
#endif
  {
    g_iSysModUnsup = 1;
  }
  test__watchdog_stop();
  dm_link_fini();
  return;
}

static void test__sys_on_log_resp(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  dm_tlv_rd_st stRd;
  dm_tlv_item_st stItem;
  uint8 u8Lvl = 0xFFu;
  dm_link_req_opt_st stOpt;

  (void)pvUser;
  if (DM_SUCCESS == pstResp->i32Status)
  {
    dm_tlv_rd_init(&stRd, pstResp->pu8Data, pstResp->u32Len);
    if ((1 == dm_tlv_next(&stRd, &stItem)) && (DM_SYS_T_LOG_LEVEL == stItem.u16Tag) &&
        dm_tlv_as_u8(&stItem, &u8Lvl) && ((uint8)DM_LOG_LEVEL_WARN == u8Lvl))
    {
      g_iSysLogOk = 1;
    }
  }
  dm_log_set_level(DM_LOG_LEVEL_INFO);
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u64ConnID = g_u64SysCli;
  stOpt.u16OpID = DM_SYS_OP_MOD;
  stOpt.u16SubOp = DM_SYS_MOD_SUB_LIST;
  stOpt.pfOnResp = test__sys_on_mod_resp;
  (void)dm_link_request(&stOpt);
  return;
}

static void test__sys_on_mem_resp(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  dm_tlv_rd_st stRd;
  dm_tlv_item_st stItem;
  uint64 u64Bad = 999u;
  uint8 au8Req[32];
  dm_tlv_wr_st stWr;
  dm_link_req_opt_st stOpt;

  (void)pvUser;
  if (DM_SUCCESS == pstResp->i32Status)
  {
    dm_tlv_rd_init(&stRd, pstResp->pu8Data, pstResp->u32Len);
    if ((1 == dm_tlv_next(&stRd, &stItem)) && (DM_SYS_T_BAD_FREE == stItem.u16Tag) &&
        dm_tlv_as_u64(&stItem, &u64Bad) && (0u == u64Bad))
    {
      g_iSysMemOk = 1;
    }
  }
  dm_tlv_wr_init(&stWr, au8Req, sizeof(au8Req));
  (void)dm_tlv_put_u8(&stWr, DM_SYS_T_LOG_LEVEL, (uint8)DM_LOG_LEVEL_WARN);
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u64ConnID = g_u64SysCli;
  stOpt.u16OpID = DM_SYS_OP_LOG;
  stOpt.pvData = au8Req;
  stOpt.u32Len = (uint32)dm_tlv_wr_len(&stWr);
  stOpt.pfOnResp = test__sys_on_log_resp;
  (void)dm_link_request(&stOpt);
  return;
}

static void test__sys_on_stat_resp(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  dm_tlv_rd_st stRd;
  dm_tlv_item_st stItem;
  char acVer[64] = {0};
  dm_link_req_opt_st stOpt;

  (void)pvUser;
  if (DM_SUCCESS == pstResp->i32Status)
  {
    dm_tlv_rd_init(&stRd, pstResp->pu8Data, pstResp->u32Len);
    if ((1 == dm_tlv_next(&stRd, &stItem)) && (DM_SYS_T_VER == stItem.u16Tag) &&
        dm_tlv_as_cstr(&stItem, acVer, sizeof(acVer)) && (0 == strcmp(acVer, dm_version_string())))
    {
      g_iSysStatOk = 1;
    }
  }
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u64ConnID = g_u64SysCli;
  stOpt.u16OpID = DM_SYS_OP_MEM;
  stOpt.pfOnResp = test__sys_on_mem_resp;
  (void)dm_link_request(&stOpt);
  return;
}

static void test__sys_on_echo_resp(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  dm_tlv_rd_st stRd;
  dm_tlv_item_st stItem;
  char acEcho[32] = {0};
  dm_link_req_opt_st stOpt;

  (void)pvUser;
  if (DM_SUCCESS == pstResp->i32Status)
  {
    dm_tlv_rd_init(&stRd, pstResp->pu8Data, pstResp->u32Len);
    if ((1 == dm_tlv_next(&stRd, &stItem)) && (DM_SYS_T_DATA == stItem.u16Tag) &&
        dm_tlv_as_cstr(&stItem, acEcho, sizeof(acEcho)) && (0 == strcmp(acEcho, "hi_sys")))
    {
      g_iSysEchoOk = 1;
    }
  }
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u64ConnID = g_u64SysCli;
  stOpt.u16OpID = DM_SYS_OP_STAT;
  stOpt.pfOnResp = test__sys_on_stat_resp;
  (void)dm_link_request(&stOpt);
  return;
}

static void test__sys_on_conn(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                              dm_in int iErr, dm_io void *pvUser)
{
  (void)iErr;
  (void)pvUser;
  if ((DM_LINK_EV_OPEN == eEv) && (NULL != dm_link_conn_user_get(u64ConnID)))
  {
    uint8 au8Req[64];
    dm_tlv_wr_st stWr;
    dm_link_req_opt_st stOpt;

    g_u64SysCli = u64ConnID;
    dm_tlv_wr_init(&stWr, au8Req, sizeof(au8Req));
    (void)dm_tlv_put_str(&stWr, DM_SYS_T_DATA, "hi_sys");
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.u64ConnID = u64ConnID;
    stOpt.u16OpID = DM_SYS_OP_ECHO;
    stOpt.pvData = au8Req;
    stOpt.u32Len = (uint32)dm_tlv_wr_len(&stWr);
    stOpt.pfOnResp = test__sys_on_echo_resp;
    (void)dm_link_request(&stOpt);
  }
  return;
}

static void test_sys_scene_e2e(void)
{
  static int s_iMark = 1;
#if !defined(DM_ENABLE_PROTO_TCP) && defined(DM_ENABLE_PROTO_IPC)
  char acSock[320] = {0};
#endif

  TEST_CASE("sys_scene: pure TLV ECHO / STAT / MEM / LOG / MOD(LIST)");
  g_iSysEchoOk = 0;
  g_iSysStatOk = 0;
  g_iSysMemOk = 0;
  g_iSysLogOk = 0;
  g_iSysModUnsup = 0;
  g_u64SysCli = DM_CONN_ID_INVALID;

  TEST_CHECK(DM_SUCCESS == dm_link_init());
  TEST_CHECK(DM_SUCCESS == dm__sys_scene_init(NULL));
  dm_link_conn_cb_set(test__sys_on_conn, NULL);
#ifdef DM_ENABLE_PROTO_TCP
  TEST_CHECK(DM_SUCCESS == dm_link_listen(DM_LINK_PROTO_TCP, "127.0.0.1", TEST_PORT_SYS));
  TEST_CHECK(DM_SUCCESS == dm_link_dial(DM_LINK_PROTO_TCP, "127.0.0.1", TEST_PORT_SYS, &s_iMark));
#else
#if defined(_WIN32)
  (void)snprintf(acSock, sizeof(acSock), "\\\\.\\pipe\\dm_test_sys_%d", (int)dm_os_getpid());
#else
  {
    char acTmp[256] = {0};
    size_t uTmpLen = sizeof(acTmp);
    TEST_CHECK(0 == dm_os_tmpdir(acTmp, &uTmpLen));
    (void)snprintf(acSock, sizeof(acSock), "%s/dm_test_sys_%d.sock", acTmp, (int)dm_os_getpid());
  }
#endif
  TEST_CHECK(DM_SUCCESS == dm_link_listen(DM_LINK_PROTO_IPC, acSock, 0u));
  TEST_CHECK(DM_SUCCESS == dm_link_dial(DM_LINK_PROTO_IPC, acSock, 0u, &s_iMark));
#endif

  test__watchdog_start(4000u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK((0 == g_iTimedOut) && (1 == g_iSysEchoOk) && (1 == g_iSysStatOk) &&
             (1 == g_iSysMemOk) && (1 == g_iSysLogOk) && (1 == g_iSysModUnsup));
  return;
}
#else
static void test_sys_scene_e2e(void)
{
  TEST_CASE("sys_scene: register init/fini without TCP/IPC transport");
  TEST_CHECK(DM_SUCCESS == dm_link_init());
  TEST_CHECK(DM_SUCCESS == dm__sys_scene_init(NULL));
  dm_link_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  return;
}
#endif /* DM_ENABLE_PROTO_TCP || DM_ENABLE_PROTO_IPC */
#endif /* DM_ENABLE_SYS_SCENE */

#ifdef DM_ENABLE_PROTO_UDP
static int g_iUdpSyncCloseOpen = 0;
static int g_iUdpSyncCloseClosed = 0;
static dm_conn_id_t g_u64UdpSyncCli = DM_CONN_ID_INVALID;

static void test__udp_sync_close_on_conn(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                                         dm_in int iErr, dm_io void *pvUser)
{
  (void)iErr;
  (void)pvUser;
  if (DM_LINK_EV_OPEN == eEv)
  {
    if (NULL != dm_link_conn_user_get(u64ConnID))
    {
      g_u64UdpSyncCli = u64ConnID;
      return;
    }
    /* P0-1 回归：UDP 服务端在 EV_OPEN 内同步 dm_link_close，绝不能 UAF 或泄漏 CLOSING 槽 */
    g_iUdpSyncCloseOpen++;
    TEST_CHECK(DM_SUCCESS == dm_link_close(u64ConnID));
  }
  else if (DM_LINK_EV_CLOSE == eEv)
  {
    if (u64ConnID != g_u64UdpSyncCli)
    {
      g_iUdpSyncCloseClosed++;
      test__watchdog_stop();
      dm_stop(dm_default_loop());
    }
  }
  return;
}
#endif

#if defined(DM_ENABLE_PROTO_UDP) || defined(DM_ENABLE_TLS)
static void test_audit_regressions(void)
{
  TEST_CASE("audit P0-1/P1-2/P2-4: UDP EV_OPEN sync close + TLS fail-closed & SNI limit");
#ifdef DM_ENABLE_PROTO_UDP
  {
    static int s_iCliMark = 1;
    dm_link_stats_st stStats;

    g_iUdpSyncCloseOpen = 0;
    g_iUdpSyncCloseClosed = 0;
    g_u64UdpSyncCli = DM_CONN_ID_INVALID;
    TEST_CHECK(DM_SUCCESS == dm_link_init());
    dm_link_conn_cb_set(test__udp_sync_close_on_conn, NULL);
    TEST_CHECK(DM_SUCCESS == dm_link_listen(DM_LINK_PROTO_UDP, "127.0.0.1", 17655u));
    TEST_CHECK(DM_SUCCESS == dm_link_dial(DM_LINK_PROTO_UDP, "127.0.0.1", 17655u, &s_iCliMark));
    TEST_CHECK(DM_CONN_ID_INVALID != g_u64UdpSyncCli);
    TEST_CHECK(DM_SUCCESS == dm_link_notify(g_u64UdpSyncCli, 0x3333u, "hi", 2u));

    test__watchdog_start(2000u);
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
    TEST_CHECK((0 == g_iTimedOut) && (1 == g_iUdpSyncCloseOpen) && (1 == g_iUdpSyncCloseClosed));
    memset(&stStats, 0, sizeof(stStats));
    dm_link_stats_get(&stStats);
    TEST_CHECK(1u == stStats.u64ConnsCur);
    dm_link_fini();
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
#endif

#ifdef DM_ENABLE_TLS
  {
    dm_link_tls_opt_st stTls;
    char acLongSni[260];

    memset(&stTls, 0, sizeof(stTls));
    stTls.bVerifyPeer = 1u;
    stTls.pcCaPem = NULL;
    TEST_CHECK(DM_LINK_ERR_ARG == dm_link_tls_config_set(&stTls));

    memset(acLongSni, 'a', 255u);
    acLongSni[255] = '\0';
    stTls.bVerifyPeer = 0u;
    stTls.pcServerName = acLongSni;
    TEST_CHECK(DM_LINK_ERR_ARG == dm_link_tls_config_set(&stTls));
  }
#endif
  return;
}
#endif

/* ============================ 8. IPC ACL 配置校验与 AppContainer 端到端
 * ============================
 */
#ifdef DM_ENABLE_PROTO_IPC
static int g_iIpcAclRespOk = 0;

static int test__ipc_acl_on_req(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  if ((8u == pstMsg->u32Len) && (0 == memcmp(pstMsg->pu8Data, "acl_ping", 8u)))
  {
    return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, "acl_pong", 8u);
  }
  return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_INVALID, NULL, 0u);
}

static void test__ipc_acl_on_resp(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  (void)pvUser;
  if ((DM_SUCCESS == pstResp->i32Status) && (8u == pstResp->u32Len) &&
      (0 == memcmp(pstResp->pu8Data, "acl_pong", 8u)))
  {
    g_iIpcAclRespOk = 1;
  }
  test__watchdog_stop();
  dm_link_fini();
  return;
}

static void test__ipc_acl_on_conn(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                                  dm_in int iErr, dm_io void *pvUser)
{
  (void)iErr;
  (void)pvUser;
  if ((DM_LINK_EV_OPEN == eEv) && (NULL != dm_link_conn_user_get(u64ConnID)))
  {
    dm_link_req_opt_st stOpt;
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.u64ConnID = u64ConnID;
    stOpt.u16OpID = 0x4501u;
    stOpt.pvData = "acl_ping";
    stOpt.u32Len = 8u;
    stOpt.pfOnResp = test__ipc_acl_on_resp;
    (void)dm_link_request(&stOpt);
  }
  return;
}

static void test_link_ipc_acl_and_roundtrip(void)
{
  static int s_iMark = 1;
  dm_link_ipc_opts_st stOpt;
  dm_link_ipc_opts_st stGot;
  char acSock[320] = {0};

  TEST_CASE("IPC(3) ACL: link_ipc_config_set validation + POSIX 0600 / Win AppContainer E2E");

  /* 1) 默认值与非法入参校验（未配置前诚实反映既有 dm_pipe_bind 语义：OWNER_ONLY + bRejectRemote=0）
   */
  memset(&stGot, 0xAA, sizeof(stGot));
  TEST_CHECK(DM_SUCCESS == dm_link_ipc_config_get(&stGot));
  TEST_CHECK((DM_IPC_ACL_OWNER_ONLY == stGot.eAcl) && (0600u == stGot.u32UnixMode) &&
             (0u == stGot.bRejectRemote));

  TEST_CHECK(DM_INVALID == dm_link_ipc_config_set(NULL));
  TEST_CHECK(DM_INVALID == dm_link_ipc_config_get(NULL));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.eAcl = (dm_ipc_acl_et)99;
  TEST_CHECK(DM_INVALID == dm_link_ipc_config_set(&stOpt));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.eAcl = DM_IPC_ACL_OWNER_ONLY;
  stOpt.bRejectRemote = 2u;
  TEST_CHECK(DM_INVALID == dm_link_ipc_config_set(&stOpt));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.eAcl = DM_IPC_ACL_OWNER_ONLY;
  stOpt.au8Pad[1] = 1u;
  TEST_CHECK(DM_INVALID == dm_link_ipc_config_set(&stOpt));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.eAcl = DM_IPC_ACL_OWNER_ONLY;
  stOpt.u32UnixMode = 0777u;
  TEST_CHECK(DM_INVALID == dm_link_ipc_config_set(&stOpt));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.eAcl = DM_IPC_ACL_APPCONTAINER;
  stOpt.u32UnixMode = 0660u; /* AppContainer 在 Unix 端禁止放宽到 0660 */
  TEST_CHECK(DM_INVALID == dm_link_ipc_config_set(&stOpt));

  /* 2) 合法 OWNER_ONLY（默认 0 -> 0600 与 0660） */
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.eAcl = DM_IPC_ACL_OWNER_ONLY;
  stOpt.u32UnixMode = 0660u;
  stOpt.bRejectRemote = 0u;
  TEST_CHECK(DM_SUCCESS == dm_link_ipc_config_set(&stOpt));
  TEST_CHECK(DM_SUCCESS == dm_link_ipc_config_get(&stGot));
  TEST_CHECK((DM_IPC_ACL_OWNER_ONLY == stGot.eAcl) && (0660u == stGot.u32UnixMode) &&
             (0u == stGot.bRejectRemote));

  /* 3) 合法 APPCONTAINER（强制 bRejectRemote=1 与 Unix 0600）+ 端到端收发 */
#if defined(_WIN32)
  (void)snprintf(acSock, sizeof(acSock), "\\\\.\\pipe\\dm_test_ipc_acl_%d", (int)dm_os_getpid());
#else
  {
    char acTmp[256] = {0};
    size_t uTmpLen = sizeof(acTmp);
    TEST_CHECK(0 == dm_os_tmpdir(acTmp, &uTmpLen));
    (void)snprintf(acSock, sizeof(acSock), "%s/dm_test_ipc_acl_%d.sock", acTmp,
                   (int)dm_os_getpid());
  }
#endif

  g_iIpcAclRespOk = 0;
  TEST_CHECK(DM_SUCCESS == dm_link_init());
  dm_link_conn_cb_set(test__ipc_acl_on_conn, NULL);
  TEST_CHECK(DM_SUCCESS == dm_link_request_register(0x4501u, test__ipc_acl_on_req, NULL, NULL));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.eAcl = DM_IPC_ACL_APPCONTAINER;
  stOpt.u32UnixMode = 0u;
  stOpt.bRejectRemote = 0u;
  TEST_CHECK(DM_SUCCESS == dm_link_ipc_config_set(&stOpt));
  TEST_CHECK(DM_SUCCESS == dm_link_ipc_config_get(&stGot));
  TEST_CHECK((DM_IPC_ACL_APPCONTAINER == stGot.eAcl) && (0600u == stGot.u32UnixMode) &&
             (1u == stGot.bRejectRemote));

  TEST_CHECK(DM_SUCCESS == dm_link_listen(DM_LINK_PROTO_IPC, acSock, 0u));
#if !defined(_WIN32)
  {
    struct stat stStat;
    memset(&stStat, 0, sizeof(stStat));
    TEST_CHECK(0 == lstat(acSock, &stStat));
    TEST_CHECK(S_ISSOCK(stStat.st_mode));
    TEST_CHECK(0600u == ((unsigned int)stStat.st_mode & 0777u));
  }
#endif
  TEST_CHECK(DM_SUCCESS == dm_link_dial(DM_LINK_PROTO_IPC, acSock, 0u, &s_iMark));

  test__watchdog_start(4000u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK((0 == g_iTimedOut) && (1 == g_iIpcAclRespOk));

  /* dm_link_fini 后应复位回默认 OWNER_ONLY 配置 */
  TEST_CHECK(DM_SUCCESS == dm_link_ipc_config_get(&stGot));
  TEST_CHECK((DM_IPC_ACL_OWNER_ONLY == stGot.eAcl) && (0600u == stGot.u32UnixMode) &&
             (0u == stGot.bRejectRemote));
  return;
}
#endif /* DM_ENABLE_PROTO_IPC */

static void test_wire_err_inc_public(void)
{
  dm_link_stats_st stBefore;
  dm_link_stats_st stAfter;

  TEST_CASE("link: public dm_link_wire_err_inc increments u64WireErrs");
  memset(&stBefore, 0, sizeof(stBefore));
  memset(&stAfter, 0, sizeof(stAfter));
  dm_link_stats_get(&stBefore);
  dm_link_wire_err_inc();
  dm_link_stats_get(&stAfter);
  TEST_CHECK((stBefore.u64WireErrs + 1u) == stAfter.u64WireErrs);
  return;
}

int main(void)
{
  size_t uMemBase = 0u;

#if !defined(_WIN32)
  (void)signal(SIGPIPE, SIG_IGN);
#endif
  setvbuf(stdout, NULL, _IONBF, 0);
  dm_mem_tag_init();
  uMemBase = dm_mem_tag_count();

  printf("==== link tests (Wave 1) ====\n");
  test_frame_header();
  test_route_tx_and_owner();
  test_pruned_proto_unreg();
  test_wire_err_inc_public();
#ifdef DM_ENABLE_PROTO_TCP
  test_tcp_e2e_bidir_and_hlen_ext();
#endif
#if defined(DM_ENABLE_PROTO_TCP) && defined(DM_ENABLE_PROTO_UDP) && defined(DM_ENABLE_PROTO_IPC)
  test_ipc_and_cross_proto_publish();
#endif
#ifdef DM_ENABLE_PROTO_UDP
  test_udp_limits_and_aging();
#endif
#ifdef DM_ENABLE_TLS
  test_tls_mtls_and_hot_reload();
#endif
#ifdef DM_ENABLE_SYS_SCENE
  test_sys_scene_e2e();
#endif
#if defined(DM_ENABLE_PROTO_UDP) || defined(DM_ENABLE_TLS)
  test_audit_regressions();
#endif
#ifdef DM_ENABLE_PROTO_IPC
  test_link_ipc_acl_and_roundtrip();
#endif

  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  {
    static const int s_aiCheckTags[] = {
        DM_MEM_TAG_LINK_CALLBACK, DM_MEM_TAG_LINK_CONN, DM_MEM_TAG_LINK_SESSION,
        DM_MEM_TAG_LINK_FRAME,    DM_MEM_TAG_LINK_TX,   DM_MEM_TAG_LINK_RX,
        DM_MEM_TAG_SCENARIO,
    };
    size_t uI = 0u;
    uint64 u64Live = 0u;
    for (uI = 0u; uI < ARRAY_SIZE(s_aiCheckTags); uI++)
    {
      dm_mem_tag_stat_st stS;
      memset(&stS, 0, sizeof(stS));
      dm_mem_tag_stat(s_aiCheckTags[uI], &stS);
      u64Live += stS.u64LiveBlocks;
    }
    if (0u != u64Live)
    {
      dm_mem_dump();
    }
    TEST_CHECK(0u == u64Live);
  }
  (void)uMemBase;
  TEST_CHECK(0u == dm_mem_bad_free_count());
  printf("==== %d passed, %d failed ====\n", g_iPass, g_iFail);
  return (g_iFail > 0) ? 1 : 0;
}
