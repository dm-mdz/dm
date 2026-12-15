/**
 ******************************************************************************
 * @file    db.c
 * @brief   DM SQLite WAL 封装与后台唯一串行 DB 线程队列（0 泄露 sqlite3.h）。
 *          - dm_db_open / close / submit / stats_get 仅主循环线程调用；
 *          - 其余读写接口仅允许在 dm_in_init() 阶段或后台唯一 DB 线程调用。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.db"

#include <dm.h>
#include "db_internal.h"
#include <dm/db.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <sqlite3.h>

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define DM__DB_STMT_CACHE_MAX 64u
#define DM__DB_INFLIGHT_MAX (DM_DB_QUEUE_MAX + 1u)
#define DM__DB_DONE_QUEUE_MAX DM__DB_INFLIGHT_MAX
#define DM__DB_ASYNC_POOL_MAX 16u
#define DM__DB_PATH_CAP 1024u

#define DM__DB_ST_CLOSED 0u
#define DM__DB_ST_OPEN 1u
#define DM__DB_ST_DRAINING 2u

struct dm_stmt
{
  sqlite3_stmt *pstRaw;
  dm_db_st *pstDb;
  uint64 u64SqlHash;
  size_t uSqlLen;
  uint64 u64LastUse;
  bool_t bCached;
  bool_t bInUse;
};

struct dm_db
{
  sqlite3 *pstConn;
  dm_stmt_st astCache[DM__DB_STMT_CACHE_MAX];
  uint64 u64UseSeq;
  char acPath[DM__DB_PATH_CAP];
};

typedef struct dm__db_job
{
  dm_db_job_fn pfJob;
  dm_db_done_fn pfDone;
  void *pvUser;
  int iRc;
} dm__db_job_st;

typedef struct dm__db_async_slot
{
  dm_async_st stHandle;
  bool_t bInUse;
} dm__db_async_slot_st;

typedef struct dm__db_mgr
{
  uint8 u8State;
  dm_db_st *pstDb;
  dm_mutex_t stLock;
  dm_cond_t stCond;
  dm_cond_t stReadyCond;
  uint64 u64Gen;
  bool_t bWorkerReady;
  dm_thread_t stThread;
  dm_thread_t stDbTid;
  _Atomic int iDbTidValid;
  dm_async_st *pstDoneAsync;
  dm__db_job_st astSubmitQ[DM_DB_QUEUE_MAX];
  uint32 u32SubHead;
  uint32 u32SubTail;
  uint32 u32SubCnt;
  uint32 u32InFlight;
  dm__db_job_st astDoneQ[DM__DB_DONE_QUEUE_MAX];
  uint32 u32DoneHead;
  uint32 u32DoneTail;
  uint32 u32DoneCnt;
  dm_db_stats_st stStats;
} dm__db_mgr_st;

static dm__db_mgr_st g_stDbMgr;
static dm__db_async_slot_st g_astDbAsyncPool[DM__DB_ASYNC_POOL_MAX];
static uint64 g_u64DbGenSeq = 0u;
static uint32 g_u32DoneAsyncDepth = 0u;

int dm__db_map_rc(dm_in int iSqlRc)
{
  int iBase = (int)((uint)iSqlRc & 0xFFu);

  if ((SQLITE_OK == iSqlRc) || (SQLITE_DONE == iSqlRc))
  {
    return DM_OK;
  }
  if (SQLITE_ROW == iSqlRc)
  {
    return DM_DB_ROW;
  }
  if (SQLITE_CONSTRAINT == iBase)
  {
    return DM_DB_CONSTRAINT;
  }
  if ((SQLITE_BUSY == iBase) || (SQLITE_LOCKED == iBase))
  {
    return DM_BUSY;
  }
  if ((SQLITE_CORRUPT == iBase) || (SQLITE_NOTADB == iBase))
  {
    return DM_DB_CORRUPT;
  }
  if (SQLITE_NOMEM == iBase)
  {
    return DM_ALLOC;
  }
  if ((SQLITE_PERM == iBase) || (SQLITE_READONLY == iBase) || (SQLITE_AUTH == iBase))
  {
    return DM_PERM;
  }
  if (SQLITE_RANGE == iBase)
  {
    return DM_RANGE;
  }
  if (SQLITE_TOOBIG == iBase)
  {
    return DM_OVERFLOW;
  }
  return DM_IO;
}

bool_t dm__db_thread_allowed(void)
{
  dm_thread_t stCur;

  if (DM_TRUE == dm_in_init())
  {
    return DM_TRUE;
  }
  if (0 == atomic_load_explicit(&g_stDbMgr.iDbTidValid, memory_order_acquire))
  {
    return DM_FALSE;
  }
  stCur = dm_thread_self();
  return (0 != dm_thread_equal(&stCur, &g_stDbMgr.stDbTid)) ? DM_TRUE : DM_FALSE;
}

sqlite3 *dm__db_raw_conn(dm_in dm_db_st *pstDb)
{
  if (NULL == pstDb)
  {
    return NULL;
  }
  return pstDb->pstConn;
}

static int dm__db_apply_pragmas(dm_in sqlite3 *pstConn)
{
  static const char *const s_apcPragmas[] = {
      "PRAGMA journal_mode = WAL;", "PRAGMA synchronous = NORMAL;", "PRAGMA busy_timeout = 5000;",
      "PRAGMA foreign_keys = ON;",  "PRAGMA temp_store = MEMORY;",  "PRAGMA cache_size = -16384;",
  };
  size_t uIdx = 0u;

  for (uIdx = 0u; uIdx < ARRAY_SIZE(s_apcPragmas); uIdx++)
  {
    char *pcErr = NULL;
    int iSqlRc = sqlite3_exec(pstConn, s_apcPragmas[uIdx], NULL, NULL, &pcErr);
    if (SQLITE_OK != iSqlRc)
    {
      DM_LOG_ERROR("sqlite pragma failed (%s): %s", s_apcPragmas[uIdx],
                   (NULL != pcErr) ? pcErr : sqlite3_errmsg(pstConn));
      sqlite3_free(pcErr);
      return dm__db_map_rc(iSqlRc);
    }
  }
  return DM_OK;
}

static dm__db_async_slot_st *dm__db_async_alloc(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < DM__DB_ASYNC_POOL_MAX; u32I++)
  {
    if (DM_FALSE == g_astDbAsyncPool[u32I].bInUse)
    {
      g_astDbAsyncPool[u32I].bInUse = DM_TRUE;
      memset(&g_astDbAsyncPool[u32I].stHandle, 0, sizeof(g_astDbAsyncPool[u32I].stHandle));
      return &g_astDbAsyncPool[u32I];
    }
  }
  return NULL;
}

static void dm__db_drain_done_direct(dm_in uint64 u64Gen)
{
  for (;;)
  {
    dm__db_job_st stDone;
    bool_t bHas = DM_FALSE;

    memset(&stDone, 0, sizeof(stDone));

    /* 若本轮实例已在 pfDone 回调内被 dm_db_close() 关闭或重建，立即退出，
     * 严禁对已销毁的 stLock 加锁或误消费新实例的完成队列 */
    if ((DM__DB_ST_CLOSED == g_stDbMgr.u8State) || (g_stDbMgr.u64Gen != u64Gen))
    {
      break;
    }

    dm_mutex_lock(&g_stDbMgr.stLock);
    if (g_stDbMgr.u32DoneCnt > 0u)
    {
      stDone = g_stDbMgr.astDoneQ[g_stDbMgr.u32DoneHead];
      g_stDbMgr.u32DoneHead = (g_stDbMgr.u32DoneHead + 1u) % DM__DB_DONE_QUEUE_MAX;
      g_stDbMgr.u32DoneCnt--;
      bHas = DM_TRUE;
    }
    dm_mutex_unlock(&g_stDbMgr.stLock);

    if (DM_FALSE == bHas)
    {
      break;
    }
    if (NULL != stDone.pfDone)
    {
      stDone.pfDone(stDone.iRc, stDone.pvUser);
    }
  }
  return;
}

