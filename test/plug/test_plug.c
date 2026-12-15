/**
 ******************************************************************************
 * @file    test_plug.c
 * @brief   Wave 2 dm_plug 双方案全量测试：
 *          - 方案 A（plug.h/plug.c）：16B 复用帧 hlen>4、坏 flag 拒收、反向
 * REQ/UNSUP、NOTIFY、半包；
 *          - 方案 B（plug_client.h/c）：TCP/UDP/IPC/TLS(mTLS+错证)、单线程 poll 与 bBgThread=1
 *            4 线程并发 request + 穿插 NOTIFY + 反向 REQ 全双工。
 ******************************************************************************
 */

#include <plug.h>
#include <plug_client.h>
#include <dm.h>
#include <dm/frame.h>
#include <dm/link.h>
#ifdef DM_ENABLE_TLS
#include <dm/link_tls.h>
#endif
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

/* ============================ 方案 A 单元测试（假宿主） ============================ */
typedef struct test_fake_host
{
  uint8 au8LastTx[256];
  size_t uLastTxLen;
  int iTxCount;
  int iWireErr;
  int iGotReq;
  uint16 u16ReqOp;
  uint32 u32ReqID;
  char acReqBody[32];
  int iGotNote;
  uint16 u16NoteTopic;
  uint32 u32NoteSeq;
  char acNoteBody[32];
  dm_plug_t *pstPlug;
} test_fake_host_st;

static int test__host_send(dm_in void *pvUd, dm_in const void *pvHead, dm_in size_t uHeadLen,
                           dm_in const void *pvBody, dm_in size_t uBodyLen)
{
  test_fake_host_st *pstH = (test_fake_host_st *)pvUd;
  if ((uHeadLen + uBodyLen) <= sizeof(pstH->au8LastTx))
  {
    memcpy(pstH->au8LastTx, pvHead, uHeadLen);
    if ((uBodyLen > 0u) && (NULL != pvBody))
    {
      memcpy(pstH->au8LastTx + uHeadLen, pvBody, uBodyLen);
    }
    pstH->uLastTxLen = uHeadLen + uBodyLen;
  }
  pstH->iTxCount++;
  return 0;
}

static void test__host_wire_err(dm_io void *pvUd, dm_in int iErr)
{
  test_fake_host_st *pstH = (test_fake_host_st *)pvUd;
  pstH->iWireErr = iErr;
  return;
}

static void test__host_on_req(dm_io void *pvUd, dm_in const dm_plug_in_req_st *pstReq)
{
  test_fake_host_st *pstH = (test_fake_host_st *)pvUd;
  size_t uCopy = (pstReq->uLen < 31u) ? pstReq->uLen : 31u;

  pstH->iGotReq++;
  pstH->u16ReqOp = pstReq->u16OpID;
  pstH->u32ReqID = pstReq->u32ReqID;
  if ((uCopy > 0u) && (NULL != pstReq->pu8Data))
  {
    memcpy(pstH->acReqBody, pstReq->pu8Data, uCopy);
  }
  pstH->acReqBody[uCopy] = '\0';
  (void)dm_plug_response(pstH->pstPlug, pstReq->u32ReqID, 0, "revOK", 5u);
  return;
}

static void test__host_on_notify(dm_io void *pvUd, dm_in const dm_plug_notify_st *pstNote)
{
  test_fake_host_st *pstH = (test_fake_host_st *)pvUd;
  size_t uCopy = (pstNote->uLen < 31u) ? pstNote->uLen : 31u;

  pstH->iGotNote++;
  pstH->u16NoteTopic = pstNote->u16TopicID;
  pstH->u32NoteSeq = pstNote->u32Seq;
  if ((uCopy > 0u) && (NULL != pstNote->pu8Data))
  {
    memcpy(pstH->acNoteBody, pstNote->pu8Data, uCopy);
  }
  pstH->acNoteBody[uCopy] = '\0';
  return;
}

typedef struct test_resp_rec
{
  int iCalls;
  int iStatus;
  char acBody[32];
} test_resp_rec_st;

static void test__on_resp(dm_io void *pvUd, dm_in int iStatus, dm_in const uint8 *pu8Body,
                          dm_in size_t uLen)
{
  test_resp_rec_st *pstR = (test_resp_rec_st *)pvUd;
  size_t uCopy = (uLen < 31u) ? uLen : 31u;

  pstR->iCalls++;
  pstR->iStatus = iStatus;
  if ((uCopy > 0u) && (NULL != pu8Body))
  {
    memcpy(pstR->acBody, pu8Body, uCopy);
  }
  pstR->acBody[uCopy] = '\0';
  return;
}

