/**
 ******************************************************************************
 * @file    cmd.c
 * @brief   cmddm 纯客户端命令表实现（本地参数校验 + TLV 编解码 + 运维结果排版，0 libdm 依赖）。
 ******************************************************************************
 */

#include "cmd.h"

#include <dm/sys_proto.h>
#include <dm/tlv.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DM__CMD_MAX_TOKENS 32
#define DM__CMD_REQ_BUF 4096u

typedef int (*dm__cmddm_fn_cb)(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                               dm_in int argc, dm_in char **argv);

typedef struct dm__cmddm_entry
{
  const char *pcName;
  const char *pcAlias;
  const char *pcUsage;
  const char *pcHelp;
  dm__cmddm_fn_cb pfRun;
} dm__cmddm_entry_st;

static int dm__cmddm_call_sys(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                              dm_in const dm_plug_req_st *pstReqIn, dm_out dm_plug_resp_st *pstResp)
{
  dm_plug_req_st stReq = *pstReqIn;
  int iRc = DM_PLUG_OK;

  if (NULL == pstCli)
  {
    fprintf(stderr, "error: not connected to dm_main\n");
    return DM_CMDDM_EXIT_ERR;
  }
  stReq.u32TimeoutMs = u32TimeoutMs;
  iRc = dm_plug_client_request(pstCli, &stReq, pstResp);
  if (DM_PLUG_OK != iRc)
  {
    char acErr[96];
    (void)dm_plug_errno_str(iRc, acErr, sizeof(acErr));
    fprintf(stderr, "error: transport failed (%d: %s)\n", iRc, acErr);
    return DM_CMDDM_EXIT_ERR;
  }
  if (0 != pstResp->iStatus)
  {
    fprintf(stderr, "error: dm returned status=%d\n", pstResp->iStatus);
    dm_plug_resp_free(pstResp);
    return DM_CMDDM_EXIT_ERR;
  }
  return DM_CMDDM_EXIT_OK;
}

static size_t dm__cmddm_join_args(dm_in int argc, dm_in char **argv, dm_in int iStart,
                                  dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uOff = 0u;
  int i = 0;

  if ((NULL == pcOut) || (0u == uCap))
  {
    return 0u;
  }
  pcOut[0] = '\0';
  for (i = iStart; i < argc; i++)
  {
    int iWr = 0;
    size_t uRem = (uCap > uOff) ? (uCap - uOff) : 0u;
    if (uRem <= 1u)
    {
      break;
    }
    iWr = snprintf(pcOut + uOff, uRem, "%s%s", (i > iStart) ? " " : "", argv[i]);
    if (iWr < 0)
    {
      break;
    }
    uOff += ((size_t)iWr < uRem) ? (size_t)iWr : (uRem - 1u);
  }
  return uOff;
}

static int dm__cmddm_cmd_help(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                              dm_in int argc, dm_in char **argv)
{
  (void)pstCli;
  (void)u32TimeoutMs;
  (void)argc;
  (void)argv;
  dm_cmddm_print_help();
  return DM_CMDDM_EXIT_OK;
}

static int dm__cmddm_cmd_echo(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                              dm_in int argc, dm_in char **argv)
{
  char acText[2048];
  uint8 au8Req[DM__CMD_REQ_BUF];
  dm_tlv_wr_st stWr;
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  dm_tlv_rd_st stRd;
  dm_tlv_item_st stItem;
  int iRc = DM_CMDDM_EXIT_OK;

  (void)dm__cmddm_join_args(argc, argv, 1, acText, sizeof(acText));
  dm_tlv_wr_init(&stWr, au8Req, sizeof(au8Req));
  (void)dm_tlv_put_str(&stWr, DM_SYS_T_DATA, acText);

  memset(&stReq, 0, sizeof(stReq));
  stReq.u16OpID = DM_SYS_OP_ECHO;
  stReq.pvReq = au8Req;
  stReq.uReqLen = dm_tlv_wr_len(&stWr);
  memset(&stResp, 0, sizeof(stResp));
  iRc = dm__cmddm_call_sys(pstCli, u32TimeoutMs, &stReq, &stResp);
  if (DM_CMDDM_EXIT_OK != iRc)
  {
    return iRc;
  }

  dm_tlv_rd_init(&stRd, stResp.pu8Body, stResp.uLen);
  while (1 == dm_tlv_next(&stRd, &stItem))
  {
    if (DM_SYS_T_DATA == stItem.u16Tag)
    {
      printf("%.*s\n", (int)stItem.u32Len,
             (NULL != stItem.pu8Val) ? (const char *)stItem.pu8Val : "");
    }
  }
  dm_plug_resp_free(&stResp);
  return DM_CMDDM_EXIT_OK;
}