static void dm__db_on_done_async(dm_in dm_async_st *pstAsync)
{
  uint64 u64Gen = 0u;

  if ((DM__DB_ST_OPEN != g_stDbMgr.u8State) || (pstAsync != g_stDbMgr.pstDoneAsync))
  {
    return;
  }
  u64Gen = g_stDbMgr.u64Gen;
  g_u32DoneAsyncDepth++;
  dm__db_drain_done_direct(u64Gen);
  if (g_u32DoneAsyncDepth > 0u)
  {
    g_u32DoneAsyncDepth--;
  }
  return;
}

static void dm__db_on_async_closed(dm_in dm_handle_st *pstHandle)
{
  dm__db_async_slot_st *pstSlot = NULL;

  if (NULL == pstHandle)
  {
    return;
  }
  pstSlot = (dm__db_async_slot_st *)dm_handle_get_data(pstHandle);
  if (NULL != pstSlot)
  {
    pstSlot->bInUse = DM_FALSE;
  }
  return;
}

static void dm__db_worker_entry(dm_io void *pvArg)
{
  (void)pvArg;

  g_stDbMgr.stDbTid = dm_thread_self();
  atomic_store_explicit(&g_stDbMgr.iDbTidValid, 1, memory_order_release);

  dm_mutex_lock(&g_stDbMgr.stLock);
  g_stDbMgr.bWorkerReady = DM_TRUE;
  dm_cond_signal(&g_stDbMgr.stReadyCond);

  for (;;)
  {
    dm__db_job_st stJob;
    int iRc = DM_OK;

    while ((0u == g_stDbMgr.u32SubCnt) && (DM__DB_ST_OPEN == g_stDbMgr.u8State))
    {
      dm_cond_wait(&g_stDbMgr.stCond, &g_stDbMgr.stLock);
    }
    if ((0u == g_stDbMgr.u32SubCnt) && (DM__DB_ST_OPEN != g_stDbMgr.u8State))
    {
      break;
    }

    stJob = g_stDbMgr.astSubmitQ[g_stDbMgr.u32SubHead];
    g_stDbMgr.u32SubHead = (g_stDbMgr.u32SubHead + 1u) % DM_DB_QUEUE_MAX;
    g_stDbMgr.u32SubCnt--;
    g_stDbMgr.u32InFlight++;
    g_stDbMgr.stStats.u32QueueCur = g_stDbMgr.u32SubCnt;
    dm_mutex_unlock(&g_stDbMgr.stLock);

    if (NULL != stJob.pfJob)
    {
      iRc = stJob.pfJob(g_stDbMgr.pstDb, stJob.pvUser);
    }
    stJob.iRc = iRc;

    dm_mutex_lock(&g_stDbMgr.stLock);
    g_stDbMgr.u32InFlight--;
    g_stDbMgr.stStats.u64JobsCompleted++;
    if (NULL != stJob.pfDone)
    {
      /* dm_db_submit 已对 (u32SubCnt + u32InFlight + u32DoneCnt) 施加上限背压，必有空槽 */
      g_stDbMgr.astDoneQ[g_stDbMgr.u32DoneTail] = stJob;
      g_stDbMgr.u32DoneTail = (g_stDbMgr.u32DoneTail + 1u) % DM__DB_DONE_QUEUE_MAX;
      g_stDbMgr.u32DoneCnt++;
      if (NULL != g_stDbMgr.pstDoneAsync)
      {
        (void)dm_async_send(g_stDbMgr.pstDoneAsync);
      }
    }
  }
  dm_mutex_unlock(&g_stDbMgr.stLock);
  return;
}