static void test_tier_a_protocol(void)
{
  test_fake_host_st stH;
  dm_plug_transport_st stTr;
  dm_plug_t *pstP = NULL;
  dm_plug_req_opt_st stOpt;
  test_resp_rec_st stRec;
  uint32 u32ReqID = 0u;
  uint8 au8Wire[64];
  dm_frame_head_st stHead;
  size_t uI = 0u;

  TEST_CASE("Tier A (plug.h/c): 16B frame hlen=6 skip, 0-subhdr RESP, reverse REQ/UNSUP, NOTIFY, "
            "bad flag");

  /* 1) 未设 pfOnReq -> 收到反向 REQ 自动快回 DM_PLUG_ERR_UNSUP */
  memset(&stH, 0, sizeof(stH));
  memset(&stTr, 0, sizeof(stTr));
  stTr.pfSend = test__host_send;
  stTr.pfOnWireError = test__host_wire_err;
  stTr.pvUserdata = &stH;
  pstP = dm_plug_create(&stTr);
  TEST_CHECK(NULL != pstP);
  TEST_CHECK(DM_PLUG_OK == dm_plug_on_connected(pstP));

  memset(&stHead, 0, sizeof(stHead));
  stHead.u16Magic = (uint16)DM_FRAME_MAGIC;
  stHead.u8Ver = (uint8)DM_FRAME_VER;
  stHead.u8Hlen = (uint8)DM_FRAME_HLEN_MIN;
  stHead.u8Type = (uint8)DM_FRAME_T_REQ;
  stHead.u.stReq.u16OpID = 0x5001u;
  stHead.u.stReq.u32ReqID = 88u;
  TEST_CHECK(0 == dm_frame_put(au8Wire, &stHead));
  TEST_CHECK(DM_FRAME_HEAD == dm_plug_on_bytes(pstP, au8Wire, DM_FRAME_HEAD));
  TEST_CHECK((1 == stH.iTxCount) && (DM_FRAME_HEAD == stH.uLastTxLen));
  TEST_CHECK(0 == dm_frame_get(stH.au8LastTx, &stHead));
  TEST_CHECK((DM_FRAME_T_RESP == stHead.u8Type) &&
             (DM_PLUG_ERR_UNSUP == stHead.u.stResp.i32Status) && (88u == stHead.u.stResp.u32ReqID));
  dm_plug_destroy(pstP);

  /* 2) 全双工：request + hlen=6 RESP 逐字节半包 + 反向 REQ + NOTIFY + 坏 flag */
  memset(&stH, 0, sizeof(stH));
  memset(&stTr, 0, sizeof(stTr));
  stTr.pfSend = test__host_send;
  stTr.pfOnWireError = test__host_wire_err;
  stTr.pfOnReq = test__host_on_req;
  stTr.pfOnNotify = test__host_on_notify;
  stTr.pvUserdata = &stH;
  pstP = dm_plug_create(&stTr);
  stH.pstPlug = pstP;
  TEST_CHECK(DM_PLUG_OK == dm_plug_on_connected(pstP));

  memset(&stRec, 0, sizeof(stRec));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u16OpID = 0x1001u;
  stOpt.pvBody = "ask";
  stOpt.uBodyLen = 3u;
  stOpt.pfOnResp = test__on_resp;
  stOpt.pvUserdata = &stRec;
  TEST_CHECK(DM_PLUG_OK == dm_plug_request(pstP, &stOpt, &u32ReqID));
  TEST_CHECK(0u != u32ReqID);

  /* 构造 hlen=6（24B 含 8B 未知扩展头）RESP，按 1 字节一片喂入 */
  memset(&stHead, 0, sizeof(stHead));
  stHead.u16Magic = (uint16)DM_FRAME_MAGIC;
  stHead.u8Ver = (uint8)DM_FRAME_VER;
  stHead.u8Hlen = 6u;
  stHead.u8Type = (uint8)DM_FRAME_T_RESP;
  stHead.u.stResp.i32Status = 0;
  stHead.u.stResp.u32ReqID = u32ReqID;
  stHead.u32Len = 4u;
  TEST_CHECK(0 == dm_frame_put(au8Wire, &stHead));
  memset(au8Wire + 16, 0xCC, 8u);
  memcpy(au8Wire + 24, "ans!", 4u);
  for (uI = 0u; uI < 28u; uI++)
  {
    TEST_CHECK(1u == dm_plug_on_bytes(pstP, au8Wire + uI, 1u));
  }
  TEST_CHECK((1 == stRec.iCalls) && (0 == stRec.iStatus) && (0 == strcmp(stRec.acBody, "ans!")));

  /* 反向 REQ + 自动触发 pfOnReq 回包 revOK */
  memset(&stHead, 0, sizeof(stHead));
  stHead.u16Magic = (uint16)DM_FRAME_MAGIC;
  stHead.u8Ver = (uint8)DM_FRAME_VER;
  stHead.u8Hlen = 4u;
  stHead.u8Type = (uint8)DM_FRAME_T_REQ;
  stHead.u.stReq.u16OpID = 0x5002u;
  stHead.u.stReq.u32ReqID = 99u;
  stHead.u32Len = 3u;
  TEST_CHECK(0 == dm_frame_put(au8Wire, &stHead));
  memcpy(au8Wire + 16, "cmd", 3u);
  TEST_CHECK(19u == dm_plug_on_bytes(pstP, au8Wire, 19u));
  TEST_CHECK((1 == stH.iGotReq) && (0x5002u == stH.u16ReqOp) &&
             (0 == strcmp(stH.acReqBody, "cmd")));
  TEST_CHECK((21u == stH.uLastTxLen) && (0 == memcmp(stH.au8LastTx + 16, "revOK", 5u)));

  /* NOTIFY 帧 */
  memset(&stHead, 0, sizeof(stHead));
  stHead.u16Magic = (uint16)DM_FRAME_MAGIC;
  stHead.u8Ver = (uint8)DM_FRAME_VER;
  stHead.u8Hlen = 4u;
  stHead.u8Type = (uint8)DM_FRAME_T_NOTIFY;
  stHead.u.stNotify.u16TopicID = 0x2009u;
  stHead.u.stNotify.u32Seq = 17u;
  stHead.u32Len = 4u;
  TEST_CHECK(0 == dm_frame_put(au8Wire, &stHead));
  memcpy(au8Wire + 16, "note", 4u);
  TEST_CHECK(20u == dm_plug_on_bytes(pstP, au8Wire, 20u));
  TEST_CHECK((1 == stH.iGotNote) && (0x2009u == stH.u16NoteTopic) && (17u == stH.u32NoteSeq) &&
             (0 == strcmp(stH.acNoteBody, "note")));

  /* 3) Tier A u8Flag 透传（DM_FRAME_F_SENSITIVE=0x04）与非法 flag 拒收 */
  memset(&stRec, 0, sizeof(stRec));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u16OpID = 0x1002u;
  stOpt.pvBody = "sec";
  stOpt.uBodyLen = 3u;
  stOpt.pfOnResp = test__on_resp;
  stOpt.pvUserdata = &stRec;
  stOpt.u8Flag = (uint8)DM_FRAME_F_SENSITIVE;
  u32ReqID = 0u;
  TEST_CHECK(DM_PLUG_OK == dm_plug_request(pstP, &stOpt, &u32ReqID));
  TEST_CHECK((0u != u32ReqID) && (19u == stH.uLastTxLen));
  TEST_CHECK(0 == dm_frame_get(stH.au8LastTx, &stHead));
  TEST_CHECK((DM_FRAME_T_REQ == stHead.u8Type) && (DM_FRAME_F_SENSITIVE == stHead.u8Flag) &&
             (0x1002u == stHead.u.stReq.u16OpID));
  TEST_CHECK(DM_PLUG_OK == dm_plug_request_cancel(pstP, u32ReqID));

  stOpt.u8Flag = (uint8)DM_FRAME_F_ENCRYPT;
  TEST_CHECK(DM_PLUG_ERR_ARG == dm_plug_request(pstP, &stOpt, &u32ReqID));

  /* 坏 flag 帧必须触发 DM_PLUG_ERR_WIRE */
  au8Wire[3] = (uint8)((DM_FRAME_T_NOTIFY << 5u) | DM_FRAME_F_ENCRYPT);
  (void)dm_plug_on_bytes(pstP, au8Wire, 16u);
  TEST_CHECK(DM_PLUG_ERR_WIRE == stH.iWireErr);
  dm_plug_destroy(pstP);
  return;
}

/* ============================ 方案 B 端到端测试（独立 DM 服务端线程） ============================
 */
#define TEST_B_PORT 17521u
#define TEST_B_TLS_PORT 17522u
#define TEST_B_OP_ECHO 0x6001u
#define TEST_B_OP_SUB_AND_PUSH 0x6002u
#define TEST_B_OP_REV_TRIG 0x6003u
#define TEST_B_OP_HOLD 0x6004u
#define TEST_B_OP_FLAG_ECHO 0x6005u
#define TEST_B_OP_STOP 0x60FFu
#define TEST_B_OP_CLIENT_PING 0x6101u
#define TEST_B_TOPIC_EVT 0x6201u

#if defined(DM_ENABLE_PROTO_TCP) || defined(DM_ENABLE_PROTO_IPC)

typedef struct test_srv_cfg
{
  char acIpcPath[384];
  char acCa[384];
  char acSrvCert[384];
  char acSrvKey[384];
  dm_mutex_t stLock;
  dm_cond_t stCond;
  int iReady;
  int iInitRc;
  int iRevRespOk;
  int iHoldRx;
} test_srv_cfg_st;

static test_srv_cfg_st g_stSrv;

static int test__srv_on_echo(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, pstMsg->pu8Data,
                          pstMsg->u32Len);
}

static int test__srv_on_sub_push(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  (void)dm_link_sub(pstMsg->u64ConnID, TEST_B_TOPIC_EVT);
  (void)dm_link_publish(TEST_B_TOPIC_EVT, "push_evt", 8u);
  return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, "sub_ok", 6u);
}

static void test__srv_on_rev_resp(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  (void)pvUser;
  if ((DM_SUCCESS == pstResp->i32Status) && (5u == pstResp->u32Len) &&
      (0 == memcmp(pstResp->pu8Data, "cliOK", 5u)))
  {
    dm_mutex_lock(&g_stSrv.stLock);
    g_stSrv.iRevRespOk = 1;
    dm_mutex_unlock(&g_stSrv.stLock);
  }
  return;
}

