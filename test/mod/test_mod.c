/**
 ******************************************************************************
 * @file    test_mod.c
 * @brief   Wave 3 动态业务模块热加载/热替换/在途排空/原子回滚/热卸载集成测试。
 *
 * 链接共享库 libdm（DM_SHARED），覆盖：
 *   1. 非法 ABI 拒绝（DM_MOD_ERR_ABI）；
 *   2. 首次加载 mod_demo_v1 -> 持久连接收到 "v1"；
 *   3. mod_demo_fail_init 热替换失败 -> 原子回滚，持久连接仍收到 "v1"；
 *   4. 在途慢 work(op 0x2102) 执行期间发起 reload(v2)：
 *      - 新流量 op 0x2101 立即切到 "v2"；
 *      - v1 处于 DRAINING 且 inflight==1，pfFini 尚未执行；
 *      - 此时再发一次 reload 返回 DM_BUSY（S2 #1 单排水槽保护）；
 *      - 慢 work 在同一连接上正常返回 "slow_v1"，随后 v1 自动 pfFini + dlclose 退出列表；
 *   5. 热卸载 mod_demo -> 0 SLUB 泄漏、0 bad_frees。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/link.h>
#include <dm/mem.h>
#include <dm/mod.h>
#include <plug_client.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_MOD_PORT_BASE 17640u
#define TEST_DEMO_OP_VER 0x2101u
#define TEST_DEMO_OP_SLOW 0x2102u

static uint16 g_u16ModPort = TEST_MOD_PORT_BASE;

static int g_iPass = 0;
static int g_iFail = 0;

#define TEST_CHECK(cond)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (cond)                                                                                      \
    {                                                                                              \
      g_iPass++;                                                                                   \
    }                                                                                              \
    else                                                                                           \
    {                                                                                              \
      fprintf(stderr, "   FAIL %d  %s\n", __LINE__, #cond);                                        \
      g_iFail++;                                                                                   \
    }                                                                                              \
  } while (0)

typedef struct test_srv_cmd
{
  int iKind; /* 1=load 2=reload 3=unload 4=list 5=stop 6=stats */
  const char *pcName;
  const char *pcPath;
  int iRc;
  dm_mod_info_st astList[8];
  int iListCount;
  dm_link_stats_st stStats;
  int iDone;
} test_srv_cmd_st;

typedef struct test_srv_state
{
  dm_mutex_t stLock;
  dm_cond_t stCond;
  dm_async_st stAsync;
  int iReady;
  int iInitRc;
  dm_conn_id_t u64LastConn;
  test_srv_cmd_st *pstPending;
} test_srv_state_st;

static test_srv_state_st g_stSrv;

static void test__srv_on_conn(dm_in dm_link_conn_ev_et eEv, dm_in dm_conn_id_t u64ConnID,
                              dm_in int iErr, dm_io void *pvUser)
{
  (void)iErr;
  (void)pvUser;
  if (DM_LINK_EV_OPEN == eEv)
  {
    dm_mutex_lock(&g_stSrv.stLock);
    g_stSrv.u64LastConn = u64ConnID;
    dm_mutex_unlock(&g_stSrv.stLock);
  }
  return;
}

static int test__file_exists(dm_in const char *pcPath)
{
  FILE *pf = fopen(pcPath, "rb");
  if (NULL != pf)
  {
    (void)fclose(pf);
    return 1;
  }
  return 0;
}

