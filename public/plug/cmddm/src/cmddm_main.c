/**
 ******************************************************************************
 * @file    cmddm_main.c
 * @brief   cmddm 独立运维控制终端进程入口（四协议直连 + 交互 REPL / 单条脚本 + 退出码 0/1/2）。
 ******************************************************************************
 */

#include "cmd.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DM__CMDDM_LINE_MAX 4096

typedef struct dm__cmddm_cli_cfg
{
  uint16 u16Proto;
  const char *pcHost;
  uint16 u16Port;
  uint32 u32TimeoutMs;
  dm_plug_tls_opt_st stTls;
  int iHasTlsOpt;
  int iShowHelp;
  int iCmdIndex;
} dm__cmddm_cli_cfg_st;

static void dm__cmddm_print_usage(void)
{
  printf("Usage: cmddm [options] [command [args...]]\n"
         "Options:\n"
         "  --proto <tcp|udp|ipc|tls>   transport protocol (default: tcp)\n"
         "  --host <ip|path>            host IP or IPC socket/pipe path (default: 127.0.0.1)\n"
         "  --port <port>               port for tcp/udp/tls (default: 37373)\n"
         "  --timeout <ms>              request timeout in ms (default: 5000)\n"
         "  --ca <pem>                  trusted CA PEM path (TLS)\n"
         "  --cert <pem>                client cert PEM path (mTLS)\n"
         "  --key <pem>                 client private key PEM path (mTLS)\n"
         "  --sni <hostname>            expected server SNI name (TLS)\n"
         "  --insecure                  skip server certificate verification (dev only)\n"
         "  -h, --help                  show this help and exit 0\n\n");
  dm_cmddm_print_help();
  return;
}

static int dm__cmddm_parse_proto(dm_in const char *pcStr, dm_out uint16 *pu16Out)
{
  if (0 == strcmp(pcStr, "tcp"))
  {
    *pu16Out = DM_PLUG_PROTO_TCP;
    return 1;
  }
  if (0 == strcmp(pcStr, "udp"))
  {
    *pu16Out = DM_PLUG_PROTO_UDP;
    return 1;
  }
  if (0 == strcmp(pcStr, "ipc"))
  {
    *pu16Out = DM_PLUG_PROTO_IPC;
    return 1;
  }
  if (0 == strcmp(pcStr, "tls"))
  {
    *pu16Out = DM_PLUG_PROTO_TLS;
    return 1;
  }
  return 0;
}

static int dm__cmddm_parse_u32(dm_in const char *pcStr, dm_in uint32 u32Min, dm_in uint32 u32Max,
                               dm_out uint32 *pu32Out)
{
  char *pcEnd = NULL;
  unsigned long ulVal = strtoul(pcStr, &pcEnd, 10);

  if ((pcEnd == pcStr) || ('\0' != *pcEnd) || (ulVal < (unsigned long)u32Min) ||
      (ulVal > (unsigned long)u32Max))
  {
    return 0;
  }
  *pu32Out = (uint32)ulVal;
  return 1;
}