static int test__srv_on_rev_trig(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  dm_link_req_opt_st stOpt;

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u64ConnID = pstMsg->u64ConnID;
  stOpt.u16OpID = TEST_B_OP_CLIENT_PING;
  stOpt.pvData = "srvAsk";
  stOpt.u32Len = 6u;
  stOpt.pfOnResp = test__srv_on_rev_resp;
  (void)dm_link_request(&stOpt);
  return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, "trig_ok", 7u);
}

static int test__srv_on_hold(dm_in void *pvArg)
{
  (void)pvArg;
  dm_mutex_lock(&g_stSrv.stLock);
  g_stSrv.iHoldRx++;
  dm_cond_signal(&g_stSrv.stCond);
  dm_mutex_unlock(&g_stSrv.stLock);
  /* 故意不回响应，让客户端 4 个业务线程全部阻塞在 uv_cond_wait 中，随后由 close 唤醒 */
  return DM_SUCCESS;
}

static int test__srv_on_flag_echo(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  uint8 au8Out[8];
  uint32 u32Len = 1u;

  au8Out[0] = pstMsg->u8Flag;
  if ((NULL != pstMsg->pu8Data) && (pstMsg->u32Len > 0u))
  {
    au8Out[1] = pstMsg->pu8Data[0];
    au8Out[2] = pstMsg->pu8Data[pstMsg->u32Len - 1u];
    u32Len = 3u;
  }
  return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, au8Out, u32Len);
}

static int test__srv_on_stop(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  (void)dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, NULL, 0u);
  dm_link_fini();
  return DM_SUCCESS;
}

static void test__srv_thread(dm_io void *pvArg)
{
  int iRc = DM_SUCCESS;
  (void)pvArg;

  iRc = dm_link_init();
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_link_request_register(TEST_B_OP_ECHO, test__srv_on_echo, NULL, NULL);
  }
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_link_request_register(TEST_B_OP_SUB_AND_PUSH, test__srv_on_sub_push, NULL, NULL);
  }
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_link_request_register(TEST_B_OP_REV_TRIG, test__srv_on_rev_trig, NULL, NULL);
  }
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_link_request_register(TEST_B_OP_STOP, test__srv_on_stop, NULL, NULL);
  }
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_link_request_register(TEST_B_OP_HOLD, test__srv_on_hold, NULL, NULL);
  }
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_link_request_register(TEST_B_OP_FLAG_ECHO, test__srv_on_flag_echo, NULL, NULL);
  }
#ifdef DM_ENABLE_PROTO_TCP
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_link_listen(DM_LINK_PROTO_TCP, "127.0.0.1", TEST_B_PORT);
  }
#endif
#ifdef DM_ENABLE_PROTO_UDP
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_link_listen(DM_LINK_PROTO_UDP, "127.0.0.1", TEST_B_PORT);
  }
#endif
#ifdef DM_ENABLE_PROTO_IPC
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_link_listen(DM_LINK_PROTO_IPC, g_stSrv.acIpcPath, 0u);
  }
#endif
#ifdef DM_ENABLE_TLS
  if (DM_SUCCESS == iRc)
  {
    dm_link_tls_opt_st stTls;
    memset(&stTls, 0, sizeof(stTls));
    stTls.pcCaPem = g_stSrv.acCa;
    stTls.pcCertPem = g_stSrv.acSrvCert;
    stTls.pcKeyPem = g_stSrv.acSrvKey;
    stTls.bVerifyPeer = 1u;
    iRc = dm_link_tls_config_set(&stTls);
    if (DM_SUCCESS == iRc)
    {
      iRc = dm_link_listen(DM_LINK_PROTO_TLS, "127.0.0.1", TEST_B_TLS_PORT);
    }
  }
#endif

  dm_mutex_lock(&g_stSrv.stLock);
  g_stSrv.iInitRc = iRc;
  g_stSrv.iReady = 1;
  dm_cond_signal(&g_stSrv.stCond);
  dm_mutex_unlock(&g_stSrv.stLock);

  if (DM_SUCCESS == iRc)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  else
  {
    dm_link_fini();
  }
  return;
}

typedef struct test_bg_state
{
  dm_plug_client_t *pstCli;
  dm_mutex_t stLock;
  int iNotifyCount;
  int iRevReqCount;
  int iWorkerOk;
  int iWorkerFail;
} test_bg_state_st;

static void test__bg_on_notify(dm_io void *pvUser, dm_in const dm_plug_notify_st *pstNote)
{
  test_bg_state_st *pstSt = (test_bg_state_st *)pvUser;
  if ((TEST_B_TOPIC_EVT == pstNote->u16TopicID) && (8u == pstNote->uLen) &&
      (0 == memcmp(pstNote->pu8Data, "push_evt", 8u)))
  {
    dm_mutex_lock(&pstSt->stLock);
    pstSt->iNotifyCount++;
    dm_mutex_unlock(&pstSt->stLock);
  }
  return;
}

static void test__bg_on_req(dm_io void *pvUser, dm_in const dm_plug_in_req_st *pstReq)
{
  test_bg_state_st *pstSt = (test_bg_state_st *)pvUser;
  if ((TEST_B_OP_CLIENT_PING == pstReq->u16OpID) && (6u == pstReq->uLen) &&
      (0 == memcmp(pstReq->pu8Data, "srvAsk", 6u)))
  {
    dm_mutex_lock(&pstSt->stLock);
    pstSt->iRevReqCount++;
    dm_mutex_unlock(&pstSt->stLock);
    /* IO 线程内零锁直发反向响应 */
    (void)dm_plug_client_response(pstSt->pstCli, pstReq->u32ReqID, 0, "cliOK", 5u);
  }
  return;
}

typedef struct test_worker_arg
{
  test_bg_state_st *pstSt;
  int iTid;
} test_worker_arg_st;

static void test__bg_worker(dm_io void *pvArg)
{
  test_worker_arg_st *pstArg = (test_worker_arg_st *)pvArg;
  int i = 0;

  for (i = 0; i < 10; i++)
  {
    char acMsg[32];
    dm_plug_req_st stReq;
    dm_plug_resp_st stResp;
    int iRc = 0;

    (void)snprintf(acMsg, sizeof(acMsg), "t%d_seq%d", pstArg->iTid, i);
    memset(&stReq, 0, sizeof(stReq));
    stReq.u16OpID = TEST_B_OP_ECHO;
    stReq.pvReq = acMsg;
    stReq.uReqLen = strlen(acMsg);
    stReq.u32TimeoutMs = 3000u;
    memset(&stResp, 0, sizeof(stResp));
    iRc = dm_plug_client_request(pstArg->pstSt->pstCli, &stReq, &stResp);
    dm_mutex_lock(&pstArg->pstSt->stLock);
    if ((DM_PLUG_OK == iRc) && (0 == stResp.iStatus) && (strlen(acMsg) == stResp.uLen) &&
        (0 == memcmp(stResp.pu8Body, acMsg, stResp.uLen)))
    {
      pstArg->pstSt->iWorkerOk++;
    }
    else
    {
      pstArg->pstSt->iWorkerFail++;
    }
    dm_mutex_unlock(&pstArg->pstSt->stLock);
    dm_plug_resp_free(&stResp);
  }
  return;
}

static int test__mkdir_one(dm_in const char *pcDir)
{
  dm_fs_st stFs;
  int iMkRc = 0;

  memset(&stFs, 0, sizeof(stFs));
  iMkRc = dm_fs_mkdir(NULL, &stFs, pcDir, 0700, NULL);
  dm_fs_req_cleanup(&stFs);
  return ((0 == iMkRc) || (DM_EEXIST == iMkRc)) ? 0 : -1;
}