static void test__srv_on_async(dm_in dm_async_st *pstAsync)
{
  test_srv_cmd_st *pstCmd = NULL;

  (void)pstAsync;
  dm_mutex_lock(&g_stSrv.stLock);
  pstCmd = g_stSrv.pstPending;
  g_stSrv.pstPending = NULL;
  dm_mutex_unlock(&g_stSrv.stLock);

  if (NULL == pstCmd)
  {
    return;
  }
  if (1 == pstCmd->iKind)
  {
    pstCmd->iRc = dm_mod_load(pstCmd->pcPath);
  }
  else if (2 == pstCmd->iKind)
  {
    pstCmd->iRc = dm_mod_reload(pstCmd->pcName, pstCmd->pcPath);
  }
  else if (3 == pstCmd->iKind)
  {
    pstCmd->iRc = dm_mod_unload(pstCmd->pcName);
  }
  else if (4 == pstCmd->iKind)
  {
    pstCmd->iListCount = dm_mod_list(pstCmd->astList, 8u);
    pstCmd->iRc = DM_SUCCESS;
  }
  else if (5 == pstCmd->iKind)
  {
    dm_mod_fini();
    dm_link_fini();
    dm_close((dm_handle_st *)&g_stSrv.stAsync, NULL);
    pstCmd->iRc = DM_SUCCESS;
  }
  else if (6 == pstCmd->iKind)
  {
    dm_link_stats_get(&pstCmd->stStats);
    pstCmd->iRc = DM_SUCCESS;
  }

  dm_mutex_lock(&g_stSrv.stLock);
  pstCmd->iDone = 1;
  dm_cond_signal(&g_stSrv.stCond);
  dm_mutex_unlock(&g_stSrv.stLock);
  return;
}

static void test__srv_thread(dm_io void *pvArg)
{
  dm_loop_st *pstLoop = dm_default_loop();
  int iRc = DM_SUCCESS;

  (void)pvArg;
  iRc = dm_link_init();
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_mod_init(NULL);
  }
  if (DM_SUCCESS == iRc)
  {
    dm_link_conn_cb_set(test__srv_on_conn, NULL);
    iRc = dm_link_listen(DM_LINK_PROTO_TCP, "127.0.0.1", g_u16ModPort);
  }
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_async_init(pstLoop, &g_stSrv.stAsync, test__srv_on_async);
  }

  dm_mutex_lock(&g_stSrv.stLock);
  g_stSrv.iInitRc = iRc;
  g_stSrv.iReady = 1;
  dm_cond_signal(&g_stSrv.stCond);
  dm_mutex_unlock(&g_stSrv.stLock);

  if (DM_SUCCESS != iRc)
  {
    return;
  }
  (void)dm_run(pstLoop, DM_RUN_DEFAULT);
  return;
}

static int test__srv_exec(dm_in int iKind, dm_in const char *pcName, dm_in const char *pcPath,
                          dm_out dm_mod_info_st *pastList, dm_out int *piCount)
{
  test_srv_cmd_st stCmd;

  memset(&stCmd, 0, sizeof(stCmd));
  stCmd.iKind = iKind;
  stCmd.pcName = pcName;
  stCmd.pcPath = pcPath;

  dm_mutex_lock(&g_stSrv.stLock);
  g_stSrv.pstPending = &stCmd;
  (void)dm_async_send(&g_stSrv.stAsync);
  while (0 == stCmd.iDone)
  {
    dm_cond_wait(&g_stSrv.stCond, &g_stSrv.stLock);
  }
  dm_mutex_unlock(&g_stSrv.stLock);

  if ((NULL != pastList) && (NULL != piCount))
  {
    memcpy(pastList, stCmd.astList, sizeof(stCmd.astList));
    *piCount = stCmd.iListCount;
  }
  return stCmd.iRc;
}

typedef struct test_slow_arg
{
  dm_plug_client_t *pstCli;
  int iRet;
  int iStatus;
  char acBody[32];
} test_slow_arg_st;

