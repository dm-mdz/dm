/**
 ******************************************************************************
 * @file    db.h
 * @brief   DM SQLite WAL 封装与后台唯一串行 DB 线程队列（0 泄露 sqlite3.h）。
 *          - dm_db_open/close/submit 仅在主循环线程调用；
 *          - dm_db_begin/commit/exec/prep/step/migrate/backup 仅限初始化阶段或 pfJob 回调内调用，
 *            严禁主循环线程直接读写数据库阻塞事件循环。
 ******************************************************************************
 */
#ifndef DM_DB_H
#define DM_DB_H

#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define DM_DB_CONSTRAINT (DM_ERR_EXT_BASE - 16) /* -101016: SQLite constraint */
#define DM_DB_CORRUPT (DM_ERR_EXT_BASE - 17)    /* -101017: DB corrupt/downgrade */

#define DM_DB_ROW 1           /* dm_db_step 返回值：读取到一行结果 */
#define DM_DB_DONE 0          /* dm_db_step 返回值：语句执行完成（等价 DM_OK） */
#define DM_DB_QUEUE_MAX 4096u /* 后台 DB 任务队列上限，满时 submit 返 DM_BUSY */
#define DM_DB_BUSY_TIMEOUT_MS 5000u

typedef struct dm_db dm_db_st;
typedef struct dm_stmt dm_stmt_st;

/* 后台唯一 DB 线程内执行的任务函数（返回 DM_OK 或负数错误码） */
typedef int (*dm_db_job_fn)(dm_in dm_db_st *pstDb, dm_io void *pvUser);

/* 任务完成后自动回到主循环线程触发的收尾回调（可为 NULL） */
typedef void (*dm_db_done_fn)(dm_in int iRc, dm_io void *pvUser);

/* DB 线程运行期只读统计 */
typedef struct dm_db_stats
{
  uint64 u64JobsSubmitted;
  uint64 u64JobsCompleted;
  uint64 u64JobsRejected;
  uint32 u32QueueCur;
  uint32 u32QueuePeak;
} dm_db_stats_st;

/* 打开数据库、设置 WAL+NORMAL+5s超时 并启动唯一后台串行 DB 线程（UTF-8 路径，0600 权限） */
int dm_db_open(dm_in const char *pcDbPath);

/* 获取初始化阶段的只读/迁移句柄（仅 dm_in_init() 阶段允许用于建表迁移，运行期返回 NULL） */
dm_db_st *dm_db_init_handle(void);

/* 排空全部在途 DB 任务、执行 WAL checkpoint(TRUNCATE) 并关闭后台线程与连接 */
void dm_db_close(void);

/* 主线程异步投递数据库任务到后台唯一线程串行执行，完成后自动回主线程调 pfDone */
int dm_db_submit(dm_in dm_db_job_fn pfJob, dm_in dm_db_done_fn pfDone, dm_io void *pvUser);

/* 查询统计快照（主线程调用） */
void dm_db_stats_get(dm_out dm_db_stats_st *pstOut);

/* -------- 以下接口仅限初始化阶段或 pfJob 后台 DB 线程内调用 -------- */

int dm_db_begin(dm_in dm_db_st *pstDb);
int dm_db_commit(dm_in dm_db_st *pstDb);
void dm_db_rollback(dm_in dm_db_st *pstDb);

int dm_db_exec(dm_in dm_db_st *pstDb, dm_in const char *pcSql);
int dm_db_prep(dm_in dm_db_st *pstDb, dm_in const char *pcSql, dm_out dm_stmt_st **ppstStmt);

int dm_db_bind_int(dm_in dm_stmt_st *pstStmt, dm_in int iIdx, dm_in int iVal);
int dm_db_bind_int64(dm_in dm_stmt_st *pstStmt, dm_in int iIdx, dm_in int64 i64Val);
int dm_db_bind_double(dm_in dm_stmt_st *pstStmt, dm_in int iIdx, dm_in double dVal);
int dm_db_bind_text(dm_in dm_stmt_st *pstStmt, dm_in int iIdx, dm_in const char *pcText,
                    dm_in int iLen);
int dm_db_bind_blob(dm_in dm_stmt_st *pstStmt, dm_in int iIdx, dm_in const void *pvData,
                    dm_in uint32 u32Len);
int dm_db_bind_null(dm_in dm_stmt_st *pstStmt, dm_in int iIdx);

/* 单步执行：有行返 DM_DB_ROW(1)，完成返 DM_OK(0)，失败返负数 DM_* 错误码 */
int dm_db_step(dm_in dm_stmt_st *pstStmt);

int dm_db_col_int(dm_in dm_stmt_st *pstStmt, dm_in int iCol);
int64 dm_db_col_int64(dm_in dm_stmt_st *pstStmt, dm_in int iCol);
double dm_db_col_double(dm_in dm_stmt_st *pstStmt, dm_in int iCol);
const char *dm_db_col_text(dm_in dm_stmt_st *pstStmt, dm_in int iCol);
const void *dm_db_col_blob(dm_in dm_stmt_st *pstStmt, dm_in int iCol, dm_out uint32 *pu32Len);
bool_t dm_db_col_is_null(dm_in dm_stmt_st *pstStmt, dm_in int iCol);

int dm_db_changes(dm_in dm_db_st *pstDb);
int64 dm_db_last_rowid(dm_in dm_db_st *pstDb);
void dm_db_reset(dm_in dm_stmt_st *pstStmt);
void dm_db_finalize(dm_io dm_stmt_st *pstStmt);

/* 按模块名幂等执行版本迁移（自动维护 dm_schema_version 表，每步单事务原子推进） */
int dm_db_migrate(dm_in dm_db_st *pstDb, dm_in const char *pcMod, dm_in const char *const *ppcSqls,
                  dm_in uint32 u32Count);

/* 在线热备份数据库到 pcDstPath（先写 .tmp 再原子重命名） */
int dm_db_backup(dm_in dm_db_st *pstDb, dm_in const char *pcDstPath);

#ifdef __cplusplus
}
#endif

#endif /* DM_DB_H */
