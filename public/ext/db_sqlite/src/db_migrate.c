/**
 ******************************************************************************
 * @file    db_migrate.c
 * @brief   DM SQLite 模块版本迁移引擎（dm_schema_version 幂等/防降级）与在线分步热备份。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.db"

#include <dm.h>
#include "db_internal.h"
#include <dm/db.h>
#include <dm/log.h>

#include <sqlite3.h>

#include <stdio.h>
#include <string.h>

#define DM__DB_BACKUP_PAGES 64
#define DM__DB_BACKUP_SLEEP_MS 5u
#define DM__DB_BACKUP_BUSY_MAX_NS ((uint64)DM_DB_BUSY_TIMEOUT_MS * 1000000ULL)
#define DM__DB_TMP_PATH_CAP 1040u

static int64 dm__db_now_utc_ms(void)
{
  dm_timeval64_st stTv;

  memset(&stTv, 0, sizeof(stTv));
  if (DM_OK != dm_gettimeofday(&stTv))
  {
    return 0;
  }
  return (stTv.tv_sec * 1000LL) + ((int64)stTv.tv_usec / 1000LL);
}

static int dm__db_get_mod_ver(dm_in dm_db_st *pstDb, dm_in const char *pcMod,
                              dm_out uint32 *pu32VerOut)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  *pu32VerOut = 0u;
  iRc = dm_db_prep(pstDb, "SELECT ver FROM dm_schema_version WHERE mod = ?1;", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_bind_text(pstStmt, 1, pcMod, -1);
  if (DM_OK != iRc)
  {
    dm_db_finalize(pstStmt);
    return iRc;
  }
  iRc = dm_db_step(pstStmt);
  if (DM_DB_ROW == iRc)
  {
    int iVer = dm_db_col_int(pstStmt, 0);
    dm_db_finalize(pstStmt);
    if (iVer < 0)
    {
      return DM_DB_CORRUPT;
    }
    *pu32VerOut = (uint32)iVer;
    return DM_OK;
  }
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? DM_OK : iRc;
}

static int dm__db_set_mod_ver(dm_in dm_db_st *pstDb, dm_in const char *pcMod, dm_in uint32 u32Ver)
{
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "INSERT INTO dm_schema_version(mod, ver, updated_ms) VALUES(?1, ?2, ?3) "
                   "ON CONFLICT(mod) DO UPDATE SET ver = excluded.ver, "
                   "updated_ms = excluded.updated_ms;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_bind_text(pstStmt, 1, pcMod, -1);
  if (DM_OK == iRc)
  {
    iRc = dm_db_bind_int(pstStmt, 2, (int)u32Ver);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_bind_int64(pstStmt, 3, dm__db_now_utc_ms());
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_step(pstStmt);
  }
  dm_db_finalize(pstStmt);
  return (DM_OK == iRc) ? DM_OK : iRc;
}

int dm_db_migrate(dm_in dm_db_st *pstDb, dm_in const char *pcMod, dm_in const char *const *ppcSqls,
                  dm_in uint32 u32Count)
{
  static const char s_acVerTableSql[] = "CREATE TABLE IF NOT EXISTS dm_schema_version ("
                                        "  mod        TEXT PRIMARY KEY,"
                                        "  ver        INTEGER NOT NULL,"
                                        "  updated_ms INTEGER NOT NULL"
                                        ");";
  uint32 u32CurVer = 0u;
  uint32 u32Idx = 0u;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pcMod) || ('\0' == pcMod[0]))
  {
    return DM_INVALID;
  }
  if ((u32Count > 0u) && (NULL == ppcSqls))
  {
    return DM_INVALID;
  }
  if (DM_TRUE != dm__db_thread_allowed())
  {
    return DM_PERM;
  }

  iRc = dm_db_exec(pstDb, s_acVerTableSql);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm__db_get_mod_ver(pstDb, pcMod, &u32CurVer);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (u32CurVer > u32Count)
  {
    DM_LOG_ERROR("db schema downgrade rejected for '%s': db=%u > app=%u", pcMod,
                 (unsigned)u32CurVer, (unsigned)u32Count);
    return DM_DB_CORRUPT;
  }
  if (u32CurVer == u32Count)
  {
    return DM_OK;
  }

  /* 事务前预检全部待执行迁移 SQL 非 NULL，防止半途参数错误留下中间版本 */
  for (u32Idx = u32CurVer; u32Idx < u32Count; u32Idx++)
  {
    if (NULL == ppcSqls[u32Idx])
    {
      return DM_INVALID;
    }
  }

  for (u32Idx = u32CurVer; u32Idx < u32Count; u32Idx++)
  {
    iRc = dm_db_begin(pstDb);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    iRc = dm_db_exec(pstDb, ppcSqls[u32Idx]);
    if (DM_OK == iRc)
    {
      iRc = dm__db_set_mod_ver(pstDb, pcMod, u32Idx + 1u);
    }
    if (DM_OK == iRc)
    {
      iRc = dm_db_commit(pstDb);
    }
    if (DM_OK != iRc)
    {
      dm_db_rollback(pstDb);
      return iRc;
    }
  }
  return DM_OK;
}

