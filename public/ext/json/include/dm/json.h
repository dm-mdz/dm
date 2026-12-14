/**
 ******************************************************************************
 * @file    json.h
 * @brief   DM JSON 封装（底层采用 yyjson 接管 DM SLUB 内存账本 + 体积上限防护 + 敏感自动擦零；
 *          严格使用纯不透明句柄，零 yyjson.h 头文件泄露）。
 *          全函数线程安全（依赖 DM SLUB 每线程无锁分配器）。
 ******************************************************************************
 */
#ifndef DM_JSON_H
#define DM_JSON_H

#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define DM_JSON_SYNTAX (DM_ERR_EXT_BASE - 32)     /* -101032：JSON 语法错误或非法 UTF-8 */
#define DM_JSON_DEFAULT_MAX_BYTES (1024u * 1024u) /* 默认最大 JSON 体积 1MB */

/* 纯不透明句柄（yyjson.h 仅在 src/json/dm_json.c 内部包含，对外 0 泄露） */
typedef struct dm_json_doc dm_json_doc_t;
typedef struct dm_json_val dm_json_val_t;
typedef struct dm_json_mut_doc dm_json_mut_doc_t;
typedef struct dm_json_mut_val dm_json_mut_val_t;

/* 安全解析只读 JSON（uMaxBytes==0 使用默认 1MB；超限返 NULL 且 *piErr=DM_OVERFLOW） */
dm_json_doc_t *dm_json_read(dm_in const char *pcText, dm_in size_t uLen, dm_in size_t uMaxBytes,
                            dm_out int *piErr);

/* 敏感 JSON 解析（全程走内部敏感分配器，dm_json_doc_free 时自动擦零全部 AST 内存） */
dm_json_doc_t *dm_json_read_sensitive(dm_in const char *pcText, dm_in size_t uLen,
                                      dm_in size_t uMaxBytes, dm_out int *piErr);

/* 获取只读文档根节点（只借用，随 pstDoc 生命周期失效）与释放文档 */
const dm_json_val_t *dm_json_doc_root(dm_in const dm_json_doc_t *pstDoc);
void dm_json_doc_free(dm_io dm_json_doc_t *pstDoc);

/* 按 RFC 6901 JSON Pointer 取值（如 "/user/id"），缺失或类型不符返回默认值 */
const char *dm_json_str(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr,
                        dm_in const char *pcDef);
int64 dm_json_int(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr, dm_in int64 i64Def);
uint64 dm_json_u64(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr,
                   dm_in uint64 u64Def);
double dm_json_double(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr,
                      dm_in double dDef);
bool_t dm_json_bool(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr, dm_in bool_t bDef);

/* 可变文档构造（bSensitive==DM_TRUE 时所有节点与临时缓冲走敏感分配器，释放前自动擦零） */
dm_json_mut_doc_t *dm_json_mut_new(dm_in bool_t bSensitive);
dm_json_mut_val_t *dm_json_mut_obj(dm_io dm_json_mut_doc_t *pstDoc);
dm_json_mut_val_t *dm_json_mut_arr(dm_io dm_json_mut_doc_t *pstDoc);
void dm_json_mut_set_root(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstRoot);
bool_t dm_json_mut_obj_add_str(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                               dm_in const char *pcKey, dm_in const char *pcVal);
bool_t dm_json_mut_obj_add_int(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                               dm_in const char *pcKey, dm_in int64 i64Val);
bool_t dm_json_mut_obj_add_u64(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                               dm_in const char *pcKey, dm_in uint64 u64Val);
bool_t dm_json_mut_obj_add_bool(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                                dm_in const char *pcKey, dm_in bool_t bVal);
void dm_json_mut_free(dm_io dm_json_mut_doc_t *pstDoc);

/* 序列化可变文档到 DM 账本字符串（须配对 dm_json_free 释放） */
char *dm_json_write(dm_in const dm_json_mut_doc_t *pstDoc, dm_out size_t *puLen);
void dm_json_free(dm_io char *pcStr);

/* 敏感序列化（分配带长度头，须配对 dm_json_free_sensitive 释放并自动安全擦零） */
char *dm_json_write_sensitive(dm_in const dm_json_mut_doc_t *pstDoc, dm_out size_t *puLen);
void dm_json_free_sensitive(dm_io char *pcStr);

#ifdef __cplusplus
}
#endif

#endif /* DM_JSON_H */
