/**
 ******************************************************************************
 * @file    mod_demo_v1.c
 * @brief   test_mod / test_cmddm 演示动态模块 v1（op 0x2101 快回 "v1"，op 0x2102 慢 work）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/link.h>
#include <dm/mem.h>
#include <dm/mod.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEMO_OP_VER 0x2101u
#define DEMO_OP_SLOW 0x2102u

typedef struct demo_slow_ctx
{
  uint64 u64ConnID;
  uint32 u32Seq;
  uint32 u32DelayMs;
} demo_slow_ctx_st;

static int demo__v1_on_ver(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_SUCCESS, "v1", 2u);
}

static void demo__v1_slow_work(dm_io void *pvArg)
{
  demo_slow_ctx_st *pstCtx = (demo_slow_ctx_st *)pvArg;
  char acEnter[512];
  char acRelease[512];
  size_t uEnterLen = sizeof(acEnter);
  size_t uReleaseLen = sizeof(acRelease);
  int iHasEnter =
      (0 == dm_os_getenv("DM_MOD_V1_ENTER_FILE", acEnter, &uEnterLen)) && ('\0' != acEnter[0]);
  int iHasRelease = (0 == dm_os_getenv("DM_MOD_V1_RELEASE_FILE", acRelease, &uReleaseLen)) &&
                    ('\0' != acRelease[0]);

  if (iHasEnter)
  {
    FILE *pf = fopen(acEnter, "wb");
    if (NULL != pf)
    {
      (void)fputs("entered\n", pf);
      (void)fclose(pf);
    }
  }
  if (iHasRelease)
  {
    uint32 u32Max = (NULL != pstCtx) ? pstCtx->u32DelayMs : 5000u;
    uint32 u32Elapsed = 0u;
    while (u32Elapsed < u32Max)
    {
      FILE *pf = fopen(acRelease, "rb");
      if (NULL != pf)
      {
        (void)fclose(pf);
        break;
      }
      dm_sleep(10u);
      u32Elapsed += 10u;
    }
    return;
  }
  if (NULL != pstCtx)
  {
    dm_sleep(pstCtx->u32DelayMs);
  }
  return;
}

static void demo__v1_slow_after(dm_io void *pvArg, dm_in int iStatus)
{
  demo_slow_ctx_st *pstCtx = (demo_slow_ctx_st *)pvArg;
  if (NULL == pstCtx)
  {
    return;
  }
  if (0 == iStatus)
  {
    (void)dm_link_response(pstCtx->u64ConnID, pstCtx->u32Seq, DM_SUCCESS, "slow_v1", 7u);
  }
  dm_free_tag(pstCtx);
  return;
}

static int demo__v1_on_slow(dm_in void *pvArg)
{
  dm_link_msg_st *pstMsg = (dm_link_msg_st *)pvArg;
  demo_slow_ctx_st *pstCtx =
      (demo_slow_ctx_st *)dm_calloc_tag(1u, sizeof(demo_slow_ctx_st), DM_MEM_TAG_MOD);
  uint32 u32Delay = 120u;

  if (NULL == pstCtx)
  {
    return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_ALLOC, NULL, 0u);
  }
  if ((pstMsg->u32Len >= 4u) && (NULL != pstMsg->pu8Data))
  {
    memcpy(&u32Delay, pstMsg->pu8Data, sizeof(u32Delay));
    if (u32Delay > 10000u)
    {
      u32Delay = 10000u;
    }
  }
  pstCtx->u64ConnID = pstMsg->u64ConnID;
  pstCtx->u32Seq = pstMsg->u32Seq;
  pstCtx->u32DelayMs = u32Delay;

  if (DM_SUCCESS != dm_link_work_submit(pstMsg, pstCtx))
  {
    dm_free_tag(pstCtx);
    return dm_link_response(pstMsg->u64ConnID, pstMsg->u32Seq, DM_FAILD, NULL, 0u);
  }
  return DM_SUCCESS;
}

static int demo__v1_init(void)
{
  int iRc = dm_link_request_register(DEMO_OP_VER, demo__v1_on_ver, NULL, NULL);
  if (DM_SUCCESS == iRc)
  {
    iRc = dm_link_request_register(DEMO_OP_SLOW, demo__v1_on_slow, demo__v1_slow_work,
                                   demo__v1_slow_after);
  }
  return iRc;
}

static void demo__v1_fini(void)
{
  char acMarker[512];
  size_t uMarkerLen = sizeof(acMarker);
  if ((0 == dm_os_getenv("DM_MOD_V1_FINI_FILE", acMarker, &uMarkerLen)) && ('\0' != acMarker[0]))
  {
    FILE *pf = fopen(acMarker, "wb");
    if (NULL != pf)
    {
      (void)fputs("v1_fini_done\n", pf);
      (void)fclose(pf);
    }
  }
  return;
}

static const dm_mod_desc_st g_stDemoV1Desc = {
    DM_MOD_ABI_VER, "demo", "1.0.0", demo__v1_init, demo__v1_fini,
};

DM_MOD_EXPORT const dm_mod_desc_st *dm_mod_desc(void)
{
  return &g_stDemoV1Desc;
}
