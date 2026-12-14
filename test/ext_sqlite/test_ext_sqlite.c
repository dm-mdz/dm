/**
 ******************************************************************************
 * @file    test_ext_sqlite.c
 * @brief   DM 可选扩展 dm_ext_sqlite（DM_EXT_SQLITE=ON）全量单元测试。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/mem.h>
#include <dm/sqlite.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_iFail = 0;

#define TEST_CHECK(cond, msg)                                                                      \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));                            \
      g_iFail++;                                                                                   \
      return;                                                                                      \
    }                                                                                              \
  } while (0)

#define TEST_CHECK_INT(got, exp, msg)                                                              \
  do                                                                                               \
  {                                                                                                \
    int iGot_ = (got);                                                                             \
    int iExp_ = (exp);                                                                             \
    if (iGot_ != iExp_)                                                                            \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (got=%d exp=%d)\n", __FILE__, __LINE__, (msg), iGot_,      \
              iExp_);                                                                              \
      g_iFail++;                                                                                   \
      return;                                                                                      \
    }                                                                                              \
  } while (0)

static void test_unlink_file(const char *pcPath)
{
  dm_fs_st stReq;

  memset(&stReq, 0, sizeof(stReq));
  (void)dm_fs_unlink(NULL, &stReq, pcPath, NULL);
  dm_fs_req_cleanup(&stReq);
  return;
}

static void test_cleanup_db_files(const char *pcBase)
{
  char acBuf[512];

  test_unlink_file(pcBase);
  (void)snprintf(acBuf, sizeof(acBuf), "%s-wal", pcBase);
  test_unlink_file(acBuf);
  (void)snprintf(acBuf, sizeof(acBuf), "%s-shm", pcBase);
  test_unlink_file(acBuf);
  (void)snprintf(acBuf, sizeof(acBuf), "%s.tmp", pcBase);
  test_unlink_file(acBuf);
  return;
}

static int test_query_single_text(dm_db_st *pstDb, const char *pcSql, char *pcOut, size_t uCap)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb, pcSql, &pstStmt);
  const char *pcTxt = NULL;

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  pcTxt = dm_db_col_text(pstStmt, 0);
  if (NULL != pcTxt)
  {
    (void)snprintf(pcOut, uCap, "%s", pcTxt);
  }
  else if (uCap > 0u)
  {
    pcOut[0] = '\0';
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static int test_query_single_int64(dm_db_st *pstDb, const char *pcSql, int64 *pi64Out)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = dm_db_prep(pstDb, pcSql, &pstStmt);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstStmt);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  *pi64Out = dm_db_col_int64(pstStmt, 0);
  dm_db_finalize(pstStmt);
  return DM_OK;
}

typedef struct test_tx_ctx
{
  uint32 u32Done;
  uint32 u32Errs;
  uint32 u32InLoop;
  uint32 u32Target;
} test_tx_ctx_st;

static int test_tx_insert_job(dm_db_st *pstDb, void *pvUser)
{
  static const char *const s_pcIns = "INSERT INTO items(val) VALUES (?1);";
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  (void)pvUser;
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, s_pcIns, &pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  iRc = dm_db_bind_int(pstStmt, 1, 42);
  if (DM_OK == iRc)
  {
    iRc = dm_db_step(pstStmt);
  }
  dm_db_finalize(pstStmt);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  return dm_db_commit(pstDb);
}

static void test_tx_done(int iRc, void *pvUser)
{
  test_tx_ctx_st *pstCtx = (test_tx_ctx_st *)pvUser;

  if (DM_OK != iRc)
  {
    pstCtx->u32Errs++;
  }
  if (DM_TRUE == dm_in_loop())
  {
    pstCtx->u32InLoop++;
  }
  pstCtx->u32Done++;
  if (pstCtx->u32Done >= pstCtx->u32Target)
  {
    dm_stop(dm_default_loop());
  }
  return;
}

typedef struct test_count_ctx
{
  int64 i64Count;
  int iRc;
  bool_t bDone;
} test_count_ctx_st;

static int test_count_items_job(dm_db_st *pstDb, void *pvUser)
{
  test_count_ctx_st *pstCtx = (test_count_ctx_st *)pvUser;

  pstCtx->iRc = test_query_single_int64(pstDb, "SELECT COUNT(*) FROM items;", &pstCtx->i64Count);
  return pstCtx->iRc;
}

static void test_count_done(int iRc, void *pvUser)
{
  test_count_ctx_st *pstCtx = (test_count_ctx_st *)pvUser;

  pstCtx->iRc = iRc;
  pstCtx->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
  return;
}

static void test_tc_dm_016_wal_fk_fts5_serial(const char *pcDbPath)
{
  dm_db_st *pstInit = NULL;
  char acMode[64];
  int64 i64Val = 0;
  int iRc = DM_OK;
  test_tx_ctx_st stTx;
  test_count_ctx_st stCnt;
  dm_db_stats_st stStats;
  uint32 u32I = 0u;

  test_cleanup_db_files(pcDbPath);
  dm_set_init_phase(DM_TRUE);
  iRc = dm_db_open(pcDbPath);
  TEST_CHECK_INT(iRc, DM_OK, "TC-DM-016: dm_db_open failed");
  pstInit = dm_db_init_handle();
  TEST_CHECK(NULL != pstInit, "TC-DM-016: dm_db_init_handle NULL in init phase");

  memset(acMode, 0, sizeof(acMode));
  TEST_CHECK_INT(test_query_single_text(pstInit, "PRAGMA journal_mode;", acMode, sizeof(acMode)),
                 DM_OK, "TC-DM-016: query journal_mode");
  TEST_CHECK(0 == strcmp(acMode, "wal"), "TC-DM-016: journal_mode != wal");
  TEST_CHECK_INT(test_query_single_int64(pstInit, "PRAGMA synchronous;", &i64Val), DM_OK,
                 "TC-DM-016: query synchronous");
  TEST_CHECK(1 == i64Val, "TC-DM-016: synchronous != NORMAL(1)");
  TEST_CHECK_INT(test_query_single_int64(pstInit, "PRAGMA busy_timeout;", &i64Val), DM_OK,
                 "TC-DM-016: query busy_timeout");
  TEST_CHECK(5000 == i64Val, "TC-DM-016: busy_timeout != 5000");
  TEST_CHECK_INT(test_query_single_int64(pstInit, "PRAGMA foreign_keys;", &i64Val), DM_OK,
                 "TC-DM-016: query foreign_keys");
  TEST_CHECK(1 == i64Val, "TC-DM-016: foreign_keys != 1");
  TEST_CHECK_INT(test_query_single_int64(pstInit, "PRAGMA temp_store;", &i64Val), DM_OK,
                 "TC-DM-016: query temp_store");
  TEST_CHECK(2 == i64Val, "TC-DM-016: temp_store != MEMORY(2)");
  TEST_CHECK_INT(test_query_single_int64(pstInit, "PRAGMA cache_size;", &i64Val), DM_OK,
                 "TC-DM-016: query cache_size");
  TEST_CHECK(-16384 == i64Val, "TC-DM-016: cache_size != -16384");

  TEST_CHECK_INT(dm_db_exec(pstInit,
                            "CREATE TABLE items(id INTEGER PRIMARY KEY AUTOINCREMENT, val INT);"
                            "CREATE TABLE parents(id INTEGER PRIMARY KEY);"
                            "CREATE TABLE children(id INTEGER PRIMARY KEY, "
                            "pid INTEGER NOT NULL REFERENCES parents(id));"
                            "CREATE VIRTUAL TABLE docs_fts USING fts5(title, body);"),
                 DM_OK, "TC-DM-016: create tables + fts5");

  iRc = dm_db_exec(pstInit, "INSERT INTO children(id, pid) VALUES (1, 999);");
  TEST_CHECK_INT(iRc, DM_DB_CONSTRAINT, "TC-DM-016: FK violation must return DM_DB_CONSTRAINT");

  TEST_CHECK_INT(dm_db_exec(pstInit, "INSERT INTO docs_fts(title, body) VALUES "
                                     "('dm guide', 'sqlite wal engine'),"
                                     "('other', 'plain text note');"),
                 DM_OK, "TC-DM-016: fts5 insert");
  TEST_CHECK_INT(
      test_query_single_int64(
          pstInit, "SELECT COUNT(*) FROM docs_fts WHERE docs_fts MATCH 'sqlite';", &i64Val),
      DM_OK, "TC-DM-016: fts5 MATCH query");
  TEST_CHECK(1 == i64Val, "TC-DM-016: fts5 MATCH expected 1 hit");

  dm_set_init_phase(DM_FALSE);
  TEST_CHECK(NULL == dm_db_init_handle(), "TC-DM-016: init_handle must be NULL after init phase");

  memset(&stTx, 0, sizeof(stTx));
  stTx.u32Target = 1000u;
  for (u32I = 0u; u32I < 1000u; u32I++)
  {
    TEST_CHECK_INT(dm_db_submit(test_tx_insert_job, test_tx_done, &stTx), DM_OK,
                   "TC-DM-016: submit 1000 serial jobs");
  }
  while (stTx.u32Done < 1000u)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  TEST_CHECK(0u == stTx.u32Errs, "TC-DM-016: 1000 tx errors > 0");
  TEST_CHECK(1000u == stTx.u32InLoop, "TC-DM-016: done callbacks must run on main loop thread");

  memset(&stCnt, 0, sizeof(stCnt));
  TEST_CHECK_INT(dm_db_submit(test_count_items_job, test_count_done, &stCnt), DM_OK,
                 "TC-DM-016: submit count query");
  while (DM_FALSE == stCnt.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  TEST_CHECK_INT(stCnt.iRc, DM_OK, "TC-DM-016: count query rc");
  TEST_CHECK(1000 == stCnt.i64Count, "TC-DM-016: item count != 1000");

  dm_db_stats_get(&stStats);
  TEST_CHECK(1001u == stStats.u64JobsSubmitted, "TC-DM-016: stats submitted");
  TEST_CHECK(1001u == stStats.u64JobsCompleted, "TC-DM-016: stats completed");
  TEST_CHECK(0u == stStats.u64JobsRejected, "TC-DM-016: stats rejected");
  return;
}

typedef struct test_gate_ctx
{
  dm_mutex_t stLock;
  dm_cond_t stCond;
  bool_t bEntered;
  bool_t bRelease;
  uint32 u32Done;
  uint32 u32Target;
} test_gate_ctx_st;

static int test_gate_block_job(dm_db_st *pstDb, void *pvUser)
{
  test_gate_ctx_st *pstGate = (test_gate_ctx_st *)pvUser;

  (void)pstDb;
  dm_mutex_lock(&pstGate->stLock);
  pstGate->bEntered = DM_TRUE;
  dm_cond_signal(&pstGate->stCond);
  while (DM_FALSE == pstGate->bRelease)
  {
    dm_cond_wait(&pstGate->stCond, &pstGate->stLock);
  }
  dm_mutex_unlock(&pstGate->stLock);
  return DM_OK;
}

static int test_noop_job(dm_db_st *pstDb, void *pvUser)
{
  (void)pstDb;
  (void)pvUser;
  return DM_OK;
}

static void test_gate_done(int iRc, void *pvUser)
{
  test_gate_ctx_st *pstGate = (test_gate_ctx_st *)pvUser;

  (void)iRc;
  pstGate->u32Done++;
  if (pstGate->u32Done >= pstGate->u32Target)
  {
    dm_stop(dm_default_loop());
  }
  return;
}

typedef struct test_uniq_ctx
{
  int iRc;
  bool_t bDone;
} test_uniq_ctx_st;

static int test_unique_conflict_job(dm_db_st *pstDb, void *pvUser)
{
  int iRc = dm_db_exec(pstDb, "CREATE TABLE uniq_t(k TEXT UNIQUE);"
                              "INSERT INTO uniq_t(k) VALUES ('dup');");

  (void)pvUser;
  if (DM_OK != iRc)
  {
    return iRc;
  }
  return dm_db_exec(pstDb, "INSERT INTO uniq_t(k) VALUES ('dup');");
}

static void test_uniq_done(int iRc, void *pvUser)
{
  test_uniq_ctx_st *pstCtx = (test_uniq_ctx_st *)pvUser;

  pstCtx->iRc = iRc;
  pstCtx->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
  return;
}

static void test_tc_dm_017_guard_backpressure_constraint(void)
{
  dm_db_st *pstSaved = NULL;
  dm_stmt_st *pstStmt = NULL;
  test_gate_ctx_st stGate;
  test_uniq_ctx_st stUniq;
  dm_db_stats_st stStats;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  /* 1) 主线程非 init 阶段直接调用 DB 接口必须返回 DM_PERM(-100008) */
  dm_set_init_phase(DM_TRUE);
  pstSaved = dm_db_init_handle();
  dm_set_init_phase(DM_FALSE);
  TEST_CHECK(NULL != pstSaved, "TC-DM-017: saved db handle");
  TEST_CHECK_INT(dm_db_exec(pstSaved, "SELECT 1;"), DM_PERM,
                 "TC-DM-017: main-thread exec must return DM_PERM");
  TEST_CHECK_INT(dm_db_prep(pstSaved, "SELECT 1;", &pstStmt), DM_PERM,
                 "TC-DM-017: main-thread prep must return DM_PERM");
  TEST_CHECK_INT(dm_db_backup(pstSaved, "/tmp/dm_unused_bak.db"), DM_PERM,
                 "TC-DM-017: main-thread backup must return DM_PERM");

  /* 2) 4096 队列背压：先阻塞 worker，塞满 4096，第 4097 必返 DM_BUSY */
  memset(&stGate, 0, sizeof(stGate));
  TEST_CHECK_INT(dm_mutex_init(&stGate.stLock), DM_OK, "TC-DM-017: mutex init");
  TEST_CHECK_INT(dm_cond_init(&stGate.stCond), DM_OK, "TC-DM-017: cond init");
  stGate.u32Target = DM_DB_QUEUE_MAX + 1u;

  TEST_CHECK_INT(dm_db_submit(test_gate_block_job, test_gate_done, &stGate), DM_OK,
                 "TC-DM-017: submit gate blocker");
  dm_mutex_lock(&stGate.stLock);
  while (DM_FALSE == stGate.bEntered)
  {
    dm_cond_wait(&stGate.stCond, &stGate.stLock);
  }
  dm_mutex_unlock(&stGate.stLock);

  for (u32I = 0u; u32I < DM_DB_QUEUE_MAX; u32I++)
  {
    iRc = dm_db_submit(test_noop_job, test_gate_done, &stGate);
    TEST_CHECK_INT(iRc, DM_OK, "TC-DM-017: fill 4096 queue slots");
  }
  iRc = dm_db_submit(test_noop_job, NULL, NULL);
  TEST_CHECK_INT(iRc, DM_BUSY, "TC-DM-017: 4097th submit must return DM_BUSY");

  dm_db_stats_get(&stStats);
  TEST_CHECK(1u == stStats.u64JobsRejected, "TC-DM-017: u64JobsRejected == 1");
  TEST_CHECK(DM_DB_QUEUE_MAX == stStats.u32QueuePeak, "TC-DM-017: u32QueuePeak == 4096");

  dm_mutex_lock(&stGate.stLock);
  stGate.bRelease = DM_TRUE;
  dm_cond_broadcast(&stGate.stCond);
  dm_mutex_unlock(&stGate.stLock);

  while (stGate.u32Done < stGate.u32Target)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  dm_cond_destroy(&stGate.stCond);
  dm_mutex_destroy(&stGate.stLock);

  /* 3) UNIQUE 约束冲突映射 DM_DB_CONSTRAINT(-100028) */
  memset(&stUniq, 0, sizeof(stUniq));
  TEST_CHECK_INT(dm_db_submit(test_unique_conflict_job, test_uniq_done, &stUniq), DM_OK,
                 "TC-DM-017: submit unique test");
  while (DM_FALSE == stUniq.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  TEST_CHECK_INT(stUniq.iRc, DM_DB_CONSTRAINT, "TC-DM-017: UNIQUE conflict -> DM_DB_CONSTRAINT");
  return;
}