static int dm__cmddm_cmd_version(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                                 dm_in int argc, dm_in char **argv)
{
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  dm_tlv_rd_st stRd;
  dm_tlv_item_st stItem;
  char acVer[64] = "unknown";
  char acUv[64] = "unknown";
  int iRc = DM_CMDDM_EXIT_OK;

  (void)argc;
  (void)argv;
  memset(&stReq, 0, sizeof(stReq));
  stReq.u16OpID = DM_SYS_OP_STAT;
  memset(&stResp, 0, sizeof(stResp));
  iRc = dm__cmddm_call_sys(pstCli, u32TimeoutMs, &stReq, &stResp);
  if (DM_CMDDM_EXIT_OK != iRc)
  {
    return iRc;
  }
  dm_tlv_rd_init(&stRd, stResp.pu8Body, stResp.uLen);
  while (1 == dm_tlv_next(&stRd, &stItem))
  {
    if (DM_SYS_T_VER == stItem.u16Tag)
    {
      (void)dm_tlv_as_cstr(&stItem, acVer, sizeof(acVer));
    }
    else if (DM_SYS_T_UV_VER == stItem.u16Tag)
    {
      (void)dm_tlv_as_cstr(&stItem, acUv, sizeof(acUv));
    }
  }
  printf("dm %s (libuv %s)\n", acVer, acUv);
  dm_plug_resp_free(&stResp);
  return DM_CMDDM_EXIT_OK;
}

static int dm__cmddm_cmd_stat(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                              dm_in int argc, dm_in char **argv)
{
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  dm_tlv_rd_st stRd;
  dm_tlv_item_st stItem;
  char acVer[64] = "";
  char acUv[64] = "";
  uint64 au64[12];
  int iRc = DM_CMDDM_EXIT_OK;

  (void)argc;
  (void)argv;
  memset(au64, 0, sizeof(au64));
  memset(&stReq, 0, sizeof(stReq));
  stReq.u16OpID = DM_SYS_OP_STAT;
  memset(&stResp, 0, sizeof(stResp));
  iRc = dm__cmddm_call_sys(pstCli, u32TimeoutMs, &stReq, &stResp);
  if (DM_CMDDM_EXIT_OK != iRc)
  {
    return iRc;
  }
  dm_tlv_rd_init(&stRd, stResp.pu8Body, stResp.uLen);
  while (1 == dm_tlv_next(&stRd, &stItem))
  {
    if (DM_SYS_T_VER == stItem.u16Tag)
    {
      (void)dm_tlv_as_cstr(&stItem, acVer, sizeof(acVer));
    }
    else if (DM_SYS_T_UV_VER == stItem.u16Tag)
    {
      (void)dm_tlv_as_cstr(&stItem, acUv, sizeof(acUv));
    }
    else if ((stItem.u16Tag >= DM_SYS_T_CONNS_CUR) && (stItem.u16Tag <= DM_SYS_T_BACKPRESS))
    {
      (void)dm_tlv_as_u64(&stItem, &au64[stItem.u16Tag]);
    }
  }
  printf("version      : dm %s (libuv %s)\n", acVer, acUv);
  printf("conns        : cur=%llu total=%llu\n", (unsigned long long)au64[DM_SYS_T_CONNS_CUR],
         (unsigned long long)au64[DM_SYS_T_CONNS_TOTAL]);
  printf("rx           : frames=%llu bytes=%llu\n", (unsigned long long)au64[DM_SYS_T_RX_FRAMES],
         (unsigned long long)au64[DM_SYS_T_RX_BYTES]);
  printf("tx           : frames=%llu bytes=%llu\n", (unsigned long long)au64[DM_SYS_T_TX_FRAMES],
         (unsigned long long)au64[DM_SYS_T_TX_BYTES]);
  printf("errors       : wire=%llu pending=%llu backpress=%llu\n",
         (unsigned long long)au64[DM_SYS_T_WIRE_ERRS],
         (unsigned long long)au64[DM_SYS_T_PENDING_REQS],
         (unsigned long long)au64[DM_SYS_T_BACKPRESS]);
  dm_plug_resp_free(&stResp);
  return DM_CMDDM_EXIT_OK;
}