static void dm__db_unlink_quiet(dm_in const char *pcPath)
{
  dm_fs_st stFs;

  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_unlink(NULL, &stFs, pcPath, NULL);
  dm_fs_req_cleanup(&stFs);
  return;
}

static int dm__db_backup_run_steps(dm_io sqlite3_backup *pstBk)
{
  uint64 u64BusyStartNs = 0u;
  int iSqlRc = SQLITE_OK;

  for (;;)
  {
    iSqlRc = sqlite3_backup_step(pstBk, DM__DB_BACKUP_PAGES);
    if (SQLITE_OK == iSqlRc)
    {
      u64BusyStartNs = 0u;
      dm_sleep(DM__DB_BACKUP_SLEEP_MS);
      continue;
    }
    if ((SQLITE_BUSY == iSqlRc) || (SQLITE_LOCKED == iSqlRc))
    {
      uint64 u64NowNs = (uint64)dm_hrtime();
      if (0u == u64BusyStartNs)
      {
        u64BusyStartNs = u64NowNs;
      }
      else if ((u64NowNs - u64BusyStartNs) >= DM__DB_BACKUP_BUSY_MAX_NS)
      {
        return SQLITE_BUSY;
      }
      dm_sleep(DM__DB_BACKUP_SLEEP_MS);
      continue;
    }
    break;
  }
  return iSqlRc;
}

int dm_db_backup(dm_in dm_db_st *pstDb, dm_in const char *pcDstPath)
{
  char acTmpPath[DM__DB_TMP_PATH_CAP];
  sqlite3 *pstSrc = NULL;
  sqlite3 *pstDst = NULL;
  sqlite3_backup *pstBk = NULL;
  dm_fs_st stFs;
  int iNeed = 0;
  int iSqlRc = SQLITE_OK;
  int iFinishRc = SQLITE_OK;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pcDstPath) || ('\0' == pcDstPath[0]))
  {
    return DM_INVALID;
  }
  if (DM_TRUE != dm__db_thread_allowed())
  {
    return DM_PERM;
  }
  pstSrc = dm__db_raw_conn(pstDb);
  if (NULL == pstSrc)
  {
    return DM_INVALID;
  }

  iNeed = snprintf(acTmpPath, sizeof(acTmpPath), "%s.tmp", pcDstPath);
  if ((iNeed < 0) || ((size_t)iNeed >= sizeof(acTmpPath)))
  {
    return DM_OVERFLOW;
  }
  dm__db_unlink_quiet(acTmpPath);

  iSqlRc = sqlite3_open_v2(acTmpPath, &pstDst, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
  if (SQLITE_OK != iSqlRc)
  {
    if (NULL != pstDst)
    {
      (void)sqlite3_close_v2(pstDst);
    }
    dm__db_unlink_quiet(acTmpPath);
    return dm__db_map_rc(iSqlRc);
  }

  /* 创建后立刻收紧 .tmp 权限至 0600，防止写入窗口暴露敏感数据 */
  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_chmod(NULL, &stFs, acTmpPath, 0600, NULL);
  dm_fs_req_cleanup(&stFs);

  pstBk = sqlite3_backup_init(pstDst, "main", pstSrc, "main");
  if (NULL == pstBk)
  {
    iRc = dm__db_map_rc(sqlite3_errcode(pstDst));
    (void)sqlite3_close_v2(pstDst);
    dm__db_unlink_quiet(acTmpPath);
    return iRc;
  }

  iSqlRc = dm__db_backup_run_steps(pstBk);
  iFinishRc = sqlite3_backup_finish(pstBk);
  (void)sqlite3_close_v2(pstDst);

  if ((SQLITE_DONE != iSqlRc) || (SQLITE_OK != iFinishRc))
  {
    dm__db_unlink_quiet(acTmpPath);
    if ((SQLITE_BUSY == iSqlRc) || (SQLITE_LOCKED == iSqlRc))
    {
      return DM_BUSY;
    }
    return dm__db_map_rc((SQLITE_OK != iFinishRc) ? iFinishRc : iSqlRc);
  }

  memset(&stFs, 0, sizeof(stFs));
  iRc = dm_fs_rename(NULL, &stFs, acTmpPath, pcDstPath, NULL);
  dm_fs_req_cleanup(&stFs);
  if (DM_OK != iRc)
  {
    dm__db_unlink_quiet(acTmpPath);
    return DM_IO;
  }

  memset(&stFs, 0, sizeof(stFs));
  (void)dm_fs_chmod(NULL, &stFs, pcDstPath, 0600, NULL);
  dm_fs_req_cleanup(&stFs);
  return DM_OK;
}
