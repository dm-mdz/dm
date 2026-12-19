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

/* 解析选项位标志（用于 dm_json_read_opts） */
#define DM_JSON_READ_DEFAULT (0u)
#define DM_JSON_READ_NUMBER_AS_RAW (1u << 0u) /* 对应 YYJSON_READ_NUMBER_AS_RAW */

/* 序列化选项位标志（用于 dm_json_write_opts） */
#define DM_JSON_WRITE_COMPACT (0u)          /* 紧凑单行输出（默认） */
#define DM_JSON_WRITE_PRETTY_2SP (1u << 0u) /* 两空格缩进美化输出 */

/* 只读 JSON 节点类型枚举 */
typedef enum dm_json_type
{
  DM_JSON_NONE = 0,
  DM_JSON_NULL,
  DM_JSON_BOOL,
  DM_JSON_INT,
  DM_JSON_UINT,
  DM_JSON_REAL,
  DM_JSON_STR,
  DM_JSON_ARR,
  DM_JSON_OBJ,
  DM_JSON_RAW
} dm_json_type_et;

/* 纯不透明句柄（yyjson.h 仅在 src/json/dm_json.c 内部包含，对外 0 泄露） */
typedef struct dm_json_doc dm_json_doc_t;
typedef struct dm_json_val dm_json_val_t;
typedef struct dm_json_mut_doc dm_json_mut_doc_t;
typedef struct dm_json_mut_val dm_json_mut_val_t;

/* 只读 JSON 对象遍历游标（调用方栈上持有，由 dm_json_obj_iter_init 初始化，无须销毁） */
typedef struct dm_json_obj_iter
{
  size_t uIdx;       /* 下一个待访问键的序号 */
  size_t uMax;       /* 对象键值对总数 */
  const void *pvCur; /* 内部当前节点游标（不透明借用，随文档释放失效） */
} dm_json_obj_iter_st;

/* 安全解析只读 JSON（uMaxBytes==0 使用默认 1MB；超限返 NULL 且 *piErr=DM_OVERFLOW） */
dm_json_doc_t *dm_json_read(dm_in const char *pcText, dm_in size_t uLen, dm_in size_t uMaxBytes,
                            dm_out int *piErr);

/* 带选项解析只读 JSON（uMaxBytes==0 使用默认 1MB；超限返 NULL 且 *piErr=DM_OVERFLOW） */
dm_json_doc_t *dm_json_read_opts(dm_in const char *pcText, dm_in size_t uLen,
                                 dm_in size_t uMaxBytes, dm_in uint32 u32Flags, dm_out int *piErr);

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

/* 只读 DOM 节点类型判定与标量取值（纯借用，NULL 安全；类型不符返回 NULL/DM_FALSE） */
dm_json_type_et dm_json_val_type(dm_in const dm_json_val_t *pstVal);
const char *dm_json_val_str(dm_in const dm_json_val_t *pstVal, dm_out size_t *puLen);
/* 若节点为原始字面量（YYJSON_TYPE_RAW），返回原始串与字节长（puLen 可 NULL），否则返 NULL */
const char *dm_json_val_raw(dm_in const dm_json_val_t *pstVal, dm_out size_t *puLen);
bool_t dm_json_val_int(dm_in const dm_json_val_t *pstVal, dm_out int64 *pi64Out);
bool_t dm_json_val_u64(dm_in const dm_json_val_t *pstVal, dm_out uint64 *pu64Out);
bool_t dm_json_val_double(dm_in const dm_json_val_t *pstVal, dm_out double *pdOut);
bool_t dm_json_val_bool(dm_in const dm_json_val_t *pstVal, dm_out bool_t *pbOut);

/* 只读 DOM 对象与数组查询及遍历（纯借用，随 pstDoc 生命周期失效，NULL 安全） */
const dm_json_val_t *dm_json_obj_get(dm_in const dm_json_val_t *pstObj, dm_in const char *pcKey);
size_t dm_json_obj_size(dm_in const dm_json_val_t *pstObj);
void dm_json_obj_iter_init(dm_in const dm_json_val_t *pstObj, dm_out dm_json_obj_iter_st *pstIt);
bool_t dm_json_obj_iter_next(dm_io dm_json_obj_iter_st *pstIt, dm_out const char **ppcKey,
                             dm_out size_t *puKeyLen, dm_out const dm_json_val_t **ppstVal);
