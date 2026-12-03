/**
 ******************************************************************************
 * @file    mod_demo_v2.c
 * @brief   test_mod / test_cmddm 演示动态模块 v2（op 0x2101 快回 "v2"）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/link.h>
#include <dm/mod.h>

#define DEMO_OP_VER 0x2101u

static int demo__v2_on_ver(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, "v2", 2u);
}

static int demo__v2_init(void)
{
  return dm_link_request_register(DEMO_OP_VER, demo__v2_on_ver, NULL, NULL);
}

static void demo__v2_fini(void)
{
  return;
}

static const dm_mod_desc_st g_stDemoV2Desc = {
    DM_MOD_ABI_VER, "demo", "2.0.0", demo__v2_init, demo__v2_fini,
};

DM_MOD_EXPORT const dm_mod_desc_st *dm_mod_desc(void)
{
  return &g_stDemoV2Desc;
}