static int dm__cmddm_cmd_mem(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                             dm_in int argc, dm_in char **argv)
{
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  dm_tlv_rd_st stRd;
  dm_tlv_item_st stItem;
  uint64 u64Bad = 0u;
  uint16 u16Tag = 0u;
  char acName[64] = "";
  uint64 u64Live = 0u;
  uint64 u64Bytes = 0u;
  uint64 u64Total = 0u;
  int iRc = DM_CMDDM_EXIT_OK;

  (void)argc;
  (void)argv;
  memset(&stReq, 0, sizeof(stReq));
  stReq.u16OpID = DM_SYS_OP_MEM;
  memset(&stResp, 0, sizeof(stResp));
  iRc = dm__cmddm_call_sys(pstCli, u32TimeoutMs, &stReq, &stResp);
  if (DM_CMDDM_EXIT_OK != iRc)
  {
    return iRc;
  }
  dm_tlv_rd_init(&stRd, stResp.pu8Body, stResp.uLen);
  while (1 == dm_tlv_next(&stRd, &stItem))
  {
    if (DM_SYS_T_BAD_FREE == stItem.u16Tag)
    {
      (void)dm_tlv_as_u64(&stItem, &u64Bad);
      printf("mem bad_frees=%llu\n", (unsigned long long)u64Bad);
    }
    else if (DM_SYS_T_TAG_ID == stItem.u16Tag)
    {
      (void)dm_tlv_as_u16(&stItem, &u16Tag);
    }
    else if (DM_SYS_T_TAG_NAME == stItem.u16Tag)
    {
      (void)dm_tlv_as_cstr(&stItem, acName, sizeof(acName));
    }
    else if (DM_SYS_T_LIVE_BLK == stItem.u16Tag)
    {
      (void)dm_tlv_as_u64(&stItem, &u64Live);
    }
    else if (DM_SYS_T_LIVE_BYTES == stItem.u16Tag)
    {
      (void)dm_tlv_as_u64(&stItem, &u64Bytes);
    }
    else if (DM_SYS_T_TOTAL_ALLOC == stItem.u16Tag)
    {
      (void)dm_tlv_as_u64(&stItem, &u64Total);
      printf("  [%3u %-14s] live=%llu (%llu B) total=%llu\n", (unsigned)u16Tag, acName,
             (unsigned long long)u64Live, (unsigned long long)u64Bytes,
             (unsigned long long)u64Total);
    }
  }
  dm_plug_resp_free(&stResp);
  return DM_CMDDM_EXIT_OK;
}

static int dm__cmddm_parse_log_lvl(dm_in const char *pcStr, dm_out uint8 *pu8Out)
{
  char *pcEnd = NULL;
  long lVal = 0;

  if (0 == strcmp(pcStr, "debug"))
  {
    *pu8Out = 0u;
    return 1;
  }
  if (0 == strcmp(pcStr, "info"))
  {
    *pu8Out = 1u;
    return 1;
  }
  if (0 == strcmp(pcStr, "warn"))
  {
    *pu8Out = 2u;
    return 1;
  }
  if (0 == strcmp(pcStr, "error"))
  {
    *pu8Out = 3u;
    return 1;
  }
  if (0 == strcmp(pcStr, "none"))
  {
    *pu8Out = 4u;
    return 1;
  }
  lVal = strtol(pcStr, &pcEnd, 10);
  if ((pcEnd == pcStr) || ('\0' != *pcEnd) || (lVal < 0) || (lVal > 4))
  {
    return 0;
  }
  *pu8Out = (uint8)lVal;
  return 1;
}