typedef struct test_mig_ctx
{
  const char *pcBakPath;
  int iRcFirst;
  int iRcSecond;
  int iRcFail;
  int iRcDowngrade;
  int iRcBackup;
  int64 i64VerA;
  int64 i64VerFail;
  int64 i64BadTableExists;
  bool_t bDone;
} test_mig_ctx_st;

static int test_migrate_and_backup_job(dm_db_st *pstDb, void *pvUser)
{
  static const char *const s_apcV3[] = {
      "CREATE TABLE mig_a1(id INTEGER PRIMARY KEY);",
      "CREATE TABLE mig_a2(id INTEGER PRIMARY KEY);",
      "INSERT INTO mig_a1(id) VALUES (101);",
  };
  static const char *const s_apcFail[] = {
      "CREATE TABLE mig_ok(id INTEGER PRIMARY KEY);",
      "CREATE TABLE mig_half(id INTEGER PRIMARY KEY); SYNTAX ERROR HERE;",
  };
  test_mig_ctx_st *pstCtx = (test_mig_ctx_st *)pvUser;

  pstCtx->iRcFirst = dm_db_migrate(pstDb, "mod_a", s_apcV3, 3u);
  pstCtx->iRcSecond = dm_db_migrate(pstDb, "mod_a", s_apcV3, 3u);
  (void)test_query_single_int64(pstDb, "SELECT ver FROM dm_schema_version WHERE mod = 'mod_a';",
                                &pstCtx->i64VerA);

  pstCtx->iRcFail = dm_db_migrate(pstDb, "mod_fail", s_apcFail, 2u);
  (void)test_query_single_int64(pstDb, "SELECT ver FROM dm_schema_version WHERE mod = 'mod_fail';",
                                &pstCtx->i64VerFail);
  (void)test_query_single_int64(pstDb,
                                "SELECT COUNT(*) FROM sqlite_master WHERE name = 'mig_half';",
                                &pstCtx->i64BadTableExists);

  pstCtx->iRcDowngrade = dm_db_migrate(pstDb, "mod_a", s_apcV3, 2u);
  pstCtx->iRcBackup = dm_db_backup(pstDb, pstCtx->pcBakPath);
  return DM_OK;
}