static void dm__db_cache_clear(dm_io dm_db_st *pstDb)
{
  uint32 u32I = 0u;

  if (NULL == pstDb)
  {
    return;
  }
  for (u32I = 0u; u32I < DM__DB_STMT_CACHE_MAX; u32I++)
  {
    if (NULL != pstDb->astCache[u32I].pstRaw)
    {
      (void)sqlite3_finalize(pstDb->astCache[u32I].pstRaw);
      pstDb->astCache[u32I].pstRaw = NULL;
    }
    pstDb->astCache[u32I].u64SqlHash = 0u;
    pstDb->astCache[u32I].uSqlLen = 0u;
    pstDb->astCache[u32I].bCached = DM_FALSE;
    pstDb->astCache[u32I].bInUse = DM_FALSE;
  }
  return;
}

static int dm__db_start_worker(void)
{
  dm_async_st *pstAsync = NULL;
  dm__db_async_slot_st *pstSlot = NULL;
  int iRc = dm_mutex_init(&g_stDbMgr.stLock);

  if (DM_OK != iRc)
  {
    return DM_IO;
  }
  if (DM_OK != dm_cond_init(&g_stDbMgr.stCond))
  {
    dm_mutex_destroy(&g_stDbMgr.stLock);
    return DM_IO;
  }
  if (DM_OK != dm_cond_init(&g_stDbMgr.stReadyCond))
  {
    dm_cond_destroy(&g_stDbMgr.stCond);
    dm_mutex_destroy(&g_stDbMgr.stLock);
    return DM_IO;
  }
  pstSlot = dm__db_async_alloc();
  if (NULL == pstSlot)
  {
    dm_cond_destroy(&g_stDbMgr.stReadyCond);
    dm_cond_destroy(&g_stDbMgr.stCond);
    dm_mutex_destroy(&g_stDbMgr.stLock);
    return DM_BUSY;
  }
  pstAsync = &pstSlot->stHandle;
  if (DM_OK != dm_async_init(dm_default_loop(), pstAsync, dm__db_on_done_async))
  {
    pstSlot->bInUse = DM_FALSE;
    dm_cond_destroy(&g_stDbMgr.stReadyCond);
    dm_cond_destroy(&g_stDbMgr.stCond);
    dm_mutex_destroy(&g_stDbMgr.stLock);
    return DM_IO;
  }
  dm_handle_set_data((dm_handle_st *)pstAsync, pstSlot);
  g_stDbMgr.pstDoneAsync = pstAsync;
  g_stDbMgr.u8State = DM__DB_ST_OPEN;

  if (DM_OK != dm_thread_create(&g_stDbMgr.stThread, dm__db_worker_entry, NULL))
  {
    g_stDbMgr.u8State = DM__DB_ST_CLOSED;
    g_stDbMgr.pstDoneAsync = NULL;
    dm_close((dm_handle_st *)pstAsync, dm__db_on_async_closed);
    dm_cond_destroy(&g_stDbMgr.stReadyCond);
    dm_cond_destroy(&g_stDbMgr.stCond);
    dm_mutex_destroy(&g_stDbMgr.stLock);
    return DM_IO;
  }

  dm_mutex_lock(&g_stDbMgr.stLock);
  while (DM_FALSE == g_stDbMgr.bWorkerReady)
  {
    dm_cond_wait(&g_stDbMgr.stReadyCond, &g_stDbMgr.stLock);
  }
  dm_mutex_unlock(&g_stDbMgr.stLock);
  return DM_OK;
}