static int dm__cmddm_cmd_log_level(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                                   dm_in int argc, dm_in char **argv)
{
  static const char *const s_apcNames[] = {"DEBUG", "INFO", "WARN", "ERROR", "NONE"};
  uint8 au8Req[32];
  dm_tlv_wr_st stWr;
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  dm_tlv_rd_st stRd;
  dm_tlv_item_st stItem;
  uint8 u8Lvl = 0u;
  int iRc = DM_CMDDM_EXIT_OK;

  memset(&stReq, 0, sizeof(stReq));
  stReq.u16OpID = DM_SYS_OP_LOG;
  if (argc >= 2)
  {
    if (!dm__cmddm_parse_log_lvl(argv[1], &u8Lvl))
    {
      fprintf(stderr, "usage: log-level [0..4 | debug|info|warn|error|none]\n");
      return DM_CMDDM_EXIT_ARG;
    }
    dm_tlv_wr_init(&stWr, au8Req, sizeof(au8Req));
    (void)dm_tlv_put_u8(&stWr, DM_SYS_T_LOG_LEVEL, u8Lvl);
    stReq.pvReq = au8Req;
    stReq.uReqLen = dm_tlv_wr_len(&stWr);
  }
  memset(&stResp, 0, sizeof(stResp));
  iRc = dm__cmddm_call_sys(pstCli, u32TimeoutMs, &stReq, &stResp);
  if (DM_CMDDM_EXIT_OK != iRc)
  {
    return iRc;
  }
  dm_tlv_rd_init(&stRd, stResp.pu8Body, stResp.uLen);
  while (1 == dm_tlv_next(&stRd, &stItem))
  {
    if ((DM_SYS_T_LOG_LEVEL == stItem.u16Tag) && dm_tlv_as_u8(&stItem, &u8Lvl) && (u8Lvl <= 4u))
    {
      printf("log-level=%u (%s)\n", (unsigned)u8Lvl, s_apcNames[u8Lvl]);
    }
  }
  dm_plug_resp_free(&stResp);
  return DM_CMDDM_EXIT_OK;
}

static int dm__cmddm_cmd_shutdown(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                                  dm_in int argc, dm_in char **argv)
{
  int iYes = 0;
  int32 i32ExitCode = 0;
  uint32 u32DrainMs = 5000u;
  int i = 0;
  uint8 au8Req[64];
  dm_tlv_wr_st stWr;
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  int iRc = DM_CMDDM_EXIT_OK;

  for (i = 1; i < argc; i++)
  {
    if (0 == strcmp(argv[i], "--yes"))
    {
      iYes = 1;
    }
    else if (0 == strcmp(argv[i], "--restart"))
    {
      i32ExitCode = DM_EXIT_RESTART;
    }
    else if ((0 == strcmp(argv[i], "--drain-ms")) && ((i + 1) < argc))
    {
      char *pcEnd = NULL;
      long lMs = strtol(argv[++i], &pcEnd, 10);
      if ((pcEnd == argv[i]) || ('\0' != *pcEnd) || (lMs < 0) || (lMs > 600000L))
      {
        fprintf(stderr, "error: invalid --drain-ms value (0..600000)\n");
        return DM_CMDDM_EXIT_ARG;
      }
      u32DrainMs = (uint32)lMs;
    }
    else
    {
      fprintf(stderr, "usage: shutdown --yes [--restart] [--drain-ms N]\n");
      return DM_CMDDM_EXIT_ARG;
    }
  }
  if (0 == iYes)
  {
    fprintf(stderr, "error: shutdown requires explicit --yes confirmation\n");
    return DM_CMDDM_EXIT_ARG;
  }

  dm_tlv_wr_init(&stWr, au8Req, sizeof(au8Req));
  (void)dm_tlv_put_i32(&stWr, DM_SYS_T_EXIT_CODE, i32ExitCode);
  (void)dm_tlv_put_u32(&stWr, DM_SYS_T_DRAIN_MS, u32DrainMs);
  memset(&stReq, 0, sizeof(stReq));
  stReq.u16OpID = DM_SYS_OP_SHUTDOWN;
  stReq.pvReq = au8Req;
  stReq.uReqLen = dm_tlv_wr_len(&stWr);
  memset(&stResp, 0, sizeof(stResp));
  iRc = dm__cmddm_call_sys(pstCli, u32TimeoutMs, &stReq, &stResp);
  if (DM_CMDDM_EXIT_OK != iRc)
  {
    return iRc;
  }
  printf("shutdown accepted (exit_code=%d)\n", (int)i32ExitCode);
  dm_plug_resp_free(&stResp);
  return DM_CMDDM_EXIT_OK;
}