static void test_mig_done(int iRc, void *pvUser)
{
  test_mig_ctx_st *pstCtx = (test_mig_ctx_st *)pvUser;

  (void)iRc;
  pstCtx->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
  return;
}

typedef struct test_drain_ctx
{
  uint32 u32Done;
  uint32 u32Errs;
} test_drain_ctx_st;

static void test_drain_done(int iRc, void *pvUser)
{
  test_drain_ctx_st *pstCtx = (test_drain_ctx_st *)pvUser;

  if (DM_OK != iRc)
  {
    pstCtx->u32Errs++;
  }
  pstCtx->u32Done++;
  return;
}

typedef struct test_verify_bak_ctx
{
  char acIntegrity[64];
  int64 i64MigRow;
  int iRc;
  bool_t bDone;
} test_verify_bak_ctx_st;

static int test_verify_bak_job(dm_db_st *pstDb, void *pvUser)
{
  test_verify_bak_ctx_st *pstCtx = (test_verify_bak_ctx_st *)pvUser;
  int iRc = test_query_single_text(pstDb, "PRAGMA integrity_check;", pstCtx->acIntegrity,
                                   sizeof(pstCtx->acIntegrity));

  if (DM_OK != iRc)
  {
    pstCtx->iRc = iRc;
    return iRc;
  }
  pstCtx->iRc =
      test_query_single_int64(pstDb, "SELECT id FROM mig_a1 LIMIT 1;", &pstCtx->i64MigRow);
  return pstCtx->iRc;
}