size_t dm_json_arr_size(dm_in const dm_json_val_t *pstArr);
const dm_json_val_t *dm_json_arr_get(dm_in const dm_json_val_t *pstArr, dm_in size_t uIdx);

/* 可变文档构造（bSensitive==DM_TRUE 时所有节点与临时缓冲走敏感分配器，释放前自动擦零） */
dm_json_mut_doc_t *dm_json_mut_new(dm_in bool_t bSensitive);
dm_json_mut_val_t *dm_json_mut_obj(dm_io dm_json_mut_doc_t *pstDoc);
dm_json_mut_val_t *dm_json_mut_arr(dm_io dm_json_mut_doc_t *pstDoc);
dm_json_mut_val_t *dm_json_mut_null(dm_io dm_json_mut_doc_t *pstDoc);
dm_json_mut_val_t *dm_json_mut_bool(dm_io dm_json_mut_doc_t *pstDoc, dm_in bool_t bVal);
dm_json_mut_val_t *dm_json_mut_int(dm_io dm_json_mut_doc_t *pstDoc, dm_in int64 i64Val);
dm_json_mut_val_t *dm_json_mut_u64(dm_io dm_json_mut_doc_t *pstDoc, dm_in uint64 u64Val);
dm_json_mut_val_t *dm_json_mut_double(dm_io dm_json_mut_doc_t *pstDoc, dm_in double dVal);
dm_json_mut_val_t *dm_json_mut_strn(dm_io dm_json_mut_doc_t *pstDoc, dm_in const char *pcVal,
                                    dm_in size_t uLen);
dm_json_mut_val_t *dm_json_mut_copy(dm_io dm_json_mut_doc_t *pstDoc,
                                    dm_in const dm_json_val_t *pstSrc);
void dm_json_mut_set_root(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstRoot);
bool_t dm_json_mut_obj_add_str(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                               dm_in const char *pcKey, dm_in const char *pcVal);
bool_t dm_json_mut_obj_add_int(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                               dm_in const char *pcKey, dm_in int64 i64Val);
bool_t dm_json_mut_obj_add_u64(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                               dm_in const char *pcKey, dm_in uint64 u64Val);
bool_t dm_json_mut_obj_add_bool(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                                dm_in const char *pcKey, dm_in bool_t bVal);
/* 可变对象按键覆盖/新增（拷贝键名至文档内存池）、按键删除及可变数组追加 */
bool_t dm_json_mut_obj_put(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                           dm_in const char *pcKey, dm_io dm_json_mut_val_t *pstVal);
bool_t dm_json_mut_obj_del(dm_io dm_json_mut_val_t *pstObj, dm_in const char *pcKey);
bool_t dm_json_mut_arr_add(dm_io dm_json_mut_val_t *pstArr, dm_io dm_json_mut_val_t *pstVal);
void dm_json_mut_free(dm_io dm_json_mut_doc_t *pstDoc);

/* 序列化可变文档到 DM 账本字符串（须配对 dm_json_free 释放） */
char *dm_json_write(dm_in const dm_json_mut_doc_t *pstDoc, dm_out size_t *puLen);
char *dm_json_write_opts(dm_in const dm_json_mut_doc_t *pstDoc, dm_in uint32 u32Flags,
                         dm_out size_t *puLen);
void dm_json_free(dm_io char *pcStr);

/* 敏感序列化（分配带长度头，须配对 dm_json_free_sensitive 释放并自动安全擦零） */
char *dm_json_write_sensitive(dm_in const dm_json_mut_doc_t *pstDoc, dm_out size_t *puLen);
void dm_json_free_sensitive(dm_io char *pcStr);

#ifdef __cplusplus
}
#endif

#endif /* DM_JSON_H */