static int dm__cmddm_cmd_mod_list(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                                  dm_in int argc, dm_in char **argv)
{
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  dm_tlv_rd_st stRd;
  dm_tlv_item_st stItem;
  char acName[64] = "";
  char acVer[64] = "";
  uint32 u32Owner = 0u;
  uint32 u32InFlight = 0u;
  uint8 u8State = 0u;
  int iCount = 0;
  int iRc = DM_CMDDM_EXIT_OK;

  (void)argc;
  (void)argv;
  memset(&stReq, 0, sizeof(stReq));
  stReq.u16OpID = DM_SYS_OP_MOD;
  stReq.u16SubOp = DM_SYS_MOD_SUB_LIST;
  memset(&stResp, 0, sizeof(stResp));
  iRc = dm__cmddm_call_sys(pstCli, u32TimeoutMs, &stReq, &stResp);
  if (DM_CMDDM_EXIT_OK != iRc)
  {
    return iRc;
  }
  dm_tlv_rd_init(&stRd, stResp.pu8Body, stResp.uLen);
  while (1 == dm_tlv_next(&stRd, &stItem))
  {
    if (DM_SYS_T_MOD_ITEM_NAME == stItem.u16Tag)
    {
      (void)dm_tlv_as_cstr(&stItem, acName, sizeof(acName));
    }
    else if (DM_SYS_T_MOD_ITEM_VER == stItem.u16Tag)
    {
      (void)dm_tlv_as_cstr(&stItem, acVer, sizeof(acVer));
    }
    else if (DM_SYS_T_MOD_ITEM_OWNER == stItem.u16Tag)
    {
      (void)dm_tlv_as_u32(&stItem, &u32Owner);
    }
    else if (DM_SYS_T_MOD_ITEM_INFLIGHT == stItem.u16Tag)
    {
      (void)dm_tlv_as_u32(&stItem, &u32InFlight);
    }
    else if (DM_SYS_T_MOD_ITEM_STATE == stItem.u16Tag)
    {
      (void)dm_tlv_as_u8(&stItem, &u8State);
      printf("  %-16s ver=%-10s owner=%u inflight=%u state=%s\n", acName, acVer, (unsigned)u32Owner,
             (unsigned)u32InFlight, (1u == u8State) ? "ACTIVE" : "DRAINING");
      iCount++;
    }
  }
  if (0 == iCount)
  {
    printf("(no dynamic modules loaded)\n");
  }
  dm_plug_resp_free(&stResp);
  return DM_CMDDM_EXIT_OK;
}