static void test_verify_bak_done(int iRc, void *pvUser)
{
  test_verify_bak_ctx_st *pstCtx = (test_verify_bak_ctx_st *)pvUser;

  pstCtx->iRc = iRc;
  pstCtx->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
  return;
}

static void test_tc_dm_018_migrate_backup_drain(const char *pcDbPath, const char *pcBakPath)
{
  test_mig_ctx_st stMig;
  test_drain_ctx_st stDrain;
  test_verify_bak_ctx_st stBak;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  test_cleanup_db_files(pcBakPath);
  memset(&stMig, 0, sizeof(stMig));
  stMig.pcBakPath = pcBakPath;

  TEST_CHECK_INT(dm_db_submit(test_migrate_and_backup_job, test_mig_done, &stMig), DM_OK,
                 "TC-DM-018: submit migrate+backup");
  while (DM_FALSE == stMig.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }

  TEST_CHECK_INT(stMig.iRcFirst, DM_OK, "TC-DM-018: first migrate");
  TEST_CHECK_INT(stMig.iRcSecond, DM_OK, "TC-DM-018: second idempotent migrate");
  TEST_CHECK(3 == stMig.i64VerA, "TC-DM-018: mod_a ver == 3");
  TEST_CHECK(DM_OK != stMig.iRcFail, "TC-DM-018: bad step must fail");
  TEST_CHECK(1 == stMig.i64VerFail, "TC-DM-018: mod_fail rollback stays at ver 1");
  TEST_CHECK(0 == stMig.i64BadTableExists, "TC-DM-018: failed step table rolled back");
  TEST_CHECK_INT(stMig.iRcDowngrade, DM_DB_CORRUPT,
                 "TC-DM-018: downgrade must return DM_DB_CORRUPT");
  TEST_CHECK_INT(stMig.iRcBackup, DM_OK, "TC-DM-018: online backup");

  /* 优雅关闭排空 50 笔在途任务，关闭后再 submit 必返 DM_LINK_ERR_STATE */
  memset(&stDrain, 0, sizeof(stDrain));
  for (u32I = 0u; u32I < 50u; u32I++)
  {
    TEST_CHECK_INT(dm_db_submit(test_tx_insert_job, test_drain_done, &stDrain), DM_OK,
                   "TC-DM-018: submit 50 draining jobs");
  }
  dm_db_close();
  TEST_CHECK(50u == stDrain.u32Done, "TC-DM-018: all 50 in-flight jobs must finish on close");
  TEST_CHECK(0u == stDrain.u32Errs, "TC-DM-018: draining jobs 0 errors");

  iRc = dm_db_submit(test_noop_job, NULL, NULL);
  TEST_CHECK_INT(iRc, DM_LINK_ERR_STATE, "TC-DM-018: submit after close -> DM_LINK_ERR_STATE");

  /* 重新打开热备文件并做 integrity_check */
  TEST_CHECK_INT(dm_db_open(pcBakPath), DM_OK, "TC-DM-018: open backup db");
  memset(&stBak, 0, sizeof(stBak));
  TEST_CHECK_INT(dm_db_submit(test_verify_bak_job, test_verify_bak_done, &stBak), DM_OK,
                 "TC-DM-018: submit integrity_check");
  while (DM_FALSE == stBak.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  dm_db_close();

  TEST_CHECK_INT(stBak.iRc, DM_OK, "TC-DM-018: backup query rc");
  TEST_CHECK(0 == strcmp(stBak.acIntegrity, "ok"), "TC-DM-018: backup integrity_check == ok");
  TEST_CHECK(101 == stBak.i64MigRow, "TC-DM-018: backup contains migrated row");

  test_cleanup_db_files(pcDbPath);
  test_cleanup_db_files(pcBakPath);
  return;
}

typedef struct test_reuse_sql_ctx
{
  int64 i64Val1;
  int64 i64Val2;
  int64 i64Val3;
  int iRcNullMig;
  int64 i64NullVer;
  int iRc;
  bool_t bDone;
} test_reuse_sql_ctx_st;

static int test_reuse_sql_job(dm_db_st *pstDb, void *pvUser)
{
  static const char *const s_apcWithNull[] = {
      "CREATE TABLE mig_should_not_exist(id INTEGER PRIMARY KEY);",
      NULL,
  };
  test_reuse_sql_ctx_st *pstCtx = (test_reuse_sql_ctx_st *)pvUser;
  char acSql[128];
  int iRc = DM_OK;

  /* 复用同一块栈缓冲区指针写两条不同 SQL，严禁缓存裸指针短路导致错执行 */
  (void)snprintf(acSql, sizeof(acSql), "SELECT 111;");
  iRc = test_query_single_int64(pstDb, acSql, &pstCtx->i64Val1);
  if (DM_OK != iRc)
  {
    pstCtx->iRc = iRc;
    return iRc;
  }
  (void)snprintf(acSql, sizeof(acSql), "SELECT 222;");
  iRc = test_query_single_int64(pstDb, acSql, &pstCtx->i64Val2);
  if (DM_OK != iRc)
  {
    pstCtx->iRc = iRc;
    return iRc;
  }
  (void)snprintf(acSql, sizeof(acSql), "SELECT 111;");
  iRc = test_query_single_int64(pstDb, acSql, &pstCtx->i64Val3);
  if (DM_OK != iRc)
  {
    pstCtx->iRc = iRc;
    return iRc;
  }

  /* 迁移预检：数组含 NULL 必须前置返 DM_INVALID 且 0 表创建 */
  pstCtx->iRcNullMig = dm_db_migrate(pstDb, "mod_null", s_apcWithNull, 2u);
  (void)test_query_single_int64(
      pstDb, "SELECT COUNT(*) FROM sqlite_master WHERE name = 'mig_should_not_exist';",
      &pstCtx->i64NullVer);
  pstCtx->iRc = DM_OK;
  return DM_OK;
}

static void test_reuse_sql_done(int iRc, void *pvUser)
{
  test_reuse_sql_ctx_st *pstCtx = (test_reuse_sql_ctx_st *)pvUser;

  pstCtx->iRc = iRc;
  pstCtx->bDone = DM_TRUE;
  dm_stop(dm_default_loop());
  return;
}

typedef struct test_inflight_ctx
{
  uint32 u32Done;
  uint32 u32Target;
} test_inflight_ctx_st;

static void test_inflight_done(int iRc, void *pvUser)
{
  test_inflight_ctx_st *pstCtx = (test_inflight_ctx_st *)pvUser;

  (void)iRc;
  pstCtx->u32Done++;
  if ((pstCtx->u32Target > 0u) && (pstCtx->u32Done >= pstCtx->u32Target))
  {
    dm_stop(dm_default_loop());
  }
  return;
}

static void test_reentrant_close_done(int iRc, void *pvUser)
{
  uint32 *pu32Cnt = (uint32 *)pvUser;

  (void)iRc;
  (*pu32Cnt)++;
  /* 模拟在 pfDone 回调内部重入调用 dm_db_close()：必须安全无副作用且不嵌套 dm_run */
  dm_db_close();
  return;
}

static void test_tc_dm_redteam_regressions(const char *pcDbPath)
{
  test_reuse_sql_ctx_st stReuse;
  test_inflight_ctx_st stInf;
  uint32 u32Accepted = 0u;
  uint32 u32Rejected = 0u;
  uint32 u32ReentDone = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  test_cleanup_db_files(pcDbPath);
  TEST_CHECK_INT(dm_db_open(pcDbPath), DM_OK, "REG: open db for redteam regressions");

  /* 1) P0-2 + P2-4：栈缓冲复用写不同 SQL 不串语句 + 迁移预检 NULL 不留半成品 */
  memset(&stReuse, 0, sizeof(stReuse));
  TEST_CHECK_INT(dm_db_submit(test_reuse_sql_job, test_reuse_sql_done, &stReuse), DM_OK,
                 "REG-P0-2: submit stack-buffer reuse test");
  while (DM_FALSE == stReuse.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  TEST_CHECK_INT(stReuse.iRc, DM_OK, "REG-P0-2: reuse sql rc");
  TEST_CHECK(111 == stReuse.i64Val1, "REG-P0-2: first sql == 111");
  TEST_CHECK(222 == stReuse.i64Val2, "REG-P0-2: reused buffer second sql == 222");
  TEST_CHECK(111 == stReuse.i64Val3, "REG-P0-2: cached first sql == 111");
  TEST_CHECK_INT(stReuse.iRcNullMig, DM_INVALID, "REG-P2-4: NULL migrate SQL -> DM_INVALID");
  TEST_CHECK(0 == stReuse.i64NullVer, "REG-P2-4: NULL precheck created 0 tables");

  /* 2) P0-3：主线程不消费 done 队列持续投递，总在途背压拦截 DM_BUSY 且 0 丢回调 */
  memset(&stInf, 0, sizeof(stInf));
  for (u32I = 0u; u32I < (DM_DB_QUEUE_MAX + 256u); u32I++)
  {
    iRc = dm_db_submit(test_noop_job, test_inflight_done, &stInf);
    if (DM_OK == iRc)
    {
      u32Accepted++;
    }
    else
    {
      TEST_CHECK_INT(iRc, DM_BUSY, "REG-P0-3: backpressure must return DM_BUSY");
      u32Rejected++;
    }
  }
  TEST_CHECK(u32Accepted > 0u, "REG-P0-3: accepted > 0");
  TEST_CHECK(u32Rejected > 0u, "REG-P0-3: backpressure triggered DM_BUSY");
  stInf.u32Target = u32Accepted;
  while (stInf.u32Done < u32Accepted)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  TEST_CHECK(stInf.u32Done == u32Accepted, "REG-P0-3: 0 dropped pfDone callbacks");

  /* 3) P1-7：pfDone 内重入 dm_db_close 与关闭后重复 dm_db_close 均绝对安全 */
  for (u32I = 0u; u32I < 10u; u32I++)
  {
    TEST_CHECK_INT(dm_db_submit(test_noop_job, test_reentrant_close_done, &u32ReentDone), DM_OK,
                   "REG-P1-7: submit reentrant close jobs");
  }
  dm_db_close();
  dm_db_close();
  TEST_CHECK(10u == u32ReentDone, "REG-P1-7: all 10 reentrant-close callbacks executed safely");

  test_cleanup_db_files(pcDbPath);
  return;
}

typedef struct test_dm011_suite
{
  const char *pcDbPath;
  uint32 u32Done;
  uint32 u32Freed;
  uint32 u32Rejected;
  int iReopenRc;
  bool_t bReopenInDone;
} test_dm011_suite_st;

typedef struct test_dm011_node
{
  test_dm011_suite_st *pstSuite;
  bool_t bTriggerClose;
} test_dm011_node_st;

static void test_dm011_wait_completed(uint64 u64Target)
{
  dm_db_stats_st stStats;
  uint32 u32Spin = 0u;

  for (u32Spin = 0u; u32Spin < 5000u; u32Spin++)
  {
    dm_db_stats_get(&stStats);
    if (stStats.u64JobsCompleted >= u64Target)
    {
      break;
    }
    dm_sleep(1u);
  }
  return;
}

static void test_dm011_close_in_done(int iRc, void *pvUser)
{
  test_dm011_node_st *pstNode = (test_dm011_node_st *)pvUser;
  test_dm011_suite_st *pstSuite = pstNode->pstSuite;

  (void)iRc;
  pstSuite->u32Done++;
  if (DM_TRUE == pstNode->bTriggerClose)
  {
    dm_db_close();
    dm_db_close();
    if (DM_LINK_ERR_STATE == dm_db_submit(test_noop_job, NULL, NULL))
    {
      pstSuite->u32Rejected++;
    }
    if (DM_TRUE == pstSuite->bReopenInDone)
    {
      pstSuite->iReopenRc = dm_db_open(pstSuite->pcDbPath);
    }
    dm_stop(dm_default_loop());
  }
  else
  {
    /* 在 dm_db_close() 排空期回调内再次调用 close/submit 均须安全无崩溃 */
    if (DM_LINK_ERR_STATE == dm_db_submit(test_noop_job, NULL, NULL))
    {
      pstSuite->u32Rejected++;
    }
    dm_db_close();
  }
  pstSuite->u32Freed++;
  dm_free_tag(pstNode);
  return;
}

static void test_dm011_simple_done(int iRc, void *pvUser)
{
  test_inflight_ctx_st *pstCtx = (test_inflight_ctx_st *)pvUser;

  (void)iRc;
  pstCtx->u32Done++;
  dm_stop(dm_default_loop());
  return;
}

static void test_dm011_submit_nodes(test_dm011_suite_st *pstSuite, uint32 u32Count)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    test_dm011_node_st *pstNode =
        (test_dm011_node_st *)dm_calloc_tag(1u, sizeof(*pstNode), DM_MEM_TAG_EXT_5);
    TEST_CHECK(NULL != pstNode, "DM-011: alloc node");
    pstNode->pstSuite = pstSuite;
    pstNode->bTriggerClose = (0u == u32I) ? DM_TRUE : DM_FALSE;
    TEST_CHECK_INT(dm_db_submit(test_noop_job, test_dm011_close_in_done, pstNode), DM_OK,
                   "DM-011: submit node job");
  }
  return;
}