int dm_db_open(dm_in const char *pcDbPath)
{
  dm_db_st *pstDb = NULL;
  sqlite3 *pstConn = NULL;
  int iSqlRc = SQLITE_OK;
  int iRc = DM_OK;
  size_t uPathLen = 0u;

  if ((NULL == pcDbPath) || ('\0' == pcDbPath[0]))
  {
    return DM_INVALID;
  }
  uPathLen = strlen(pcDbPath);
  if (uPathLen >= DM__DB_PATH_CAP)
  {
    return DM_OVERFLOW;
  }
  if (DM__DB_ST_CLOSED != g_stDbMgr.u8State)
  {
    return DM_EXISTS;
  }

  dm_mem_tag_name(DM_MEM_TAG_DB, "ext.sqlite");
  g_u64DbGenSeq++;
  memset(&g_stDbMgr, 0, sizeof(g_stDbMgr));
  g_stDbMgr.u64Gen = g_u64DbGenSeq;
  pstDb = (dm_db_st *)dm_calloc_tag(1u, sizeof(dm_db_st), DM_MEM_TAG_DB);
  if (NULL == pstDb)
  {
    return DM_ALLOC;
  }
  memcpy(pstDb->acPath, pcDbPath, uPathLen + 1u);

  iSqlRc = sqlite3_open_v2(pcDbPath, &pstConn, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
  if (SQLITE_OK != iSqlRc)
  {
    iRc = dm__db_map_rc(iSqlRc);
    if (NULL != pstConn)
    {
      (void)sqlite3_close_v2(pstConn);
    }
    dm_free_tag(pstDb);
    return iRc;
  }

  if (0 != strcmp(pcDbPath, ":memory:"))
  {
    dm_fs_st stFs;
    memset(&stFs, 0, sizeof(stFs));
    (void)dm_fs_chmod(NULL, &stFs, pcDbPath, 0600, NULL);
    dm_fs_req_cleanup(&stFs);
  }

  iRc = dm__db_apply_pragmas(pstConn);
  if (DM_OK != iRc)
  {
    (void)sqlite3_close_v2(pstConn);
    dm_free_tag(pstDb);
    return iRc;
  }

  pstDb->pstConn = pstConn;
  g_stDbMgr.pstDb = pstDb;

  iRc = dm__db_start_worker();
  if (DM_OK != iRc)
  {
    (void)sqlite3_close_v2(pstConn);
    dm_free_tag(pstDb);
    g_stDbMgr.pstDb = NULL;
    return iRc;
  }
  return DM_OK;
}

dm_db_st *dm_db_init_handle(void)
{
  if ((DM__DB_ST_OPEN != g_stDbMgr.u8State) || (DM_TRUE != dm_in_init()))
  {
    return NULL;
  }
  return g_stDbMgr.pstDb;
}

void dm_db_close(void)
{
  dm_async_st *pstAsync = NULL;
  uint64 u64Gen = 0u;

  /* 严格拦截 CLOSED / DRAINING 重入（含 pfDone 回调内二次调用） */
  if (DM__DB_ST_OPEN != g_stDbMgr.u8State)
  {
    return;
  }

  dm_mutex_lock(&g_stDbMgr.stLock);
  if (DM__DB_ST_OPEN != g_stDbMgr.u8State)
  {
    dm_mutex_unlock(&g_stDbMgr.stLock);
    return;
  }
  u64Gen = g_stDbMgr.u64Gen;
  g_stDbMgr.u8State = DM__DB_ST_DRAINING;
  dm_cond_broadcast(&g_stDbMgr.stCond);
  dm_mutex_unlock(&g_stDbMgr.stLock);

  (void)dm_thread_join(&g_stDbMgr.stThread);
  atomic_store_explicit(&g_stDbMgr.iDbTidValid, 0, memory_order_release);

  /* 直接派发所有尚未被主循环消费的完成回调，严禁在主循环回调内嵌套调用 dm_run */
  dm__db_drain_done_direct(u64Gen);

  if (NULL != g_stDbMgr.pstDb)
  {
    dm__db_cache_clear(g_stDbMgr.pstDb);
    if (NULL != g_stDbMgr.pstDb->pstConn)
    {
      (void)sqlite3_wal_checkpoint_v2(g_stDbMgr.pstDb->pstConn, NULL, SQLITE_CHECKPOINT_TRUNCATE,
                                      NULL, NULL);
      (void)sqlite3_close_v2(g_stDbMgr.pstDb->pstConn);
      g_stDbMgr.pstDb->pstConn = NULL;
    }
    dm_free_tag(g_stDbMgr.pstDb);
    g_stDbMgr.pstDb = NULL;
  }

  pstAsync = g_stDbMgr.pstDoneAsync;
  g_stDbMgr.pstDoneAsync = NULL;
  if ((NULL != pstAsync) && !dm_is_closing((dm_handle_st *)pstAsync))
  {
    dm_close((dm_handle_st *)pstAsync, dm__db_on_async_closed);
    if (0u == g_u32DoneAsyncDepth)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    }
  }

  dm_cond_destroy(&g_stDbMgr.stReadyCond);
  dm_cond_destroy(&g_stDbMgr.stCond);
  dm_mutex_destroy(&g_stDbMgr.stLock);
  g_stDbMgr.u8State = DM__DB_ST_CLOSED;
  return;
}

