/**
 ******************************************************************************
 * @file    mod_demo_fail_init.c
 * @brief   test_mod 负面用例：pfInit 覆写路由后返回失败，验证原子事务完整回滚回 v1。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/link.h>
#include <dm/mod.h>

#include <stdlib.h>
#include <string.h>

#define DEMO_OP_VER 0x2101u

static int demo__fail_on_ver(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, "BROKEN", 6u);
}

static void demo__fail_on_resp(dm_in const dm_link_resp_st *pstResp, dm_io void *pvUser)
{
  (void)pstResp;
  (void)pvUser;
  return;
}

static int demo__fail_init(void)
{
  char acConn[64];
  size_t uConnLen = sizeof(acConn);

  /* 故意先覆写同 opID，再返回失败：若路由事务未回滚，客户端将错收到 "BROKEN" */
  (void)dm_link_request_register(DEMO_OP_VER, demo__fail_on_ver, NULL, NULL);
  /* P1-3 回归：失败 pfInit 期间发起一条出站请求，rollback 必须静默取消防 dlclose 后 UAF */
  if ((0 == dm_os_getenv("DM_MOD_FAIL_CONN_ID", acConn, &uConnLen)) && ('\0' != acConn[0]))
  {
    dm_link_req_opt_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.u64ConnID = (dm_conn_id_t)strtoull(acConn, NULL, 10);
    stReq.u16OpID = 0x2999u;
    stReq.u32TimeoutMs = 5000u;
    stReq.pfOnResp = demo__fail_on_resp;
    (void)dm_link_request(&stReq);
  }
  return DM_FAILD;
}

static const dm_mod_desc_st g_stDemoFailInitDesc = {
    DM_MOD_ABI_VER, "demo", "2.9.9-fail", demo__fail_init, NULL,
};

DM_MOD_EXPORT const dm_mod_desc_st *dm_mod_desc(void)
{
  return &g_stDemoFailInitDesc;
}