static void test__rmdir_rf(dm_in const char *pcDir)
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

#ifdef DM_ENABLE_TLS
static int test__gen_tls_certs(dm_in const char *pcDir)
{
  char acExt[384];
  char acCmd[2048];
  FILE *fp = NULL;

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
                 "  -days 1 -subj \"/CN=DM-Plug-CA\" >nul 2>&1 && "
                 "openssl req -newkey rsa:2048 -nodes -keyout srv.key -out srv.csr "
                 "  -subj \"/CN=localhost\" >nul 2>&1 && "
                 "openssl x509 -req -in srv.csr -CA ca.pem -CAkey ca.key "
                 "  -CAcreateserial -out srv.pem -days 1 -extfile ext.cnf >nul 2>&1 && "
                 "openssl req -newkey rsa:2048 -nodes -keyout cli.key -out cli.csr "
                 "  -subj \"/CN=plug-cli\" >nul 2>&1 && "
                 "openssl x509 -req -in cli.csr -CA ca.pem -CAkey ca.key "
                 "  -CAcreateserial -out cli.pem -days 1 >nul 2>&1 && "
                 "openssl req -x509 -newkey rsa:2048 -nodes -keyout bad.key -out bad.pem "
                 "  -days 1 -subj \"/CN=evil\" >nul 2>&1",
                 pcDir);
#else
  (void)snprintf(acCmd, sizeof(acCmd),
                 "cd '%s' && "
                 "openssl req -x509 -newkey rsa:2048 -nodes -keyout ca.key -out ca.pem "
                 "  -days 1 -subj '/CN=DM-Plug-CA' >/dev/null 2>&1 && "
                 "openssl req -newkey rsa:2048 -nodes -keyout srv.key -out srv.csr "
                 "  -subj '/CN=localhost' >/dev/null 2>&1 && "
                 "openssl x509 -req -in srv.csr -CA ca.pem -CAkey ca.key "
                 "  -CAcreateserial -out srv.pem -days 1 -extfile ext.cnf >/dev/null 2>&1 && "
                 "openssl req -newkey rsa:2048 -nodes -keyout cli.key -out cli.csr "
                 "  -subj '/CN=plug-cli' >/dev/null 2>&1 && "
                 "openssl x509 -req -in cli.csr -CA ca.pem -CAkey ca.key "
                 "  -CAcreateserial -out cli.pem -days 1 >/dev/null 2>&1 && "
                 "openssl req -x509 -newkey rsa:2048 -nodes -keyout bad.key -out bad.pem "
                 "  -days 1 -subj '/CN=evil' >/dev/null 2>&1",
                 pcDir);
#endif
  return (0 == system(acCmd)) ? 0 : -1;
}
#endif

static void test__bg_hold_worker(dm_io void *pvArg)
{
  test_worker_arg_st *pstA = (test_worker_arg_st *)pvArg;
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  int iRc = DM_PLUG_OK;

  memset(&stReq, 0, sizeof(stReq));
  stReq.u16OpID = TEST_B_OP_HOLD;
  stReq.u32TimeoutMs = 5000u;
  memset(&stResp, 0, sizeof(stResp));
  iRc = dm_plug_client_request(pstA->pstSt->pstCli, &stReq, &stResp);
  dm_plug_resp_free(&stResp);

  dm_mutex_lock(&pstA->pstSt->stLock);
  if (DM_PLUG_ERR_NOT_CON == iRc)
  {
    pstA->pstSt->iWorkerOk++;
  }
  else
  {
    pstA->pstSt->iWorkerFail++;
  }
  dm_mutex_unlock(&pstA->pstSt->stLock);
  return;
}

static void test__echo_one_proto(dm_in uint16 u16Proto, dm_in const char *pcHost,
                                 dm_in uint16 u16Port, dm_in const dm_plug_tls_opt_st *pstTls,
                                 dm_in const char *pcPayload)
{
  dm_plug_client_opt_st stOpt;
  dm_plug_client_t *pstCli = NULL;
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  int iErr = 0;

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u16Proto = u16Proto;
  stOpt.pcHost = pcHost;
  stOpt.u16Port = u16Port;
  stOpt.bBgThread = 0;
  stOpt.pstTls = pstTls;
  pstCli = dm_plug_client_open(&stOpt, &iErr);
  TEST_CHECK((NULL != pstCli) && (DM_PLUG_OK == iErr));
  if (NULL != pstCli)
  {
    memset(&stReq, 0, sizeof(stReq));
    stReq.u16OpID = TEST_B_OP_ECHO;
    stReq.pvReq = pcPayload;
    stReq.uReqLen = strlen(pcPayload);
    memset(&stResp, 0, sizeof(stResp));
    TEST_CHECK(DM_PLUG_OK == dm_plug_client_request(pstCli, &stReq, &stResp));
    TEST_CHECK((0 == stResp.iStatus) && (strlen(pcPayload) == stResp.uLen) &&
               (0 == memcmp(stResp.pu8Body, pcPayload, stResp.uLen)));
    dm_plug_resp_free(&stResp);
    dm_plug_client_close(pstCli);
  }
  return;
}

static void test__flag_one_proto(dm_in uint16 u16Proto, dm_in const char *pcHost,
                                 dm_in uint16 u16Port, dm_in int bLarge)
{
  dm_plug_client_opt_st stOpt;
  dm_plug_client_t *pstCli = NULL;
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  int iErr = 0;

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u16Proto = u16Proto;
  stOpt.pcHost = pcHost;
  stOpt.u16Port = u16Port;
  stOpt.bBgThread = 0;
  pstCli = dm_plug_client_open(&stOpt, &iErr);
  TEST_CHECK((NULL != pstCli) && (DM_PLUG_OK == iErr));
  if (NULL != pstCli)
  {
    /* 1) 默认 u8Flag == 0 */
    memset(&stReq, 0, sizeof(stReq));
    stReq.u16OpID = TEST_B_OP_FLAG_ECHO;
    stReq.pvReq = "plain_msg";
    stReq.uReqLen = 9u;
    memset(&stResp, 0, sizeof(stResp));
    TEST_CHECK(DM_PLUG_OK == dm_plug_client_request(pstCli, &stReq, &stResp));
    TEST_CHECK((0 == stResp.iStatus) && (3u == stResp.uLen) && (0u == stResp.pu8Body[0]) &&
               ('p' == stResp.pu8Body[1]) && ('g' == stResp.pu8Body[2]));
    dm_plug_resp_free(&stResp);

    /* 2) 敏感帧 u8Flag == DM_FRAME_F_SENSITIVE(0x04)（小包栈路径） */
    memset(&stReq, 0, sizeof(stReq));
    stReq.u16OpID = TEST_B_OP_FLAG_ECHO;
    stReq.pvReq = "secret_api_key";
    stReq.uReqLen = 14u;
    stReq.u8Flag = (uint8)DM_FRAME_F_SENSITIVE;
    memset(&stResp, 0, sizeof(stResp));
    TEST_CHECK(DM_PLUG_OK == dm_plug_client_request(pstCli, &stReq, &stResp));
    TEST_CHECK((0 == stResp.iStatus) && (3u == stResp.uLen) &&
               ((uint8)DM_FRAME_F_SENSITIVE == stResp.pu8Body[0]) && ('s' == stResp.pu8Body[1]) &&
               ('y' == stResp.pu8Body[2]));
    dm_plug_resp_free(&stResp);

    /* 3) 大包敏感帧（> 4096B 堆路径，覆盖异步写完成回调擦零与释放） */
    if (0 != bLarge)
    {
      uint8 au8Big[5000];
      memset(au8Big, 'K', sizeof(au8Big));
      au8Big[0] = 'A';
      au8Big[sizeof(au8Big) - 1u] = 'Z';
      memset(&stReq, 0, sizeof(stReq));
      stReq.u16OpID = TEST_B_OP_FLAG_ECHO;
      stReq.pvReq = au8Big;
      stReq.uReqLen = sizeof(au8Big);
      stReq.u8Flag = (uint8)DM_FRAME_F_SENSITIVE;
      memset(&stResp, 0, sizeof(stResp));
      TEST_CHECK(DM_PLUG_OK == dm_plug_client_request(pstCli, &stReq, &stResp));
      TEST_CHECK((0 == stResp.iStatus) && (3u == stResp.uLen) &&
                 ((uint8)DM_FRAME_F_SENSITIVE == stResp.pu8Body[0]) && ('A' == stResp.pu8Body[1]) &&
                 ('Z' == stResp.pu8Body[2]));
      dm_plug_resp_free(&stResp);
    }

    /* 4) 非法 flag 必须在客户端入口直接拒收 */
    memset(&stReq, 0, sizeof(stReq));
    stReq.u16OpID = TEST_B_OP_FLAG_ECHO;
    stReq.u8Flag = (uint8)DM_FRAME_F_ENCRYPT;
    memset(&stResp, 0, sizeof(stResp));
    TEST_CHECK(DM_PLUG_ERR_ARG == dm_plug_client_request(pstCli, &stReq, &stResp));
    dm_plug_resp_free(&stResp);

    dm_plug_client_close(pstCli);
  }
  return;
}