int dm_db_submit(dm_in dm_db_job_fn pfJob, dm_in dm_db_done_fn pfDone, dm_io void *pvUser)
{
  dm__db_job_st *pstSlot = NULL;
  uint32 u32Total = 0u;

  if (NULL == pfJob)
  {
    return DM_INVALID;
  }
  if (DM__DB_ST_OPEN != g_stDbMgr.u8State)
  {
    return DM_LINK_ERR_STATE;
  }

  dm_mutex_lock(&g_stDbMgr.stLock);
  if (DM__DB_ST_OPEN != g_stDbMgr.u8State)
  {
    dm_mutex_unlock(&g_stDbMgr.stLock);
    return DM_LINK_ERR_STATE;
  }
  u32Total = g_stDbMgr.u32SubCnt + g_stDbMgr.u32InFlight + g_stDbMgr.u32DoneCnt;
  if ((g_stDbMgr.u32SubCnt >= DM_DB_QUEUE_MAX) || (u32Total >= DM__DB_INFLIGHT_MAX))
  {
    g_stDbMgr.stStats.u64JobsRejected++;
    dm_mutex_unlock(&g_stDbMgr.stLock);
    return DM_BUSY;
  }

  pstSlot = &g_stDbMgr.astSubmitQ[g_stDbMgr.u32SubTail];
  pstSlot->pfJob = pfJob;
  pstSlot->pfDone = pfDone;
  pstSlot->pvUser = pvUser;
  pstSlot->iRc = DM_OK;
  g_stDbMgr.u32SubTail = (g_stDbMgr.u32SubTail + 1u) % DM_DB_QUEUE_MAX;
  g_stDbMgr.u32SubCnt++;
  g_stDbMgr.stStats.u64JobsSubmitted++;
  g_stDbMgr.stStats.u32QueueCur = g_stDbMgr.u32SubCnt;
  if (g_stDbMgr.u32SubCnt > g_stDbMgr.stStats.u32QueuePeak)
  {
    g_stDbMgr.stStats.u32QueuePeak = g_stDbMgr.u32SubCnt;
  }
  dm_cond_signal(&g_stDbMgr.stCond);
  dm_mutex_unlock(&g_stDbMgr.stLock);
  return DM_OK;
}