static int dm__cmddm_cmd_mod_op(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                                dm_in uint16 u16SubOp, dm_in const char *pcName,
                                dm_in const char *pcPath)
{
  uint8 au8Req[DM__CMD_REQ_BUF];
  dm_tlv_wr_st stWr;
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  int iRc = DM_CMDDM_EXIT_OK;

  dm_tlv_wr_init(&stWr, au8Req, sizeof(au8Req));
  if (NULL != pcName)
  {
    (void)dm_tlv_put_str(&stWr, DM_SYS_T_MOD_NAME, pcName);
  }
  if (NULL != pcPath)
  {
    (void)dm_tlv_put_str(&stWr, DM_SYS_T_MOD_PATH, pcPath);
  }
  if (!dm_tlv_wr_ok(&stWr))
  {
    fprintf(stderr, "error: argument too long\n");
    return DM_CMDDM_EXIT_ARG;
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.u16OpID = DM_SYS_OP_MOD;
  stReq.u16SubOp = u16SubOp;
  stReq.pvReq = au8Req;
  stReq.uReqLen = dm_tlv_wr_len(&stWr);
  memset(&stResp, 0, sizeof(stResp));
  iRc = dm__cmddm_call_sys(pstCli, u32TimeoutMs, &stReq, &stResp);
  if (DM_CMDDM_EXIT_OK == iRc)
  {
    printf("ok\n");
    dm_plug_resp_free(&stResp);
  }
  return iRc;
}

static int dm__cmddm_cmd_mod_load(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                                  dm_in int argc, dm_in char **argv)
{
  if (argc < 2)
  {
    fprintf(stderr, "usage: mod-load <path>\n");
    return DM_CMDDM_EXIT_ARG;
  }
  return dm__cmddm_cmd_mod_op(pstCli, u32TimeoutMs, DM_SYS_MOD_SUB_LOAD, NULL, argv[1]);
}

static int dm__cmddm_cmd_mod_reload(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                                    dm_in int argc, dm_in char **argv)
{
  if (argc < 3)
  {
    fprintf(stderr, "usage: mod-reload <name> <path>\n");
    return DM_CMDDM_EXIT_ARG;
  }
  return dm__cmddm_cmd_mod_op(pstCli, u32TimeoutMs, DM_SYS_MOD_SUB_RELOAD, argv[1], argv[2]);
}

static int dm__cmddm_cmd_mod_unload(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                                    dm_in int argc, dm_in char **argv)
{
  if (argc < 2)
  {
    fprintf(stderr, "usage: mod-unload <name>\n");
    return DM_CMDDM_EXIT_ARG;
  }
  return dm__cmddm_cmd_mod_op(pstCli, u32TimeoutMs, DM_SYS_MOD_SUB_UNLOAD, argv[1], NULL);
}

static int dm__cmddm_cmd_req(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                             dm_in int argc, dm_in char **argv)
{
  char *pcEnd = NULL;
  unsigned long ulOp = 0u;
  char acBody[2048];
  size_t uBodyLen = 0u;
  dm_plug_req_st stReq;
  dm_plug_resp_st stResp;
  int iRc = DM_CMDDM_EXIT_OK;

  if (argc < 2)
  {
    fprintf(stderr, "usage: req <op_id> [text]\n");
    return DM_CMDDM_EXIT_ARG;
  }
  ulOp = strtoul(argv[1], &pcEnd, 0);
  if ((pcEnd == argv[1]) || ('\0' != *pcEnd) || (0u == ulOp) || (ulOp > 0xFFFFu))
  {
    fprintf(stderr, "error: invalid op_id '%s' (expected 1..65535 or 0x..)\n", argv[1]);
    return DM_CMDDM_EXIT_ARG;
  }
  if (argc >= 3)
  {
    uBodyLen = dm__cmddm_join_args(argc, argv, 2, acBody, sizeof(acBody));
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.u16OpID = (uint16)ulOp;
  stReq.pvReq = (uBodyLen > 0u) ? acBody : NULL;
  stReq.uReqLen = uBodyLen;
  memset(&stResp, 0, sizeof(stResp));
  iRc = dm__cmddm_call_sys(pstCli, u32TimeoutMs, &stReq, &stResp);
  if (DM_CMDDM_EXIT_OK != iRc)
  {
    return iRc;
  }
  printf("status=%d len=%zu", stResp.iStatus, stResp.uLen);
  if ((stResp.uLen > 0u) && (NULL != stResp.pu8Body))
  {
    printf(" body=%.*s", (int)stResp.uLen, (const char *)stResp.pu8Body);
  }
  printf("\n");
  dm_plug_resp_free(&stResp);
  return DM_CMDDM_EXIT_OK;
}

static const dm__cmddm_entry_st g_astCmdTable[] = {
    {"help", "?", "help", "show command list", dm__cmddm_cmd_help},
    {"echo", NULL, "echo <text>", "echo payload through DM_SYS_OP_ECHO", dm__cmddm_cmd_echo},
    {"version", NULL, "version", "show DM and libuv version", dm__cmddm_cmd_version},
    {"stat", NULL, "stat", "show link connection/frame/error stats", dm__cmddm_cmd_stat},
    {"mem", NULL, "mem", "show SLUB memory usage by business tag", dm__cmddm_cmd_mem},
    {"log-level", NULL, "log-level [0-4]", "query or set global log level",
     dm__cmddm_cmd_log_level},
    {"shutdown", NULL, "shutdown --yes [--restart] [--drain-ms N]",
     "gracefully drain and stop/restart dm_main", dm__cmddm_cmd_shutdown},
    {"mod-list", NULL, "mod-list", "list loaded dynamic business modules", dm__cmddm_cmd_mod_list},
    {"mod-load", NULL, "mod-load <path>", "load a dynamic business module", dm__cmddm_cmd_mod_load},
    {"mod-reload", NULL, "mod-reload <name> <path>", "hot-reload a dynamic business module",
     dm__cmddm_cmd_mod_reload},
    {"mod-unload", NULL, "mod-unload <name>", "unload a dynamic business module",
     dm__cmddm_cmd_mod_unload},
    {"req", "request", "req <op_id> [text]", "send raw request to op_id", dm__cmddm_cmd_req},
};

void dm_cmddm_print_help(void)
{
  size_t uI = 0u;
  size_t uCount = sizeof(g_astCmdTable) / sizeof(g_astCmdTable[0]);

  printf("Commands:\n");
  for (uI = 0u; uI < uCount; uI++)
  {
    printf("  %-42s %s\n", g_astCmdTable[uI].pcUsage, g_astCmdTable[uI].pcHelp);
  }
  printf("  %-42s %s\n", "exit | quit", "leave interactive REPL");
  return;
}

int dm_cmddm_exec_argv(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs, dm_in int argc,
                       dm_in char **argv)
{
  size_t uI = 0u;
  size_t uCount = sizeof(g_astCmdTable) / sizeof(g_astCmdTable[0]);

  if ((argc <= 0) || (NULL == argv) || (NULL == argv[0]) || ('\0' == argv[0][0]))
  {
    return DM_CMDDM_EXIT_OK;
  }
  for (uI = 0u; uI < uCount; uI++)
  {
    if ((0 == strcmp(argv[0], g_astCmdTable[uI].pcName)) ||
        ((NULL != g_astCmdTable[uI].pcAlias) && (0 == strcmp(argv[0], g_astCmdTable[uI].pcAlias))))
    {
      return g_astCmdTable[uI].pfRun(pstCli, u32TimeoutMs, argc, argv);
    }
  }
  fprintf(stderr, "error: unknown command '%s' (run 'help')\n", argv[0]);
  return DM_CMDDM_EXIT_ARG;
}

int dm_cmddm_exec_line(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                       dm_io char *pcLine)
{
  char *apcTok[DM__CMD_MAX_TOKENS];
  int iTok = 0;
  char *pc = pcLine;

  if (NULL == pcLine)
  {
    return DM_CMDDM_EXIT_OK;
  }
  while (('\0' != *pc) && (iTok < DM__CMD_MAX_TOKENS))
  {
    while (('\0' != *pc) && (0 != isspace((unsigned char)*pc)))
    {
      pc++;
    }
    if ('\0' == *pc)
    {
      break;
    }
    apcTok[iTok++] = pc;
    while (('\0' != *pc) && (0 == isspace((unsigned char)*pc)))
    {
      pc++;
    }
    if ('\0' != *pc)
    {
      *pc++ = '\0';
    }
  }
  if (0 == iTok)
  {
    return DM_CMDDM_EXIT_OK;
  }
  if ((0 == strcmp(apcTok[0], "exit")) || (0 == strcmp(apcTok[0], "quit")))
  {
    return -1;
  }
  return dm_cmddm_exec_argv(pstCli, u32TimeoutMs, iTok, apcTok);
}