#ifdef DM_ENABLE_TLS
#if defined(_WIN32)
extern void dm__tls_win_lock_ensure(void);
#endif
#define TEST_TLS_CONC_THREADS 8u
#define TEST_TLS_CONC_REQS 5u

typedef struct test_tls_conc_ctx
{
  dm_barrier_t *pstBarrier;
  const char *pcCa;
  const char *pcCert;
  const char *pcKey;
  uint32 u32Tid;
  int iOk;
  int iFail;
} test_tls_conc_ctx_st;

static void test__tls_conc_worker(void *pvArg)
{
  test_tls_conc_ctx_st *pstCtx = (test_tls_conc_ctx_st *)pvArg;
  dm_plug_client_opt_st stOpt;
  dm_plug_tls_opt_st stTls;
  dm_plug_client_t *pstCli = NULL;
  int iErr = 0;
  uint32 u32I = 0u;

  (void)dm_barrier_wait(pstCtx->pstBarrier);
#if defined(_WIN32)
  /* 验证重复并发调用 dm__tls_win_lock_ensure() 幂等安全 */
  dm__tls_win_lock_ensure();
#endif

  memset(&stTls, 0, sizeof(stTls));
  stTls.pcCaPem = pstCtx->pcCa;
  stTls.pcCertPem = pstCtx->pcCert;
  stTls.pcKeyPem = pstCtx->pcKey;
  stTls.pcServerName = "localhost";
  stTls.bVerifyPeer = 1u;

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u16Proto = DM_PLUG_PROTO_TLS;
  stOpt.pcHost = "127.0.0.1";
  stOpt.u16Port = TEST_B_TLS_PORT;
  stOpt.pstTls = &stTls;
  stOpt.bBgThread = 1;

  pstCli = dm_plug_client_open(&stOpt, &iErr);
  if ((NULL == pstCli) || (DM_PLUG_OK != iErr))
  {
    pstCtx->iFail++;
    return;
  }
  for (u32I = 0u; u32I < TEST_TLS_CONC_REQS; u32I++)
  {
    char acMsg[32];
    dm_plug_req_st stReq;
    dm_plug_resp_st stResp;
    int iLen =
        snprintf(acMsg, sizeof(acMsg), "mtls_%u_%u", (unsigned)pstCtx->u32Tid, (unsigned)u32I);

    memset(&stReq, 0, sizeof(stReq));
    stReq.u16OpID = TEST_B_OP_ECHO;
    stReq.pvReq = acMsg;
    stReq.uReqLen = (uint32)iLen;
    stReq.u32TimeoutMs = 5000u;
    memset(&stResp, 0, sizeof(stResp));
    if ((DM_PLUG_OK == dm_plug_client_request(pstCli, &stReq, &stResp)) && (0 == stResp.iStatus) &&
        ((uint32)iLen == stResp.uLen) && (0 == memcmp(stResp.pu8Body, acMsg, (size_t)iLen)))
    {
      pstCtx->iOk++;
    }
    else
    {
      pstCtx->iFail++;
    }
    dm_plug_resp_free(&stResp);
  }
  dm_plug_client_close(pstCli);
  return;
}

static void test__tls_concurrent_stress(dm_in const char *pcCa, dm_in const char *pcCert,
                                        dm_in const char *pcKey)
{
  dm_barrier_t stBarrier;
  dm_thread_t astThreads[TEST_TLS_CONC_THREADS];
  test_tls_conc_ctx_st astCtx[TEST_TLS_CONC_THREADS];
  uint32 u32I = 0u;
  int iTotalOk = 0;
  int iTotalFail = 0;

  TEST_CASE("TLS concurrent stress: 8-thread barrier mTLS open/request/close (mbedTLS lock)");
  TEST_CHECK(0 == dm_barrier_init(&stBarrier, TEST_TLS_CONC_THREADS));
  memset(astCtx, 0, sizeof(astCtx));
  for (u32I = 0u; u32I < TEST_TLS_CONC_THREADS; u32I++)
  {
    astCtx[u32I].pstBarrier = &stBarrier;
    astCtx[u32I].pcCa = pcCa;
    astCtx[u32I].pcCert = pcCert;
    astCtx[u32I].pcKey = pcKey;
    astCtx[u32I].u32Tid = u32I;
    TEST_CHECK(0 == dm_thread_create(&astThreads[u32I], test__tls_conc_worker, &astCtx[u32I]));
  }
  for (u32I = 0u; u32I < TEST_TLS_CONC_THREADS; u32I++)
  {
    (void)dm_thread_join(&astThreads[u32I]);
    iTotalOk += astCtx[u32I].iOk;
    iTotalFail += astCtx[u32I].iFail;
  }
  dm_barrier_destroy(&stBarrier);
  TEST_CHECK(((int)(TEST_TLS_CONC_THREADS * TEST_TLS_CONC_REQS) == iTotalOk) && (0 == iTotalFail));
  return;
}
#endif