void dm_db_stats_get(dm_out dm_db_stats_st *pstOut)
{
  if (NULL == pstOut)
  {
    return;
  }
  if (DM__DB_ST_CLOSED == g_stDbMgr.u8State)
  {
    memset(pstOut, 0, sizeof(*pstOut));
    return;
  }
  dm_mutex_lock(&g_stDbMgr.stLock);
  *pstOut = g_stDbMgr.stStats;
  dm_mutex_unlock(&g_stDbMgr.stLock);
  return;
}

int dm_db_begin(dm_in dm_db_st *pstDb)
{
  return dm_db_exec(pstDb, "BEGIN IMMEDIATE;");
}

int dm_db_commit(dm_in dm_db_st *pstDb)
{
  return dm_db_exec(pstDb, "COMMIT;");
}

void dm_db_rollback(dm_in dm_db_st *pstDb)
{
  if ((NULL == pstDb) || (NULL == pstDb->pstConn) || (DM_TRUE != dm__db_thread_allowed()))
  {
    return;
  }
  (void)sqlite3_exec(pstDb->pstConn, "ROLLBACK;", NULL, NULL, NULL);
  return;
}

int dm_db_exec(dm_in dm_db_st *pstDb, dm_in const char *pcSql)
{
  char *pcErr = NULL;
  int iSqlRc = SQLITE_OK;

  if ((NULL == pstDb) || (NULL == pstDb->pstConn) || (NULL == pcSql))
  {
    return DM_INVALID;
  }
  if (DM_TRUE != dm__db_thread_allowed())
  {
    DM_LOG_ERROR("dm_db_exec called outside init/db thread");
    return DM_PERM;
  }
  iSqlRc = sqlite3_exec(pstDb->pstConn, pcSql, NULL, NULL, &pcErr);
  if (SQLITE_OK != iSqlRc)
  {
    if (NULL != pcErr)
    {
      DM_LOG_WARN("dm_db_exec error (%d): %s", iSqlRc, pcErr);
      sqlite3_free(pcErr);
    }
    return dm__db_map_rc(iSqlRc);
  }
  return DM_OK;
}

/* FNV-1a 64 位内容哈希（严格按 SQL 字符串内容匹配，禁止指针地址短路） */
static uint64 dm__db_sql_hash(dm_in const char *pcSql, dm_out size_t *puLen)
{
  uint64 u64Hash = 14695981039346656037ULL;
  size_t uLen = 0u;

  while ('\0' != pcSql[uLen])
  {
    u64Hash ^= (uint64)(uint8)pcSql[uLen];
    u64Hash *= 1099511628211ULL;
    uLen++;
  }
  *puLen = uLen;
  return u64Hash;
}

static dm_stmt_st *dm__db_cache_find(dm_io dm_db_st *pstDb, dm_in const char *pcSql,
                                     dm_in uint64 u64SqlHash, dm_in size_t uSqlLen)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < DM__DB_STMT_CACHE_MAX; u32I++)
  {
    dm_stmt_st *pstEnt = &pstDb->astCache[u32I];
    const char *pcRawSql = NULL;

    if ((NULL == pstEnt->pstRaw) || (DM_TRUE == pstEnt->bInUse))
    {
      continue;
    }
    if ((pstEnt->u64SqlHash != u64SqlHash) || (pstEnt->uSqlLen != uSqlLen))
    {
      continue;
    }
    pcRawSql = sqlite3_sql(pstEnt->pstRaw);
    if ((NULL != pcRawSql) && (0 == strcmp(pcRawSql, pcSql)))
    {
      return pstEnt;
    }
  }
  return NULL;
}

static dm_stmt_st *dm__db_cache_alloc_slot(dm_io dm_db_st *pstDb)
{
  dm_stmt_st *pstVictim = NULL;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < DM__DB_STMT_CACHE_MAX; u32I++)
  {
    dm_stmt_st *pstEnt = &pstDb->astCache[u32I];
    if (NULL == pstEnt->pstRaw)
    {
      return pstEnt;
    }
    if ((DM_FALSE == pstEnt->bInUse) &&
        ((NULL == pstVictim) || (pstEnt->u64LastUse < pstVictim->u64LastUse)))
    {
      pstVictim = pstEnt;
    }
  }
  if (NULL != pstVictim)
  {
    (void)sqlite3_finalize(pstVictim->pstRaw);
    pstVictim->pstRaw = NULL;
    pstVictim->u64SqlHash = 0u;
    pstVictim->uSqlLen = 0u;
  }
  return pstVictim;
}