static void test__slow_client_thread(dm_io void *pvArg)
{
  test_slow_arg_st *pstA = (test_slow_arg_st *)pvArg;
  uint32 u32DelayMs = 8000u;
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;

  memset(&stReq, 0, sizeof(stReq));
  stReq.u16OpID = TEST_DEMO_OP_SLOW;
  stReq.pvReq = &u32DelayMs;
  stReq.uReqLen = sizeof(u32DelayMs);
  stReq.u32TimeoutMs = 10000u;
  memset(&stResp, 0, sizeof(stResp));

  pstA->iRet = dm_plug_client_request(pstA->pstCli, &stReq, &stResp);
  pstA->iStatus = stResp.iStatus;
  if ((NULL != stResp.pu8Body) && (stResp.uLen < sizeof(pstA->acBody)))
  {
    memcpy(pstA->acBody, stResp.pu8Body, stResp.uLen);
    pstA->acBody[stResp.uLen] = '\0';
  }
  dm_plug_resp_free(&stResp);
  return;
}

static void test__expect_ver(dm_io dm_plug_client_t *pstCli, dm_in const char *pcExpect)
{
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  int iRc = 0;

  memset(&stReq, 0, sizeof(stReq));
  stReq.u16OpID = TEST_DEMO_OP_VER;
  stReq.u32TimeoutMs = 2000u;
  memset(&stResp, 0, sizeof(stResp));
  iRc = dm_plug_client_request(pstCli, &stReq, &stResp);
  TEST_CHECK(DM_PLUG_OK == iRc);
  TEST_CHECK(DM_SUCCESS == stResp.iStatus);
  TEST_CHECK(strlen(pcExpect) == stResp.uLen);
  TEST_CHECK((NULL != stResp.pu8Body) && (0 == memcmp(stResp.pu8Body, pcExpect, stResp.uLen)));
  dm_plug_resp_free(&stResp);
  return;
}