static void test_tier_b_four_protos_and_bg_thread(void)
{
  char acTmp[256] = {0};
  char acDir[320] = {0};
#ifdef DM_ENABLE_TLS
  char acCliCert[384] = {0};
  char acCliKey[384] = {0};
  char acBadCert[384] = {0};
  char acBadKey[384] = {0};
#endif
  size_t uTmpLen = sizeof(acTmp);
  dm_thread_t stSrvTh;
  dm_plug_client_opt_st stOpt;
  dm_plug_client_t *pstCli = NULL;
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  test_bg_state_st stBg;
  int iErr = 0;

  TEST_CASE(
      "Tier B (dm_plug_full): TCP/UDP/IPC/TLS(mTLS+bad-cert) + bBgThread=1 4-thread+NOTIFY+revREQ");
  TEST_CHECK(0 == dm_os_tmpdir(acTmp, &uTmpLen));
  (void)snprintf(acDir, sizeof(acDir), "%s/dm_plug_test_%d", acTmp, (int)dm_os_getpid());
  memset(&g_stSrv, 0, sizeof(g_stSrv));
  TEST_CHECK(0 == test__mkdir_one(acDir));
#if defined(_WIN32)
  (void)snprintf(g_stSrv.acIpcPath, sizeof(g_stSrv.acIpcPath), "\\\\.\\pipe\\dm_plug_test_%d",
                 (int)dm_os_getpid());
#else
  (void)snprintf(g_stSrv.acIpcPath, sizeof(g_stSrv.acIpcPath), "%s/dm.sock", acDir);
#endif
#ifdef DM_ENABLE_TLS
  (void)snprintf(g_stSrv.acCa, sizeof(g_stSrv.acCa), "%s/ca.pem", acDir);
  (void)snprintf(g_stSrv.acSrvCert, sizeof(g_stSrv.acSrvCert), "%s/srv.pem", acDir);
  (void)snprintf(g_stSrv.acSrvKey, sizeof(g_stSrv.acSrvKey), "%s/srv.key", acDir);
  (void)snprintf(acCliCert, sizeof(acCliCert), "%s/cli.pem", acDir);
  (void)snprintf(acCliKey, sizeof(acCliKey), "%s/cli.key", acDir);
  (void)snprintf(acBadCert, sizeof(acBadCert), "%s/bad.pem", acDir);
  (void)snprintf(acBadKey, sizeof(acBadKey), "%s/bad.key", acDir);
  TEST_CHECK(0 == test__gen_tls_certs(acDir));
#endif

  (void)dm_mutex_init(&g_stSrv.stLock);
  (void)dm_cond_init(&g_stSrv.stCond);
  TEST_CHECK(0 == dm_thread_create(&stSrvTh, test__srv_thread, NULL));
  dm_mutex_lock(&g_stSrv.stLock);
  while (0 == g_stSrv.iReady)
  {
    dm_cond_wait(&g_stSrv.stCond, &g_stSrv.stLock);
  }
  dm_mutex_unlock(&g_stSrv.stLock);
  TEST_CHECK(DM_SUCCESS == g_stSrv.iInitRc);

  /* 1) 单线程模式四协议验证：TCP / UDP / IPC / TLS(mTLS + 错证拒收) */
#ifdef DM_ENABLE_PROTO_TCP
  test__echo_one_proto(DM_PLUG_PROTO_TCP, "127.0.0.1", TEST_B_PORT, NULL, "hello_tcp");
#endif
#ifdef DM_ENABLE_PROTO_UDP
  test__echo_one_proto(DM_PLUG_PROTO_UDP, "127.0.0.1", TEST_B_PORT, NULL, "hello_udp");
#endif
#ifdef DM_ENABLE_PROTO_IPC
  test__echo_one_proto(DM_PLUG_PROTO_IPC, g_stSrv.acIpcPath, 0u, NULL, "hello_ipc");
#endif
  /* 1.5) u8Flag 真实线缆透传验证（IPC + TCP 含 >4KB 堆路径 + UDP） */
#ifdef DM_ENABLE_PROTO_IPC
  test__flag_one_proto(DM_PLUG_PROTO_IPC, g_stSrv.acIpcPath, 0u, 1);
#endif
#ifdef DM_ENABLE_PROTO_TCP
  test__flag_one_proto(DM_PLUG_PROTO_TCP, "127.0.0.1", TEST_B_PORT, 1);
#endif
#ifdef DM_ENABLE_PROTO_UDP
  test__flag_one_proto(DM_PLUG_PROTO_UDP, "127.0.0.1", TEST_B_PORT, 0);
#endif
#ifdef DM_ENABLE_TLS
  {
    dm_plug_tls_opt_st stTls;
    memset(&stTls, 0, sizeof(stTls));
    stTls.pcCaPem = g_stSrv.acCa;
    stTls.pcCertPem = acCliCert;
    stTls.pcKeyPem = acCliKey;
    stTls.pcServerName = "localhost";
    stTls.bVerifyPeer = 1u;
    test__echo_one_proto(DM_PLUG_PROTO_TLS, "127.0.0.1", TEST_B_TLS_PORT, &stTls, "hello_mtls");

    /* 伪造客户端证书连 mTLS 服务端：握手必须失败 */
    stTls.pcCertPem = acBadCert;
    stTls.pcKeyPem = acBadKey;
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.u16Proto = DM_PLUG_PROTO_TLS;
    stOpt.pcHost = "127.0.0.1";
    stOpt.u16Port = TEST_B_TLS_PORT;
    stOpt.pstTls = &stTls;
    pstCli = dm_plug_client_open(&stOpt, &iErr);
    if (NULL != pstCli)
    {
      /* TLS 1.3 客户端握手完成时服务端证书告警可能在首个读/请求时抵达，测一次请求必失败 */
      memset(&stReq, 0, sizeof(stReq));
      stReq.u16OpID = TEST_B_OP_ECHO;
      stReq.pvReq = "x";
      stReq.uReqLen = 1u;
      stReq.u32TimeoutMs = 1500u;
      memset(&stResp, 0, sizeof(stResp));
      TEST_CHECK(DM_PLUG_OK != dm_plug_client_request(pstCli, &stReq, &stResp));
      dm_plug_resp_free(&stResp);
      dm_plug_client_close(pstCli);
    }
    else
    {
      TEST_CHECK(DM_PLUG_OK != iErr);
    }

    test__tls_concurrent_stress(g_stSrv.acCa, acCliCert, acCliKey);
  }
#endif

  /* 2) bBgThread=1：4 业务线程并发 40 次 request + 穿插 NOTIFY + 反向 REQ/response */
  memset(&stBg, 0, sizeof(stBg));
  (void)dm_mutex_init(&stBg.stLock);
  memset(&stOpt, 0, sizeof(stOpt));
#ifdef DM_ENABLE_PROTO_TCP
  stOpt.u16Proto = DM_PLUG_PROTO_TCP;
  stOpt.pcHost = "127.0.0.1";
  stOpt.u16Port = TEST_B_PORT;
#else
  stOpt.u16Proto = DM_PLUG_PROTO_IPC;
  stOpt.pcHost = g_stSrv.acIpcPath;
  stOpt.u16Port = 0u;
#endif
  stOpt.bBgThread = 1;
  stOpt.pfOnNotify = test__bg_on_notify;
  stOpt.pfOnReq = test__bg_on_req;
  stOpt.pvUser = &stBg;
  pstCli = dm_plug_client_open(&stOpt, &iErr);
  TEST_CHECK((NULL != pstCli) && (DM_PLUG_OK == iErr));
  if (NULL != pstCli)
  {
    dm_thread_t astW[4];
    test_worker_arg_st astArg[4];
    int iW = 0;

    stBg.pstCli = pstCli;
    /* 订阅并触发穿插推送 */
    memset(&stReq, 0, sizeof(stReq));
    stReq.u16OpID = TEST_B_OP_SUB_AND_PUSH;
    memset(&stResp, 0, sizeof(stResp));
    TEST_CHECK(DM_PLUG_OK == dm_plug_client_request(pstCli, &stReq, &stResp));
    TEST_CHECK((0 == stResp.iStatus) && (6u == stResp.uLen));
    dm_plug_resp_free(&stResp);

    /* 后台线程模式下也验证 DM_FRAME_F_SENSITIVE 透传 */
    memset(&stReq, 0, sizeof(stReq));
    stReq.u16OpID = TEST_B_OP_FLAG_ECHO;
    stReq.pvReq = "bg_secret";
    stReq.uReqLen = 9u;
    stReq.u8Flag = (uint8)DM_FRAME_F_SENSITIVE;
    memset(&stResp, 0, sizeof(stResp));
    TEST_CHECK(DM_PLUG_OK == dm_plug_client_request(pstCli, &stReq, &stResp));
    TEST_CHECK((0 == stResp.iStatus) && (3u == stResp.uLen) &&
               ((uint8)DM_FRAME_F_SENSITIVE == stResp.pu8Body[0]) && ('b' == stResp.pu8Body[1]) &&
               ('t' == stResp.pu8Body[2]));
    dm_plug_resp_free(&stResp);

    /* 触发服务端发反向 REQ */
    memset(&stReq, 0, sizeof(stReq));
    stReq.u16OpID = TEST_B_OP_REV_TRIG;
    memset(&stResp, 0, sizeof(stResp));
    TEST_CHECK(DM_PLUG_OK == dm_plug_client_request(pstCli, &stReq, &stResp));
    dm_plug_resp_free(&stResp);

    /* 4 线程并发 40 次同步 request */
    for (iW = 0; iW < 4; iW++)
    {
      astArg[iW].pstSt = &stBg;
      astArg[iW].iTid = iW;
      TEST_CHECK(0 == dm_thread_create(&astW[iW], test__bg_worker, &astArg[iW]));
    }
    for (iW = 0; iW < 4; iW++)
    {
      (void)dm_thread_join(&astW[iW]);
    }
    TEST_CHECK((40 == stBg.iWorkerOk) && (0 == stBg.iWorkerFail));
    TEST_CHECK(stBg.iNotifyCount >= 1);
    TEST_CHECK(1 == stBg.iRevReqCount);

    /* 停掉 DM 服务端线程前，先做 P0-3 确定性 4 线程在途 request + close 竞态验证与 P2-1/P2-4 负测
     */
    {
      dm_plug_client_t *pstRaceCli = dm_plug_client_open(&stOpt, &iErr);
      TEST_CHECK((NULL != pstRaceCli) && (DM_PLUG_OK == iErr));
      if (NULL != pstRaceCli)
      {
        test_bg_state_st stRace;
        dm_thread_t astR[4];
        test_worker_arg_st astRArg[4];
        int iR = 0;

        dm_mutex_lock(&g_stSrv.stLock);
        g_stSrv.iHoldRx = 0;
        dm_mutex_unlock(&g_stSrv.stLock);

        memset(&stRace, 0, sizeof(stRace));
        (void)dm_mutex_init(&stRace.stLock);
        stRace.pstCli = pstRaceCli;
        for (iR = 0; iR < 4; iR++)
        {
          astRArg[iR].pstSt = &stRace;
          astRArg[iR].iTid = iR;
          TEST_CHECK(0 == dm_thread_create(&astR[iR], test__bg_hold_worker, &astRArg[iR]));
        }
        /* 等服务端确切收到全部 4 条 HOLD 请求，保证 4 业务线程全部在 uv_cond_wait(u32Waiters==4) 内
         */
        dm_mutex_lock(&g_stSrv.stLock);
        while (g_stSrv.iHoldRx < 4)
        {
          dm_cond_wait(&g_stSrv.stCond, &g_stSrv.stLock);
        }
        dm_mutex_unlock(&g_stSrv.stLock);

        dm_plug_client_close(pstRaceCli);
        for (iR = 0; iR < 4; iR++)
        {
          (void)dm_thread_join(&astR[iR]);
        }
        TEST_CHECK((4 == stRace.iWorkerOk) && (0 == stRace.iWorkerFail));
        dm_mutex_destroy(&stRace.stLock);
      }
    }
#ifdef DM_ENABLE_TLS
    {
      dm_plug_client_opt_st stBadOpt;
      dm_plug_tls_opt_st stBadTls;
      char acLongSni[260];

      memset(&stBadOpt, 0, sizeof(stBadOpt));
      memset(&stBadTls, 0, sizeof(stBadTls));
      stBadOpt.u16Proto = DM_PLUG_PROTO_TLS;
      stBadOpt.pcHost = "127.0.0.1";
      stBadOpt.u16Port = TEST_B_TLS_PORT;
      stBadTls.pcCertPem = acCliCert;
      stBadTls.pcKeyPem = NULL;
      stBadOpt.pstTls = &stBadTls;
      TEST_CHECK(NULL == dm_plug_client_open(&stBadOpt, &iErr));
      TEST_CHECK(DM_PLUG_ERR_ARG == iErr);

      memset(&stBadTls, 0, sizeof(stBadTls));
      memset(acLongSni, 'x', 255u);
      acLongSni[255] = '\0';
      stBadTls.bVerifyPeer = 0u;
      stBadTls.pcServerName = acLongSni;
      stBadOpt.pstTls = &stBadTls;
      TEST_CHECK(NULL == dm_plug_client_open(&stBadOpt, &iErr));
      TEST_CHECK(DM_PLUG_ERR_ARG == iErr);
    }
#endif

    /* 停掉 DM 服务端线程 */
    memset(&stReq, 0, sizeof(stReq));
    stReq.u16OpID = TEST_B_OP_STOP;
    memset(&stResp, 0, sizeof(stResp));
    (void)dm_plug_client_request(pstCli, &stReq, &stResp);
    dm_plug_resp_free(&stResp);
    dm_plug_client_close(pstCli);
  }
  dm_mutex_destroy(&stBg.stLock);

  (void)dm_thread_join(&stSrvTh);
  TEST_CHECK(1 == g_stSrv.iRevRespOk);
  dm_cond_destroy(&g_stSrv.stCond);
  dm_mutex_destroy(&g_stSrv.stLock);

  test__rmdir_rf(acDir);
  return;
}
#endif /* DM_ENABLE_PROTO_TCP || DM_ENABLE_PROTO_IPC */