int dm_db_prep(dm_in dm_db_st *pstDb, dm_in const char *pcSql, dm_out dm_stmt_st **ppstStmt)
{
  dm_stmt_st *pstSlot = NULL;
  sqlite3_stmt *pstRaw = NULL;
  uint64 u64SqlHash = 0u;
  size_t uSqlLen = 0u;
  int iSqlRc = SQLITE_OK;

  if ((NULL == pstDb) || (NULL == pstDb->pstConn) || (NULL == pcSql) || (NULL == ppstStmt))
  {
    return DM_INVALID;
  }
  *ppstStmt = NULL;
  if (DM_TRUE != dm__db_thread_allowed())
  {
    DM_LOG_ERROR("dm_db_prep called outside init/db thread");
    return DM_PERM;
  }

  u64SqlHash = dm__db_sql_hash(pcSql, &uSqlLen);
  pstSlot = dm__db_cache_find(pstDb, pcSql, u64SqlHash, uSqlLen);
  if (NULL != pstSlot)
  {
    (void)sqlite3_reset(pstSlot->pstRaw);
    (void)sqlite3_clear_bindings(pstSlot->pstRaw);
    pstSlot->bInUse = DM_TRUE;
    pstSlot->u64LastUse = ++pstDb->u64UseSeq;
    *ppstStmt = pstSlot;
    return DM_OK;
  }

  iSqlRc = sqlite3_prepare_v2(pstDb->pstConn, pcSql, -1, &pstRaw, NULL);
  if (SQLITE_OK != iSqlRc)
  {
    return dm__db_map_rc(iSqlRc);
  }

  pstSlot = dm__db_cache_alloc_slot(pstDb);
  if (NULL != pstSlot)
  {
    pstSlot->pstRaw = pstRaw;
    pstSlot->pstDb = pstDb;
    pstSlot->u64SqlHash = u64SqlHash;
    pstSlot->uSqlLen = uSqlLen;
    pstSlot->bCached = DM_TRUE;
    pstSlot->bInUse = DM_TRUE;
    pstSlot->u64LastUse = ++pstDb->u64UseSeq;
    *ppstStmt = pstSlot;
    return DM_OK;
  }

  pstSlot = (dm_stmt_st *)dm_calloc_tag(1u, sizeof(dm_stmt_st), DM_MEM_TAG_DB);
  if (NULL == pstSlot)
  {
    (void)sqlite3_finalize(pstRaw);
    return DM_ALLOC;
  }
  pstSlot->pstRaw = pstRaw;
  pstSlot->pstDb = pstDb;
  pstSlot->u64SqlHash = u64SqlHash;
  pstSlot->uSqlLen = uSqlLen;
  pstSlot->bCached = DM_FALSE;
  pstSlot->bInUse = DM_TRUE;
  *ppstStmt = pstSlot;
  return DM_OK;
}

int dm_db_bind_int(dm_in dm_stmt_st *pstStmt, dm_in int iIdx, dm_in int iVal)
{
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return DM_INVALID;
  }
  return dm__db_map_rc(sqlite3_bind_int(pstStmt->pstRaw, iIdx, iVal));
}

int dm_db_bind_int64(dm_in dm_stmt_st *pstStmt, dm_in int iIdx, dm_in int64 i64Val)
{
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return DM_INVALID;
  }
  return dm__db_map_rc(sqlite3_bind_int64(pstStmt->pstRaw, iIdx, (sqlite3_int64)i64Val));
}

int dm_db_bind_double(dm_in dm_stmt_st *pstStmt, dm_in int iIdx, dm_in double dVal)
{
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return DM_INVALID;
  }
  return dm__db_map_rc(sqlite3_bind_double(pstStmt->pstRaw, iIdx, dVal));
}

int dm_db_bind_text(dm_in dm_stmt_st *pstStmt, dm_in int iIdx, dm_in const char *pcText,
                    dm_in int iLen)
{
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return DM_INVALID;
  }
  if (NULL == pcText)
  {
    return dm__db_map_rc(sqlite3_bind_null(pstStmt->pstRaw, iIdx));
  }
  return dm__db_map_rc(sqlite3_bind_text(pstStmt->pstRaw, iIdx, pcText, iLen, SQLITE_TRANSIENT));
}