static int dm__cmddm_parse_cli(dm_in int argc, dm_in char **argv,
                               dm_out dm__cmddm_cli_cfg_st *pstCfg)
{
  int i = 1;
  int iHostSet = 0;

  memset(pstCfg, 0, sizeof(*pstCfg));
  pstCfg->u16Proto = DM_PLUG_PROTO_TCP;
  pstCfg->pcHost = "127.0.0.1";
  pstCfg->u16Port = DM_PLUG_DEFAULT_PORT;
  pstCfg->u32TimeoutMs = DM_PLUG_DEFAULT_TIMEOUT_MS;
  pstCfg->stTls.bVerifyPeer = 1u;
  pstCfg->iCmdIndex = argc;

  while (i < argc)
  {
    const char *pcArg = argv[i];
    if ((0 == strcmp(pcArg, "-h")) || (0 == strcmp(pcArg, "--help")))
    {
      pstCfg->iShowHelp = 1;
      return DM_CMDDM_EXIT_OK;
    }
    if (0 == strcmp(pcArg, "--"))
    {
      pstCfg->iCmdIndex = i + 1;
      break;
    }
    if ('-' != pcArg[0])
    {
      pstCfg->iCmdIndex = i;
      break;
    }
    if ((0 == strcmp(pcArg, "--proto")) && ((i + 1) < argc))
    {
      if (!dm__cmddm_parse_proto(argv[++i], &pstCfg->u16Proto))
      {
        fprintf(stderr, "error: invalid --proto '%s'\n", argv[i]);
        return DM_CMDDM_EXIT_ARG;
      }
    }
    else if ((0 == strcmp(pcArg, "--host")) && ((i + 1) < argc))
    {
      pstCfg->pcHost = argv[++i];
      iHostSet = 1;
    }
    else if ((0 == strcmp(pcArg, "--port")) && ((i + 1) < argc))
    {
      uint32 u32Port = 0u;
      if (!dm__cmddm_parse_u32(argv[++i], 1u, 65535u, &u32Port))
      {
        fprintf(stderr, "error: invalid --port '%s'\n", argv[i]);
        return DM_CMDDM_EXIT_ARG;
      }
      pstCfg->u16Port = (uint16)u32Port;
    }
    else if ((0 == strcmp(pcArg, "--timeout")) && ((i + 1) < argc))
    {
      if (!dm__cmddm_parse_u32(argv[++i], 1u, 600000u, &pstCfg->u32TimeoutMs))
      {
        fprintf(stderr, "error: invalid --timeout '%s'\n", argv[i]);
        return DM_CMDDM_EXIT_ARG;
      }
    }
    else if ((0 == strcmp(pcArg, "--ca")) && ((i + 1) < argc))
    {
      pstCfg->stTls.pcCaPem = argv[++i];
      pstCfg->iHasTlsOpt = 1;
    }
    else if ((0 == strcmp(pcArg, "--cert")) && ((i + 1) < argc))
    {
      pstCfg->stTls.pcCertPem = argv[++i];
      pstCfg->iHasTlsOpt = 1;
    }
    else if ((0 == strcmp(pcArg, "--key")) && ((i + 1) < argc))
    {
      pstCfg->stTls.pcKeyPem = argv[++i];
      pstCfg->iHasTlsOpt = 1;
    }
    else if ((0 == strcmp(pcArg, "--sni")) && ((i + 1) < argc))
    {
      pstCfg->stTls.pcServerName = argv[++i];
      pstCfg->iHasTlsOpt = 1;
    }
    else if (0 == strcmp(pcArg, "--insecure"))
    {
      pstCfg->stTls.bVerifyPeer = 0u;
      pstCfg->iHasTlsOpt = 1;
    }
    else
    {
      fprintf(stderr, "error: unknown or incomplete option '%s'\n", pcArg);
      return DM_CMDDM_EXIT_ARG;
    }
    i++;
  }
  if ((DM_PLUG_PROTO_IPC == pstCfg->u16Proto) && (0 == iHostSet))
  {
    fprintf(stderr, "error: --proto ipc requires explicit --host <socket_or_pipe_path>\n");
    return DM_CMDDM_EXIT_ARG;
  }
  return DM_CMDDM_EXIT_OK;
}

static int dm__cmddm_run_repl(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs)
{
  char acLine[DM__CMDDM_LINE_MAX];

  for (;;)
  {
    printf("dm> ");
    fflush(stdout);
    if (NULL == fgets(acLine, (int)sizeof(acLine), stdin))
    {
      printf("\n");
      break;
    }
    if (-1 == dm_cmddm_exec_line(pstCli, u32TimeoutMs, acLine))
    {
      break;
    }
  }
  return DM_CMDDM_EXIT_OK;
}

int main(int argc, char **argv)
{
  dm__cmddm_cli_cfg_st stCfg;
  dm_plug_client_opt_st stOpt;
  dm_plug_client_t *pstCli = NULL;
  int iRc = DM_CMDDM_EXIT_OK;
  int iOpenErr = DM_PLUG_OK;

#ifdef SIGPIPE
  (void)signal(SIGPIPE, SIG_IGN);
#endif

  iRc = dm__cmddm_parse_cli(argc, argv, &stCfg);
  if (DM_CMDDM_EXIT_OK != iRc)
  {
    return iRc;
  }
  if (0 != stCfg.iShowHelp)
  {
    dm__cmddm_print_usage();
    return DM_CMDDM_EXIT_OK;
  }
  /* 本地 help 命令无需连网直接退出 0 */
  if ((stCfg.iCmdIndex < argc) &&
      ((0 == strcmp(argv[stCfg.iCmdIndex], "help")) || (0 == strcmp(argv[stCfg.iCmdIndex], "?"))))
  {
    dm_cmddm_print_help();
    return DM_CMDDM_EXIT_OK;
  }

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.u16Proto = stCfg.u16Proto;
  stOpt.pcHost = stCfg.pcHost;
  stOpt.u16Port = (DM_PLUG_PROTO_IPC == stCfg.u16Proto) ? 0u : stCfg.u16Port;
  stOpt.u32ConnectMs = stCfg.u32TimeoutMs;
  stOpt.bBgThread = 0;
  if (DM_PLUG_PROTO_TLS == stCfg.u16Proto)
  {
    stOpt.pstTls = &stCfg.stTls;
  }

  pstCli = dm_plug_client_open(&stOpt, &iOpenErr);
  if (NULL == pstCli)
  {
    char acErr[96];
    (void)dm_plug_errno_str(iOpenErr, acErr, sizeof(acErr));
    fprintf(stderr, "error: failed to connect (%d: %s)\n", iOpenErr, acErr);
    return DM_CMDDM_EXIT_ERR;
  }

  if (stCfg.iCmdIndex < argc)
  {
    iRc = dm_cmddm_exec_argv(pstCli, stCfg.u32TimeoutMs, argc - stCfg.iCmdIndex,
                             argv + stCfg.iCmdIndex);
  }
  else
  {
    iRc = dm__cmddm_run_repl(pstCli, stCfg.u32TimeoutMs);
  }
  dm_plug_client_close(pstCli);
  return iRc;
}
