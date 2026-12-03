/**
 ******************************************************************************
 * @file    mod_demo_bad_abi.c
 * @brief   test_mod 负面用例：ABI 版本不匹配，加载时必须被 DM_MOD_ERR_ABI 拒绝。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/mod.h>

static int demo__bad_init(void)
{
  return DM_SUCCESS;
}

static const dm_mod_desc_st g_stDemoBadAbiDesc = {
    999u, "badabi", "9.9.9", demo__bad_init, NULL,
};

DM_MOD_EXPORT const dm_mod_desc_st *dm_mod_desc(void)
{
  return &g_stDemoBadAbiDesc;
}