/* ==================== P1-4 回归：UDP 杂散包与畸形包过滤 ==================== */

typedef struct test_udp_fuzz_srv
{
  dm_loop_st stLoop;
  dm_udp_st stMainUdp;
  dm_udp_st stStrayUdp;
  dm_mutex_t stLock;
  dm_cond_t stCond;
  int iReady;
  uint8 au8Buf[256];
} test_udp_fuzz_srv_st;

static test_udp_fuzz_srv_st g_stUdpFuzz;

static void test__udp_fuzz_alloc(dm_in dm_handle_st *pstH, dm_in size_t uSug,
                                 dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  pstB->base = (char *)g_stUdpFuzz.au8Buf;
  pstB->len = sizeof(g_stUdpFuzz.au8Buf);
  return;
}

static void test__udp_fuzz_recv(dm_in dm_udp_st *pstH, dm_in ssize_t iNRead,
                                dm_in const dm_buf_st *pstB, dm_in const struct sockaddr *pstAddr,
                                dm_in unsigned uiFlags)
{
  dm_frame_head_st stReqH;
  dm_frame_head_st stRespH;
  uint8 au8Junk3[3] = {0x01u, 0x02u, 0x03u};
  uint8 au8BadMagic[16];
  uint8 au8Valid[32];
  dm_buf_st stBuf;

  (void)pstH;
  (void)uiFlags;
  if ((iNRead < (ssize_t)DM_FRAME_HEAD) || (NULL == pstAddr))
  {
    return;
  }
  if (0 != dm_frame_get((const uint8 *)pstB->base, &stReqH))
  {
    return;
  }

  /* 1) 先用完全不同的本地端口发一条合法格式杂散包（必须被对端地址校验丢弃） */
  memset(&stRespH, 0, sizeof(stRespH));
  stRespH.u16Magic = (uint16)DM_FRAME_MAGIC;
  stRespH.u8Ver = (uint8)DM_FRAME_VER;
  stRespH.u8Hlen = 4u;
  stRespH.u8Type = (uint8)DM_FRAME_T_RESP;
  stRespH.u.stResp.i32Status = -999;
  stRespH.u.stResp.u32ReqID = stReqH.u.stReq.u32ReqID;
  stRespH.u32Len = 5u;
  (void)dm_frame_put(au8Valid, &stRespH);
  memcpy(au8Valid + DM_FRAME_HEAD, "STRAY", 5u);
  stBuf = dm_buf_init((char *)au8Valid, DM_FRAME_HEAD + 5u);
  (void)dm_udp_try_send(&g_stUdpFuzz.stStrayUdp, &stBuf, 1u, pstAddr);

  /* 2) 从真实服务端端口发 3B 截断包 + 16B 坏魔数包（均必须静默丢弃，不断开也不污染缓冲） */
  stBuf = dm_buf_init((char *)au8Junk3, sizeof(au8Junk3));
  (void)dm_udp_try_send(&g_stUdpFuzz.stMainUdp, &stBuf, 1u, pstAddr);
  memset(au8BadMagic, 0xEE, sizeof(au8BadMagic));
  stBuf = dm_buf_init((char *)au8BadMagic, sizeof(au8BadMagic));
  (void)dm_udp_try_send(&g_stUdpFuzz.stMainUdp, &stBuf, 1u, pstAddr);

  /* 3) 最后从真实服务端端口发合法 RESP */
  stRespH.u.stResp.i32Status = 0;
  stRespH.u32Len = 9u;
  (void)dm_frame_put(au8Valid, &stRespH);
  memcpy(au8Valid + DM_FRAME_HEAD, "udp_clean", 9u);
  stBuf = dm_buf_init((char *)au8Valid, DM_FRAME_HEAD + 9u);
  (void)dm_udp_try_send(&g_stUdpFuzz.stMainUdp, &stBuf, 1u, pstAddr);

  (void)dm_udp_recv_stop(&g_stUdpFuzz.stMainUdp);
  dm_close((dm_handle_st *)&g_stUdpFuzz.stMainUdp, NULL);
  dm_close((dm_handle_st *)&g_stUdpFuzz.stStrayUdp, NULL);
  return;
}

