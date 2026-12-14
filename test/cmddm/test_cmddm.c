/**
 ******************************************************************************
 * @file    test_cmddm.c
 * @brief   Wave 2 真实双进程端到端测试：拉起真实 dm_main 进程（独立端口+IPC+mTLS），
 *          通过真实 cmddm 可执行进程逐项实测 TCP/UDP/IPC/TLS 命令与优雅停机退出码。
 ******************************************************************************
 */

#include <plug_client.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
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

#define TEST_CMDDM_PORT 17621
#define TEST_CMDDM_TLS_PORT 17622
#define TEST_DEMO_OP_VER 0x2101u

#if !defined(_WIN32)
static void test__on_persist_conn(dm_io void *pvUser, dm_in int iConnected, dm_in int iErr)
{
  int *piDisconn = (int *)pvUser;
  (void)iErr;
  if ((0 == iConnected) && (NULL != piDisconn))
  {
    (*piDisconn)++;
  }
  return;
}

static void test__persist_expect(dm_io dm_plug_client_t *pstCli, dm_in const char *pcExpect)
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
  TEST_CHECK(0 == stResp.iStatus);
  TEST_CHECK(strlen(pcExpect) == stResp.uLen);
  TEST_CHECK((NULL != stResp.pu8Body) && (0 == memcmp(stResp.pu8Body, pcExpect, stResp.uLen)));
  dm_plug_resp_free(&stResp);
  return;
}
#endif

static int test__run_capture(const char *pcCmd, char *pcOut, size_t uCap)
{
  FILE *fp = NULL;
  size_t uOff = 0u;
  int iSt = -1;

  if ((NULL != pcOut) && (uCap > 0u))
  {
    pcOut[0] = '\0';
  }
#if defined(_WIN32)
  fp = _popen(pcCmd, "r");
#else
  fp = popen(pcCmd, "r");
#endif
  if (NULL == fp)
  {
    return -1;
  }
  while ((NULL != pcOut) && (uOff + 1u < uCap))
  {
    size_t uN = fread(pcOut + uOff, 1u, uCap - 1u - uOff, fp);
    if (0u == uN)
    {
      break;
    }
    uOff += uN;
  }
  if ((NULL != pcOut) && (uCap > 0u))
  {
    pcOut[uOff] = '\0';
  }
#if defined(_WIN32)
  iSt = _pclose(fp);
  return iSt;
#else
  iSt = pclose(fp);
  return WIFEXITED(iSt) ? WEXITSTATUS(iSt) : -1;
#endif
}

#if !defined(_WIN32)
static int test__gen_certs(const char *pcDir)
{
  char acCmd[2048];
  (void)snprintf(acCmd, sizeof(acCmd),
                 "mkdir -p '%s' && cd '%s' && "
                 "openssl req -x509 -newkey rsa:2048 -nodes -keyout ca.key -out ca.pem "
                 "  -days 1 -subj '/CN=DM-E2E-CA' >/dev/null 2>&1 && "
                 "printf 'subjectAltName=DNS:localhost,IP:127.0.0.1\\n' > ext.cnf && "
                 "openssl req -newkey rsa:2048 -nodes -keyout srv.key -out srv.csr "
                 "  -subj '/CN=localhost' >/dev/null 2>&1 && "
                 "openssl x509 -req -in srv.csr -CA ca.pem -CAkey ca.key "
                 "  -CAcreateserial -out srv.pem -days 1 -extfile ext.cnf >/dev/null 2>&1 && "
                 "openssl req -newkey rsa:2048 -nodes -keyout cli.key -out cli.csr "
                 "  -subj '/CN=cmddm-cli' >/dev/null 2>&1 && "
                 "openssl x509 -req -in cli.csr -CA ca.pem -CAkey ca.key "
                 "  -CAcreateserial -out cli.pem -days 1 >/dev/null 2>&1 && "
                 "openssl req -x509 -newkey rsa:2048 -nodes -keyout bad.key -out bad.pem "
                 "  -days 1 -subj '/CN=evil' >/dev/null 2>&1",
                 pcDir, pcDir);
  return (0 == system(acCmd)) ? 0 : -1;
}
#endif