int main(void)
{
  dm_thread_t stSrvTh;
  dm_thread_t stSlowTh;
  dm_plug_client_opt_st stOpt;
  dm_plug_client_t *pstCli = NULL;
  dm_mod_info_st astList[8];
  dm_mem_tag_stat_st stModMem;
  test_slow_arg_st stSlow;
  char acTmp[256] = {0};
  size_t uTmpLen = sizeof(acTmp);
  char acFiniMarker[384];
  char acEnterMarker[384];
  char acReleaseMarker[384];
  int iCount = 0;
  int iErr = 0;
  int iWait = 0;
  int iFoundDraining = 0;
  int iFoundV2 = 0;
  int i = 0;

  printf("==== dm_mod hot-reload & drain tests (Wave 3) ====\n");
  dm_mem_tag_init();
  g_u16ModPort = (uint16)(TEST_MOD_PORT_BASE + ((uint32)dm_os_getpid() % 500u));
  if (0 != dm_os_tmpdir(acTmp, &uTmpLen))
  {
    (void)snprintf(acTmp, sizeof(acTmp), ".");
  }
  (void)snprintf(acFiniMarker, sizeof(acFiniMarker), "%s/dm_mod_v1_fini_%d.flag", acTmp,
                 (int)dm_os_getpid());
  (void)snprintf(acEnterMarker, sizeof(acEnterMarker), "%s/dm_mod_v1_enter_%d.flag", acTmp,
                 (int)dm_os_getpid());
  (void)snprintf(acReleaseMarker, sizeof(acReleaseMarker), "%s/dm_mod_v1_rel_%d.flag", acTmp,
                 (int)dm_os_getpid());
  (void)remove(acFiniMarker);
  (void)remove(acEnterMarker);
  (void)remove(acReleaseMarker);
  (void)dm_os_setenv("DM_MOD_V1_FINI_FILE", acFiniMarker);
  (void)dm_os_setenv("DM_MOD_V1_ENTER_FILE", acEnterMarker);
  (void)dm_os_setenv("DM_MOD_V1_RELEASE_FILE", acReleaseMarker);

  memset(&g_stSrv, 0, sizeof(g_stSrv));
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
  if (DM_SUCCESS != g_stSrv.iInitRc)
  {
    fprintf(stderr, "srv init failed: rc=%d (%s) port=%u\n", g_stSrv.iInitRc,
            dm_errno_str(g_stSrv.iInitRc), (unsigned)g_u16ModPort);
    (void)dm_thread_join(&stSrvTh);
    return 1;
  }

  /* 建立一条持久连接（bBgThread=1，用于并发跑慢 work + 同步查版本，全程不断连） */
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u16Proto = DM_PLUG_PROTO_TCP;
  stOpt.pcHost = "127.0.0.1";
  stOpt.u16Port = g_u16ModPort;
  stOpt.bBgThread = 1;
  pstCli = dm_plug_client_open(&stOpt, &iErr);
  TEST_CHECK((NULL != pstCli) && (DM_PLUG_OK == iErr));

  /* 1) 错 ABI 拒绝 */
  TEST_CHECK(DM_MOD_ERR_ABI == test__srv_exec(1, NULL, DM_MOD_BAD_ABI_PATH, NULL, NULL));

  /* 2) 加载 v1，验证持久连接收到 "v1" */
  TEST_CHECK(DM_SUCCESS == test__srv_exec(1, NULL, DM_MOD_V1_PATH, NULL, NULL));
  TEST_CHECK(DM_EXISTS == test__srv_exec(1, NULL, DM_MOD_V1_PATH, NULL, NULL));
  test__expect_ver(pstCli, "v1");

  /* 3) fail_init 热替换失败 -> 原子事务回滚（含取消 pfInit 期间注册的出站请求），v1 毫发无损 */
  {
    char acConnBuf[32];
    dm_conn_id_t u64SrvConn = DM_CONN_ID_INVALID;
    test_srv_cmd_st stStatCmd;

    dm_mutex_lock(&g_stSrv.stLock);
    u64SrvConn = g_stSrv.u64LastConn;
    dm_mutex_unlock(&g_stSrv.stLock);
    TEST_CHECK(DM_CONN_ID_INVALID != u64SrvConn);
    (void)snprintf(acConnBuf, sizeof(acConnBuf), "%llu", (unsigned long long)u64SrvConn);
    (void)dm_os_setenv("DM_MOD_FAIL_CONN_ID", acConnBuf);
    TEST_CHECK(DM_MOD_ERR_INIT == test__srv_exec(2, "demo", DM_MOD_FAIL_INIT_PATH, NULL, NULL));
    (void)dm_os_setenv("DM_MOD_FAIL_CONN_ID", "");

    memset(&stStatCmd, 0, sizeof(stStatCmd));
    stStatCmd.iKind = 6;
    dm_mutex_lock(&g_stSrv.stLock);
    g_stSrv.pstPending = &stStatCmd;
    (void)dm_async_send(&g_stSrv.stAsync);
    while (0 == stStatCmd.iDone)
    {
      dm_cond_wait(&g_stSrv.stCond, &g_stSrv.stLock);
    }
    dm_mutex_unlock(&g_stSrv.stLock);
    TEST_CHECK(0u == stStatCmd.stStats.u64PendingReqs);
  }
  test__expect_ver(pstCli, "v1");

  /* 4) 发起受门控的在途慢 work，确定进入线程池后再热替换到 v2（零竞态） */
  memset(&stSlow, 0, sizeof(stSlow));
  stSlow.pstCli = pstCli;
  TEST_CHECK(0 == dm_thread_create(&stSlowTh, test__slow_client_thread, &stSlow));
  for (iWait = 0; iWait < 200; iWait++)
  {
    if (test__file_exists(acEnterMarker))
    {
      break;
    }
    dm_sleep(10u);
  }
  TEST_CHECK(1 == test__file_exists(acEnterMarker));

  TEST_CHECK(DM_SUCCESS == test__srv_exec(2, "demo", DM_MOD_V2_PATH, NULL, NULL));
  /* v1 仍在途，pfFini 绝不能提前执行 */
  TEST_CHECK(0 == test__file_exists(acFiniMarker));

  /* 校验 mod_list 同时看到 v2 ACTIVE 与 v1 DRAINING (inflight==1) */
  TEST_CHECK(DM_SUCCESS == test__srv_exec(4, NULL, NULL, astList, &iCount));
  TEST_CHECK(2 == iCount);
  for (i = 0; i < iCount; i++)
  {
    if ((0 == strcmp(astList[i].acName, "demo")) && (0 == strcmp(astList[i].acVer, "1.0.0")) &&
        (DM_MOD_STATE_DRAINING == astList[i].u8State) && (astList[i].u32InFlight >= 1u))
    {
      iFoundDraining = 1;
    }
    if ((0 == strcmp(astList[i].acName, "demo")) && (0 == strcmp(astList[i].acVer, "2.0.0")) &&
        (DM_MOD_STATE_ACTIVE == astList[i].u8State))
    {
      iFoundV2 = 1;
    }
  }
  TEST_CHECK(1 == iFoundDraining);
  TEST_CHECK(1 == iFoundV2);

  /* S2 #1：同一模块已有 DRAINING 实例时，叠加二次 reload 必须返回 DM_BUSY */
  TEST_CHECK(DM_BUSY == test__srv_exec(2, "demo", DM_MOD_V1_PATH, NULL, NULL));

  /* 新流量在同一持久连接上已切到 v2 */
  test__expect_ver(pstCli, "v2");

  /* 放行慢 work 并等待其在同一连接上正常返回 "slow_v1" */
  {
    FILE *pfRel = fopen(acReleaseMarker, "wb");
    if (NULL != pfRel)
    {
      (void)fputs("go\n", pfRel);
      (void)fclose(pfRel);
    }
  }
  TEST_CHECK(0 == dm_thread_join(&stSlowTh));
  TEST_CHECK(DM_PLUG_OK == stSlow.iRet);
  TEST_CHECK(DM_SUCCESS == stSlow.iStatus);
  TEST_CHECK(0 == strcmp(stSlow.acBody, "slow_v1"));

  /* 等待共享排空定时器收割 v1（调用 pfFini 写 marker 并 dlclose） */
  for (iWait = 0; iWait < 100; iWait++)
  {
    if (test__file_exists(acFiniMarker))
    {
      break;
    }
    dm_sleep(10u);
  }
  TEST_CHECK(1 == test__file_exists(acFiniMarker));
  TEST_CHECK(DM_SUCCESS == test__srv_exec(4, NULL, NULL, astList, &iCount));
  TEST_CHECK(1 == iCount);
  TEST_CHECK(0 == strcmp(astList[0].acVer, "2.0.0"));

  /* 5) 热卸载 demo */
  TEST_CHECK(DM_SUCCESS == test__srv_exec(3, "demo", NULL, NULL, NULL));
  TEST_CHECK(DM_MOD_ERR_NOT_FOUND == test__srv_exec(3, "demo", NULL, NULL, NULL));
  TEST_CHECK(DM_SUCCESS == test__srv_exec(4, NULL, NULL, astList, &iCount));
  TEST_CHECK(0 == iCount);

  dm_plug_client_close(pstCli);
  TEST_CHECK(DM_SUCCESS == test__srv_exec(5, NULL, NULL, NULL, NULL));
  TEST_CHECK(0 == dm_thread_join(&stSrvTh));
  dm_cond_destroy(&g_stSrv.stCond);
  dm_mutex_destroy(&g_stSrv.stLock);
  (void)remove(acFiniMarker);
  (void)remove(acEnterMarker);
  (void)remove(acReleaseMarker);

  memset(&stModMem, 0, sizeof(stModMem));
  dm_mem_tag_stat(DM_MEM_TAG_MOD, &stModMem);
  TEST_CHECK(0u == stModMem.u64LiveBlocks);
  TEST_CHECK(0u == dm_mem_bad_free_count());

  printf("==== %d passed, %d failed ====\n", g_iPass, g_iFail);
  return (0 == g_iFail) ? 0 : 1;
}