static void test__udp_fuzz_thread(dm_io void *pvArg)
{
  struct sockaddr_in stAddr;

  (void)pvArg;
  (void)dm_loop_init(&g_stUdpFuzz.stLoop);
  (void)dm_udp_init(&g_stUdpFuzz.stLoop, &g_stUdpFuzz.stMainUdp);
  (void)dm_udp_init(&g_stUdpFuzz.stLoop, &g_stUdpFuzz.stStrayUdp);
  (void)dm_ip4_addr("127.0.0.1", 17635, &stAddr);
  (void)dm_udp_bind(&g_stUdpFuzz.stMainUdp, (const struct sockaddr *)&stAddr, 0u);
  (void)dm_ip4_addr("127.0.0.1", 0, &stAddr);
  (void)dm_udp_bind(&g_stUdpFuzz.stStrayUdp, (const struct sockaddr *)&stAddr, 0u);
  (void)dm_udp_recv_start(&g_stUdpFuzz.stMainUdp, test__udp_fuzz_alloc, test__udp_fuzz_recv);

  dm_mutex_lock(&g_stUdpFuzz.stLock);
  g_stUdpFuzz.iReady = 1;
  dm_cond_signal(&g_stUdpFuzz.stCond);
  dm_mutex_unlock(&g_stUdpFuzz.stLock);

  (void)dm_run(&g_stUdpFuzz.stLoop, DM_RUN_DEFAULT);
  (void)dm_loop_close(&g_stUdpFuzz.stLoop);
  return;
}

static void test_udp_stray_and_malformed_filter(void)
{
  dm_thread_t stTh;
  dm_plug_client_opt_st stOpt;
  dm_plug_client_t *pstCli = NULL;
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  int iErr = 0;

  TEST_CASE("audit P1-4: UDP client ignores stray peer & malformed datagrams");
  memset(&g_stUdpFuzz, 0, sizeof(g_stUdpFuzz));
  (void)dm_mutex_init(&g_stUdpFuzz.stLock);
  (void)dm_cond_init(&g_stUdpFuzz.stCond);
  TEST_CHECK(0 == dm_thread_create(&stTh, test__udp_fuzz_thread, NULL));
  dm_mutex_lock(&g_stUdpFuzz.stLock);
  while (0 == g_stUdpFuzz.iReady)
  {
    dm_cond_wait(&g_stUdpFuzz.stCond, &g_stUdpFuzz.stLock);
  }
  dm_mutex_unlock(&g_stUdpFuzz.stLock);

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u16Proto = DM_PLUG_PROTO_UDP;
  stOpt.pcHost = "127.0.0.1";
  stOpt.u16Port = 17635u;
  pstCli = dm_plug_client_open(&stOpt, &iErr);
  TEST_CHECK((NULL != pstCli) && (DM_PLUG_OK == iErr));
  if (NULL != pstCli)
  {
    memset(&stReq, 0, sizeof(stReq));
    stReq.u16OpID = TEST_B_OP_ECHO;
    stReq.pvReq = "ping";
    stReq.uReqLen = 4u;
    stReq.u32TimeoutMs = 2000u;
    memset(&stResp, 0, sizeof(stResp));
    TEST_CHECK(DM_PLUG_OK == dm_plug_client_request(pstCli, &stReq, &stResp));
    TEST_CHECK((0 == stResp.iStatus) && (9u == stResp.uLen) &&
               (0 == memcmp(stResp.pu8Body, "udp_clean", 9u)));
    dm_plug_resp_free(&stResp);
    dm_plug_client_close(pstCli);
  }
  (void)dm_thread_join(&stTh);
  dm_cond_destroy(&g_stUdpFuzz.stCond);
  dm_mutex_destroy(&g_stUdpFuzz.stLock);
  return;
}

int main(void)
{
#if !defined(_WIN32)
  (void)signal(SIGPIPE, SIG_IGN);
#endif
  setvbuf(stdout, NULL, _IONBF, 0);
  dm_mem_tag_init();
  printf("==== plug tests (Wave 2 Tier A + Tier B) ====\n");
  test_tier_a_protocol();
#if defined(DM_ENABLE_PROTO_TCP) || defined(DM_ENABLE_PROTO_IPC)
  test_tier_b_four_protos_and_bg_thread();
#endif
  test_udp_stray_and_malformed_filter();
  {
    static const int s_aiLinkTags[] = {
        DM_MEM_TAG_LINK_CALLBACK, DM_MEM_TAG_LINK_CONN, DM_MEM_TAG_LINK_SESSION,
        DM_MEM_TAG_LINK_FRAME,    DM_MEM_TAG_LINK_TX,   DM_MEM_TAG_LINK_RX,
    };
    size_t uI = 0u;
    uint64 u64Live = 0u;
    for (uI = 0u; uI < (sizeof(s_aiLinkTags) / sizeof(s_aiLinkTags[0])); uI++)
    {
      dm_mem_tag_stat_st stS;
      memset(&stS, 0, sizeof(stS));
      dm_mem_tag_stat(s_aiLinkTags[uI], &stS);
      u64Live += stS.u64LiveBlocks;
    }
    if (0u != u64Live)
    {
      dm_mem_dump();
    }
    TEST_CHECK(0u == u64Live);
  }
  TEST_CHECK(0u == dm_mem_bad_free_count());
  printf("==== %d passed, %d failed ====\n", g_iPass, g_iFail);
  return (g_iFail > 0) ? 1 : 0;
}