static void test_tc_dm_011_close_in_pfdone(const char *pcDbPath)
{
  test_dm011_suite_st stSuite;
  test_inflight_ctx_st stAfter;

  /* 1) 单任务：主循环异步回调 pfDone 内直接 dm_db_close() */
  test_cleanup_db_files(pcDbPath);
  TEST_CHECK_INT(dm_db_open(pcDbPath), DM_OK, "DM-011a: open db");
  memset(&stSuite, 0, sizeof(stSuite));
  stSuite.pcDbPath = pcDbPath;
  test_dm011_submit_nodes(&stSuite, 1u);
  test_dm011_wait_completed(1u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK(1u == stSuite.u32Done, "DM-011a: single pfDone ran");
  TEST_CHECK(1u == stSuite.u32Freed, "DM-011a: single node freed");
  TEST_CHECK(1u == stSuite.u32Rejected, "DM-011a: submit rejected after close");

  /* 2) 多任务排队：8 笔均已在 done 队列，第 1 笔 pfDone 内调 dm_db_close() 排空余下 7 笔 */
  TEST_CHECK_INT(dm_db_open(pcDbPath), DM_OK, "DM-011b: reopen db");
  memset(&stSuite, 0, sizeof(stSuite));
  stSuite.pcDbPath = pcDbPath;
  test_dm011_submit_nodes(&stSuite, 8u);
  test_dm011_wait_completed(8u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK(8u == stSuite.u32Done, "DM-011b: all 8 queued callbacks executed");
  TEST_CHECK(8u == stSuite.u32Freed, "DM-011b: all 8 heap nodes freed");
  TEST_CHECK(8u == stSuite.u32Rejected, "DM-011b: submit rejected in close/drain");
  TEST_CHECK_INT(dm_db_submit(test_noop_job, NULL, NULL), DM_LINK_ERR_STATE,
                 "DM-011b: db stays closed");

  /* 3) pfDone 内 close 后立即 reopen：旧外层 drain 须凭代际号立即退出不误碰新实例 */
  TEST_CHECK_INT(dm_db_open(pcDbPath), DM_OK, "DM-011c: open db for reopen-in-done");
  memset(&stSuite, 0, sizeof(stSuite));
  stSuite.pcDbPath = pcDbPath;
  stSuite.bReopenInDone = DM_TRUE;
  stSuite.iReopenRc = DM_FAILD;
  test_dm011_submit_nodes(&stSuite, 4u);
  test_dm011_wait_completed(4u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK(4u == stSuite.u32Done, "DM-011c: all 4 callbacks executed");
  TEST_CHECK(4u == stSuite.u32Freed, "DM-011c: all 4 nodes freed");
  TEST_CHECK_INT(stSuite.iReopenRc, DM_OK, "DM-011c: reopen inside pfDone succeeded");

  memset(&stAfter, 0, sizeof(stAfter));
  stAfter.u32Target = 1u;
  TEST_CHECK_INT(dm_db_submit(test_noop_job, test_dm011_simple_done, &stAfter), DM_OK,
                 "DM-011c: submit on reopened db");
  while (stAfter.u32Done < 1u)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  dm_db_close();
  test_cleanup_db_files(pcDbPath);
  return;
}

int main(void)
{
  size_t uBaseLeaked = 0u;
  char acTmpDir[256];
  size_t uTmpLen = sizeof(acTmpDir);
  char acDbPath[512];
  char acBakPath[512];
  dm_pid_t iPid = dm_os_getpid();
  const char *pcTag = NULL;

  dm_set_loop_thread();
  dm_mem_tag_init();
  (void)dm_default_loop();
  uBaseLeaked = dm_mem_leaked_bytes();

  memset(acTmpDir, 0, sizeof(acTmpDir));
  if (0 != dm_os_tmpdir(acTmpDir, &uTmpLen))
  {
    (void)snprintf(acTmpDir, sizeof(acTmpDir), ".");
  }
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/dm_test_sqlite_%d.db", acTmpDir, (int)iPid);
  (void)snprintf(acBakPath, sizeof(acBakPath), "%s/dm_test_sqlite_%d.bak.db", acTmpDir, (int)iPid);

  test_tc_dm_016_wal_fk_fts5_serial(acDbPath);
  if (0 == g_iFail)
  {
    test_tc_dm_017_guard_backpressure_constraint();
  }
  if (0 == g_iFail)
  {
    test_tc_dm_018_migrate_backup_drain(acDbPath, acBakPath);
  }
  if (0 == g_iFail)
  {
    test_tc_dm_redteam_regressions(acDbPath);
  }
  if (0 == g_iFail)
  {
    test_tc_dm_011_close_in_pfdone(acDbPath);
  }
  if (0 != g_iFail)
  {
    dm_db_close();
    test_cleanup_db_files(acDbPath);
    test_cleanup_db_files(acBakPath);
  }

  pcTag = dm_mem_tag_get_name(DM_MEM_TAG_EXT_5);
  if ((NULL == pcTag) || (0 != strcmp(pcTag, "ext.sqlite")))
  {
    fprintf(stderr, "[FAIL] ext.sqlite tag not registered\n");
    g_iFail++;
  }
  if (dm_mem_leaked_bytes() != uBaseLeaked)
  {
    fprintf(stderr, "[FAIL] memory leak detected: live=%zu base=%zu\n", dm_mem_leaked_bytes(),
            uBaseLeaked);
    dm_mem_tag_dump();
    g_iFail++;
  }
  if (0 != g_iFail)
  {
    fprintf(stderr, "[test_ext_sqlite] FAILED (%d failures)\n", g_iFail);
    return 1;
  }
  printf("[test_ext_sqlite] ALL PASS (leaked=%zu)\n", dm_mem_leaked_bytes() - uBaseLeaked);
  return 0;
}