int dm_db_bind_blob(dm_in dm_stmt_st *pstStmt, dm_in int iIdx, dm_in const void *pvData,
                    dm_in uint32 u32Len)
{
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return DM_INVALID;
  }
  if ((NULL == pvData) && (0u != u32Len))
  {
    return DM_INVALID;
  }
  return dm__db_map_rc(
      sqlite3_bind_blob64(pstStmt->pstRaw, iIdx, pvData, (sqlite3_uint64)u32Len, SQLITE_TRANSIENT));
}

int dm_db_bind_null(dm_in dm_stmt_st *pstStmt, dm_in int iIdx)
{
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return DM_INVALID;
  }
  return dm__db_map_rc(sqlite3_bind_null(pstStmt->pstRaw, iIdx));
}

int dm_db_step(dm_in dm_stmt_st *pstStmt)
{
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return DM_INVALID;
  }
  if (DM_TRUE != dm__db_thread_allowed())
  {
    return DM_PERM;
  }
  return dm__db_map_rc(sqlite3_step(pstStmt->pstRaw));
}

int dm_db_col_int(dm_in dm_stmt_st *pstStmt, dm_in int iCol)
{
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return 0;
  }
  return sqlite3_column_int(pstStmt->pstRaw, iCol);
}

int64 dm_db_col_int64(dm_in dm_stmt_st *pstStmt, dm_in int iCol)
{
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return 0;
  }
  return (int64)sqlite3_column_int64(pstStmt->pstRaw, iCol);
}

double dm_db_col_double(dm_in dm_stmt_st *pstStmt, dm_in int iCol)
{
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return 0.0;
  }
  return sqlite3_column_double(pstStmt->pstRaw, iCol);
}

const char *dm_db_col_text(dm_in dm_stmt_st *pstStmt, dm_in int iCol)
{
  const unsigned char *puc = NULL;

  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return NULL;
  }
  puc = sqlite3_column_text(pstStmt->pstRaw, iCol);
  return (const char *)puc;
}

const void *dm_db_col_blob(dm_in dm_stmt_st *pstStmt, dm_in int iCol, dm_out uint32 *pu32Len)
{
  int iBytes = 0;

  if (NULL != pu32Len)
  {
    *pu32Len = 0u;
  }
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return NULL;
  }
  iBytes = sqlite3_column_bytes(pstStmt->pstRaw, iCol);
  if ((NULL != pu32Len) && (iBytes > 0))
  {
    *pu32Len = (uint32)iBytes;
  }
  return sqlite3_column_blob(pstStmt->pstRaw, iCol);
}

bool_t dm_db_col_is_null(dm_in dm_stmt_st *pstStmt, dm_in int iCol)
{
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return DM_TRUE;
  }
  return (SQLITE_NULL == sqlite3_column_type(pstStmt->pstRaw, iCol)) ? DM_TRUE : DM_FALSE;
}

int dm_db_changes(dm_in dm_db_st *pstDb)
{
  if ((NULL == pstDb) || (NULL == pstDb->pstConn))
  {
    return 0;
  }
  return sqlite3_changes(pstDb->pstConn);
}

int64 dm_db_last_rowid(dm_in dm_db_st *pstDb)
{
  if ((NULL == pstDb) || (NULL == pstDb->pstConn))
  {
    return 0;
  }
  return (int64)sqlite3_last_insert_rowid(pstDb->pstConn);
}

void dm_db_reset(dm_in dm_stmt_st *pstStmt)
{
  if ((NULL == pstStmt) || (NULL == pstStmt->pstRaw))
  {
    return;
  }
  (void)sqlite3_reset(pstStmt->pstRaw);
  (void)sqlite3_clear_bindings(pstStmt->pstRaw);
  return;
}

void dm_db_finalize(dm_io dm_stmt_st *pstStmt)
{
  if (NULL == pstStmt)
  {
    return;
  }
  if (DM_TRUE == pstStmt->bCached)
  {
    if (NULL != pstStmt->pstRaw)
    {
      (void)sqlite3_reset(pstStmt->pstRaw);
      (void)sqlite3_clear_bindings(pstStmt->pstRaw);
    }
    pstStmt->bInUse = DM_FALSE;
    return;
  }
  if (NULL != pstStmt->pstRaw)
  {
    (void)sqlite3_finalize(pstStmt->pstRaw);
    pstStmt->pstRaw = NULL;
  }
  dm_free_tag(pstStmt);
  return;
}
