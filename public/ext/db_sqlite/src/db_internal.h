/**
 ******************************************************************************
 * @file    db_internal.h
 * @brief   public/ext/db_sqlite 模块私有桥接声明（仅 db.c 与 db_migrate.c 内部包含）。
 ******************************************************************************
 */
#ifndef DM_DB_INTERNAL_H
#define DM_DB_INTERNAL_H

#include <dm/db.h>
#include <dm/mem.h>
#include <sqlite3.h>

/* 本扩展私有内存标签（映射到核心预留槽，不污染公共头文件） */
#define DM_MEM_TAG_DB DM_MEM_TAG_EXT_5 /* "ext.sqlite" */

int dm__db_map_rc(dm_in int iSqlRc);
bool_t dm__db_thread_allowed(void);
sqlite3 *dm__db_raw_conn(dm_in dm_db_st *pstDb);

#endif /* DM_DB_INTERNAL_H */