int main(void)
{
  char acCmd[2048];
  char acOut[4096];

  setvbuf(stdout, NULL, _IONBF, 0);
  printf("==== cmddm dual-process E2E tests (Wave 2) ====\n");

#if defined(_WIN32)
  TEST_CASE("cmddm local help (Windows basic)");
  (void)snprintf(acCmd, sizeof(acCmd), "\"%s\" help", CMDDM_BIN);
  TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
  TEST_CHECK(NULL != strstr(acOut, "shutdown"));
#else
  char acDir[256];
#ifdef DM_ENABLE_PROTO_IPC
  char acIpc[320];
#endif
  int iRc = 0;
  pid_t iChild = -1;
  int iWaitTry = 0;
  int iChildStatus = 0;

  (void)snprintf(acDir, sizeof(acDir), "/tmp/dm_cmddm_e2e_%d", (int)getpid());
#ifdef DM_ENABLE_PROTO_IPC
  (void)snprintf(acIpc, sizeof(acIpc), "%s/dm.sock", acDir);
#endif
  TEST_CHECK(0 == test__gen_certs(acDir));

  /* 1) 本地帮助无需联网 */
  TEST_CASE("cmddm: local help & --help exit 0 without dm_main");
  (void)snprintf(acCmd, sizeof(acCmd), "'%s' help 2>&1", CMDDM_BIN);
  TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
  TEST_CHECK(NULL != strstr(acOut, "shutdown --yes"));

  /* 2) 拉起真实 dm_main 进程（TCP+UDP + IPC + mTLS） */
  TEST_CASE("dual-process: spawn real dm_main & run cmddm over TCP / UDP / IPC / mTLS");
  iChild = fork();
  TEST_CHECK(iChild >= 0);
  if (0 == iChild)
  {
    char acPort[16];

    (void)snprintf(acPort, sizeof(acPort), "%d", TEST_CMDDM_PORT);
    (void)setenv("DM_LISTEN_PORT", acPort, 1);
#ifdef DM_ENABLE_PROTO_IPC
    (void)setenv("DM_IPC_PATH", acIpc, 1);
#endif
#ifdef DM_ENABLE_TLS
    {
      char acTlsPort[16];
      char acCert[320];
      char acKey[320];
      char acCa[320];

      (void)snprintf(acTlsPort, sizeof(acTlsPort), "%d", TEST_CMDDM_TLS_PORT);
      (void)snprintf(acCert, sizeof(acCert), "%s/srv.pem", acDir);
      (void)snprintf(acKey, sizeof(acKey), "%s/srv.key", acDir);
      (void)snprintf(acCa, sizeof(acCa), "%s/ca.pem", acDir);
      (void)setenv("DM_TLS_PORT", acTlsPort, 1);
      (void)setenv("DM_TLS_CERT", acCert, 1);
      (void)setenv("DM_TLS_KEY", acKey, 1);
      (void)setenv("DM_TLS_CA", acCa, 1);
      (void)setenv("DM_TLS_VERIFY", "1", 1);
    }
#endif
    execl(DM_MAIN_BIN, DM_MAIN_BIN, (char *)NULL);
    _exit(127);
  }

  /* 轮询等待 dm_main 端口就绪（兼容首次冷启动 / macOS 签名校验延迟，最长约 6s） */
  for (iWaitTry = 0; iWaitTry < 120; iWaitTry++)
  {
    (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d --timeout 500 echo ready 2>&1",
                   CMDDM_BIN, TEST_CMDDM_PORT);
    iRc = test__run_capture(acCmd, acOut, sizeof(acOut));
    if ((0 == iRc) && (NULL != strstr(acOut, "ready")))
    {
      break;
    }
    usleep(50000);
  }
  TEST_CHECK((0 == iRc) && (NULL != strstr(acOut, "ready")));

  /* TCP 全命令验证 */
  (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d version 2>&1", CMDDM_BIN,
                 TEST_CMDDM_PORT);
  TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
  TEST_CHECK(NULL != strstr(acOut, "dm "));

  (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d stat 2>&1", CMDDM_BIN,
                 TEST_CMDDM_PORT);
  TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
  TEST_CHECK(NULL != strstr(acOut, "conns"));

  (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d mem 2>&1", CMDDM_BIN,
                 TEST_CMDDM_PORT);
  TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
  TEST_CHECK(NULL != strstr(acOut, "bad_frees=0"));

  (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d log-level 2 2>&1", CMDDM_BIN,
                 TEST_CMDDM_PORT);
  TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
  TEST_CHECK(NULL != strstr(acOut, "WARN"));

  (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d log-level 1 2>&1", CMDDM_BIN,
                 TEST_CMDDM_PORT);
  TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
  TEST_CHECK(NULL != strstr(acOut, "INFO"));

  /* 参数错误退出码 2（不带 --yes 的 shutdown 与未知命令） */
  (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d shutdown 2>&1", CMDDM_BIN,
                 TEST_CMDDM_PORT);
  TEST_CHECK(2 == test__run_capture(acCmd, acOut, sizeof(acOut)));

  (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d no_such_cmd 2>&1", CMDDM_BIN,
                 TEST_CMDDM_PORT);
  TEST_CHECK(2 == test__run_capture(acCmd, acOut, sizeof(acOut)));

  /* P2-5 回归：--proto ipc 必须显式指定 --host，缺省时退出码 2 */
  (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto ipc echo x 2>&1", CMDDM_BIN);
  TEST_CHECK(2 == test__run_capture(acCmd, acOut, sizeof(acOut)));

  /* UDP 验证 */
#ifdef DM_ENABLE_PROTO_UDP
  (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto udp --port %d echo udp_ok 2>&1", CMDDM_BIN,
                 TEST_CMDDM_PORT);
  TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
  TEST_CHECK(NULL != strstr(acOut, "udp_ok"));
#endif

  /* IPC 验证 */
#ifdef DM_ENABLE_PROTO_IPC
  (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto ipc --host '%s' echo ipc_ok 2>&1", CMDDM_BIN,
                 acIpc);
  TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
  TEST_CHECK(NULL != strstr(acOut, "ipc_ok"));
#endif

  /* TLS + mTLS + 错证拒收验证 */
#ifdef DM_ENABLE_TLS
  (void)snprintf(acCmd, sizeof(acCmd),
                 "'%s' --proto tls --port %d --ca '%s/ca.pem' --cert '%s/cli.pem' "
                 "--key '%s/cli.key' --sni localhost echo mtls_ok 2>&1",
                 CMDDM_BIN, TEST_CMDDM_TLS_PORT, acDir, acDir, acDir);
  TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
  TEST_CHECK(NULL != strstr(acOut, "mtls_ok"));

  (void)snprintf(acCmd, sizeof(acCmd),
                 "'%s' --proto tls --port %d --ca '%s/ca.pem' --cert '%s/bad.pem' "
                 "--key '%s/bad.key' --sni localhost --timeout 1500 echo evil 2>&1",
                 CMDDM_BIN, TEST_CMDDM_TLS_PORT, acDir, acDir, acDir);
  TEST_CHECK(1 == test__run_capture(acCmd, acOut, sizeof(acOut)));
#endif

  /* 热升级全链路：一条持久长连接全程在线，期间通过 cmddm 执行 mod-load v1 -> mod-reload v2 ->
   * mod-list -> mod-unload */
  TEST_CASE("dual-process hot-reload: persistent client 0-disconnect v1 -> v2 + mod-list/unload");
  {
    dm_plug_client_opt_st stOpt;
    dm_plug_client_t *pstPersist = NULL;
    int iDisconn = 0;
    int iErr = 0;

    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.u16Proto = DM_PLUG_PROTO_TCP;
    stOpt.pcHost = "127.0.0.1";
    stOpt.u16Port = (uint16)TEST_CMDDM_PORT;
    stOpt.pfOnConn = test__on_persist_conn;
    stOpt.pvUser = &iDisconn;
    pstPersist = dm_plug_client_open(&stOpt, &iErr);
    TEST_CHECK((NULL != pstPersist) && (DM_PLUG_OK == iErr));

    (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d mod-load '%s' 2>&1", CMDDM_BIN,
                   TEST_CMDDM_PORT, DM_MOD_V1_PATH);
    TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
    test__persist_expect(pstPersist, "v1");

    (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d mod-reload demo '%s' 2>&1",
                   CMDDM_BIN, TEST_CMDDM_PORT, DM_MOD_V2_PATH);
    TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
    test__persist_expect(pstPersist, "v2");
    TEST_CHECK(0 == iDisconn);

    (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d mod-list 2>&1", CMDDM_BIN,
                   TEST_CMDDM_PORT);
    TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
    TEST_CHECK((NULL != strstr(acOut, "demo")) && (NULL != strstr(acOut, "2.0.0")) &&
               (NULL != strstr(acOut, "ACTIVE")));

    (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d mod-unload demo 2>&1",
                   CMDDM_BIN, TEST_CMDDM_PORT);
    TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));

    (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d mod-list 2>&1", CMDDM_BIN,
                   TEST_CMDDM_PORT);
    TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
    TEST_CHECK(NULL != strstr(acOut, "no dynamic modules loaded"));

    dm_plug_client_close(pstPersist);
  }

  /* 优雅 Drain 冷重启停机 + 校验 dm_main 真实退出码 75 (DM_EXIT_RESTART) */
  TEST_CASE("dual-process cold-upgrade: shutdown --yes --restart -> dm_main exits 75");
  (void)snprintf(acCmd, sizeof(acCmd), "'%s' --proto tcp --port %d shutdown --yes --restart 2>&1",
                 CMDDM_BIN, TEST_CMDDM_PORT);
  TEST_CHECK(0 == test__run_capture(acCmd, acOut, sizeof(acOut)));
  TEST_CHECK(NULL != strstr(acOut, "exit_code=75"));

  if (iChild > 0)
  {
    TEST_CHECK(iChild == waitpid(iChild, &iChildStatus, 0));
    TEST_CHECK(WIFEXITED(iChildStatus) && (75 == WEXITSTATUS(iChildStatus)));
  }

  (void)snprintf(acCmd, sizeof(acCmd), "rm -rf '%s'", acDir);
  iRc = system(acCmd);
  (void)iRc;
#endif

  printf("==== %d passed, %d failed ====\n", g_iPass, g_iFail);
  return (g_iFail > 0) ? 1 : 0;
}
