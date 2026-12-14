/**
 ******************************************************************************
 * @file    dm_json.c
 * @brief   DM JSON 封装实现（yyjson 接管 DM SLUB 内存账本 + 体积上限 + SENSJSON 敏感自动擦零；
 *          yyjson.h 仅在本实现文件内包含，公开头 dm/json.h 零泄露）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <yyjson.h>

#include <stdint.h>
#include <string.h>

#define DM_MEM_TAG_JSON DM_MEM_TAG_EXT_6          /* "ext.json" */
#define DM_MEM_TAG_JSON_SENS DM_MEM_TAG_EXT_7     /* "ext.json_sens" */
#define DM__JSON_SENS_MAGIC 0x53454E534A534F4EULL /* "SENSJSON" */

static dm_once_t g_stJsonTagsOnce = DM_ONCE_INIT;

static void dm__json_tags_init_once(void)
{
  dm_mem_tag_name(DM_MEM_TAG_JSON, "ext.json");
  dm_mem_tag_name(DM_MEM_TAG_JSON_SENS, "ext.json_sens");
  return;
}

static void dm__json_tags_register(void)
{
  dm_once(&g_stJsonTagsOnce, dm__json_tags_init_once);
  return;
}

typedef struct dm__json_sens_hdr
{
  uint64 u64Magic;
  uint64 u64Size;
} dm__json_sens_hdr_st;

_Static_assert(sizeof(dm__json_sens_hdr_st) == 16u, "dm__json_sens_hdr_st must be 16 bytes");

struct dm_json_doc
{
  yyjson_doc *pstRaw;
  bool_t bSensitive;
};

struct dm_json_mut_doc
{
  yyjson_mut_doc *pstRaw;
  bool_t bSensitive;
};

/* ==================== 常规分配器（DM_MEM_TAG_JSON = 216） ==================== */

static void *dm__json_alc_malloc(dm_io void *pvCtx, dm_in size_t uSize)
{
  (void)pvCtx;
  dm__json_tags_register();
  return dm_mem_tag_alloc(uSize, DM_MEM_TAG_JSON);
}

static void *dm__json_alc_realloc(dm_io void *pvCtx, dm_io void *pvPtr, dm_in size_t uOldSize,
                                  dm_in size_t uSize)
{
  (void)pvCtx;
  (void)uOldSize;
  if (NULL == pvPtr)
  {
    return dm_mem_tag_alloc(uSize, DM_MEM_TAG_JSON);
  }
  return dm_mem_tag_realloc(pvPtr, uSize);
}

static void dm__json_alc_free(dm_io void *pvCtx, dm_io void *pvPtr)
{
  (void)pvCtx;
  dm_mem_tag_free(pvPtr);
  return;
}

/* ==================== 敏感分配器（DM_MEM_TAG_JSON_SENS = 217） ==================== */

static void *dm__json_sens_malloc(dm_io void *pvCtx, dm_in size_t uSize)
{
  dm__json_sens_hdr_st *pstHdr = NULL;

  (void)pvCtx;
  if (uSize > (SIZE_MAX - sizeof(dm__json_sens_hdr_st)))
  {
    return NULL;
  }
  dm__json_tags_register();
  pstHdr = (dm__json_sens_hdr_st *)dm_mem_tag_alloc(sizeof(dm__json_sens_hdr_st) + uSize,
                                                    DM_MEM_TAG_JSON_SENS);
  if (NULL == pstHdr)
  {
    return NULL;
  }
  pstHdr->u64Magic = DM__JSON_SENS_MAGIC;
  pstHdr->u64Size = (uint64)uSize;
  return pstHdr + 1;
}

static void dm__json_sens_free(dm_io void *pvCtx, dm_io void *pvPtr)
{
  dm__json_sens_hdr_st *pstHdr = NULL;
  size_t uTotal = 0u;

  (void)pvCtx;
  if (NULL == pvPtr)
  {
    return;
  }
  pstHdr = ((dm__json_sens_hdr_st *)pvPtr) - 1;
  if (DM__JSON_SENS_MAGIC != pstHdr->u64Magic)
  {
    return;
  }
  if (pstHdr->u64Size > (uint64)(SIZE_MAX - sizeof(dm__json_sens_hdr_st)))
  {
    return;
  }
  uTotal = sizeof(dm__json_sens_hdr_st) + (size_t)pstHdr->u64Size;
  dm_mem_zeroize(pstHdr, uTotal);
  dm_mem_tag_free(pstHdr);
  return;
}

/* 敏感扩容禁止底层 realloc：分配新块 -> 拷贝 -> 擦零旧载荷+旧头 -> 释放旧块 */
static void *dm__json_sens_realloc(dm_io void *pvCtx, dm_io void *pvPtr, dm_in size_t uOldSize,
                                   dm_in size_t uSize)
{
  dm__json_sens_hdr_st *pstOldHdr = NULL;
  void *pvNew = NULL;
  size_t uCopy = 0u;
  size_t uRealOld = 0u;

  (void)uOldSize;
  if (NULL == pvPtr)
  {
    return dm__json_sens_malloc(pvCtx, uSize);
  }
  if (0u == uSize)
  {
    dm__json_sens_free(pvCtx, pvPtr);
    return NULL;
  }
  pstOldHdr = ((dm__json_sens_hdr_st *)pvPtr) - 1;
  if (DM__JSON_SENS_MAGIC != pstOldHdr->u64Magic)
  {
    return NULL;
  }
  if (pstOldHdr->u64Size > (uint64)(SIZE_MAX - sizeof(dm__json_sens_hdr_st)))
  {
    return NULL;
  }
  uRealOld = (size_t)pstOldHdr->u64Size;
  pvNew = dm__json_sens_malloc(pvCtx, uSize);
  if (NULL == pvNew)
  {
    return NULL;
  }
  uCopy = (uRealOld < uSize) ? uRealOld : uSize;
  if (uCopy > 0u)
  {
    memcpy(pvNew, pvPtr, uCopy);
  }
  dm_mem_zeroize(pstOldHdr, sizeof(dm__json_sens_hdr_st) + uRealOld);
  dm_mem_tag_free(pstOldHdr);
  return pvNew;
}

static yyjson_alc dm__json_get_alc(dm_in bool_t bSensitive)
{
  yyjson_alc stAlc;

  if (DM_TRUE == bSensitive)
  {
    stAlc.malloc = dm__json_sens_malloc;
    stAlc.realloc = dm__json_sens_realloc;
    stAlc.free = dm__json_sens_free;
    stAlc.ctx = NULL;
  }
  else
  {
    stAlc.malloc = dm__json_alc_malloc;
    stAlc.realloc = dm__json_alc_realloc;
    stAlc.free = dm__json_alc_free;
    stAlc.ctx = NULL;
  }
  return stAlc;
}

/* ==================== 只读文档解析与 JSON Pointer 查询 ==================== */

static dm_json_doc_t *dm__json_read_impl(dm_in const char *pcText, dm_in size_t uLen,
                                         dm_in size_t uMaxBytes, dm_in bool_t bSensitive,
                                         dm_out int *piErr)
{
  size_t uLimit = (0u == uMaxBytes) ? (size_t)DM_JSON_DEFAULT_MAX_BYTES : uMaxBytes;
  yyjson_alc stAlc;
  yyjson_read_err stErr;
  yyjson_doc *pstRaw = NULL;
  dm_json_doc_t *pstDoc = NULL;
  int iTag = (DM_TRUE == bSensitive) ? DM_MEM_TAG_JSON_SENS : DM_MEM_TAG_JSON;

  if (NULL != piErr)
  {
    *piErr = DM_OK;
  }
  if ((NULL == pcText) || (0u == uLen))
  {
    if (NULL != piErr)
    {
      *piErr = DM_INVALID;
    }
    return NULL;
  }
  if (uLen > uLimit)
  {
    if (NULL != piErr)
    {
      *piErr = DM_OVERFLOW;
    }
    return NULL;
  }

  stAlc = dm__json_get_alc(bSensitive);
  memset(&stErr, 0, sizeof(stErr));
  /* YYJSON_READ_NOFLAG：严格 RFC 8259，拒绝注释、尾逗号、NaN/Infinity 与非法 UTF-8 */
  pstRaw = yyjson_read_opts((char *)pcText, uLen, YYJSON_READ_NOFLAG, &stAlc, &stErr);
  if (NULL == pstRaw)
  {
    if (NULL != piErr)
    {
      *piErr = (YYJSON_READ_ERROR_MEMORY_ALLOCATION == stErr.code) ? DM_ALLOC : DM_JSON_SYNTAX;
    }
    return NULL;
  }

  pstDoc = (dm_json_doc_t *)dm_mem_tag_alloc(sizeof(dm_json_doc_t), iTag);
  if (NULL == pstDoc)
  {
    yyjson_doc_free(pstRaw);
    if (NULL != piErr)
    {
      *piErr = DM_ALLOC;
    }
    return NULL;
  }
  pstDoc->pstRaw = pstRaw;
  pstDoc->bSensitive = bSensitive;
  return pstDoc;
}

dm_json_doc_t *dm_json_read(dm_in const char *pcText, dm_in size_t uLen, dm_in size_t uMaxBytes,
                            dm_out int *piErr)
{
  return dm__json_read_impl(pcText, uLen, uMaxBytes, DM_FALSE, piErr);
}

dm_json_doc_t *dm_json_read_sensitive(dm_in const char *pcText, dm_in size_t uLen,
                                      dm_in size_t uMaxBytes, dm_out int *piErr)
{
  return dm__json_read_impl(pcText, uLen, uMaxBytes, DM_TRUE, piErr);
}

const dm_json_val_t *dm_json_doc_root(dm_in const dm_json_doc_t *pstDoc)
{
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw))
  {
    return NULL;
  }
  return (const dm_json_val_t *)yyjson_doc_get_root(pstDoc->pstRaw);
}

void dm_json_doc_free(dm_io dm_json_doc_t *pstDoc)
{
  if (NULL == pstDoc)
  {
    return;
  }
  if (NULL != pstDoc->pstRaw)
  {
    yyjson_doc_free(pstDoc->pstRaw);
    pstDoc->pstRaw = NULL;
  }
  if (DM_TRUE == pstDoc->bSensitive)
  {
    dm_mem_zeroize(pstDoc, sizeof(*pstDoc));
  }
  dm_mem_tag_free(pstDoc);
  return;
}

static yyjson_val *dm__json_ptr_resolve(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr)
{
  yyjson_val *pstRaw = (yyjson_val *)pstRoot;

  if ((NULL == pstRaw) || (NULL == pcPtr))
  {
    return NULL;
  }
  return yyjson_ptr_get(pstRaw, pcPtr);
}

const char *dm_json_str(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr,
                        dm_in const char *pcDef)
{
  yyjson_val *pstVal = dm__json_ptr_resolve(pstRoot, pcPtr);

  if ((NULL == pstVal) || (!yyjson_is_str(pstVal)))
  {
    return pcDef;
  }
  return yyjson_get_str(pstVal);
}

int64 dm_json_int(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr, dm_in int64 i64Def)
{
  yyjson_val *pstVal = dm__json_ptr_resolve(pstRoot, pcPtr);

  if (NULL == pstVal)
  {
    return i64Def;
  }
  if (yyjson_is_sint(pstVal))
  {
    return (int64)yyjson_get_sint(pstVal);
  }
  if (yyjson_is_uint(pstVal))
  {
    uint64 u64Val = (uint64)yyjson_get_uint(pstVal);
    if (u64Val <= (uint64)INT64_MAX)
    {
      return (int64)u64Val;
    }
  }
  return i64Def;
}

uint64 dm_json_u64(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr, dm_in uint64 u64Def)
{
  yyjson_val *pstVal = dm__json_ptr_resolve(pstRoot, pcPtr);

  if (NULL == pstVal)
  {
    return u64Def;
  }
  if (yyjson_is_uint(pstVal))
  {
    return (uint64)yyjson_get_uint(pstVal);
  }
  if (yyjson_is_sint(pstVal))
  {
    int64 i64Val = (int64)yyjson_get_sint(pstVal);
    if (i64Val >= 0)
    {
      return (uint64)i64Val;
    }
  }
  return u64Def;
}

double dm_json_double(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr,
                      dm_in double dDef)
{
  yyjson_val *pstVal = dm__json_ptr_resolve(pstRoot, pcPtr);

  if ((NULL == pstVal) || (!yyjson_is_num(pstVal)))
  {
    return dDef;
  }
  return yyjson_get_num(pstVal);
}

bool_t dm_json_bool(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr, dm_in bool_t bDef)
{
  yyjson_val *pstVal = dm__json_ptr_resolve(pstRoot, pcPtr);

  if ((NULL == pstVal) || (!yyjson_is_bool(pstVal)))
  {
    return bDef;
  }
  return yyjson_get_bool(pstVal) ? DM_TRUE : DM_FALSE;
}

/* ==================== 可变文档构造与序列化 ==================== */

dm_json_mut_doc_t *dm_json_mut_new(dm_in bool_t bSensitive)
{
  yyjson_alc stAlc = dm__json_get_alc(bSensitive);
  yyjson_mut_doc *pstRaw = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  int iTag = (DM_TRUE == bSensitive) ? DM_MEM_TAG_JSON_SENS : DM_MEM_TAG_JSON;

  pstRaw = yyjson_mut_doc_new(&stAlc);
  if (NULL == pstRaw)
  {
    return NULL;
  }
  pstDoc = (dm_json_mut_doc_t *)dm_mem_tag_alloc(sizeof(dm_json_mut_doc_t), iTag);
  if (NULL == pstDoc)
  {
    yyjson_mut_doc_free(pstRaw);
    return NULL;
  }
  pstDoc->pstRaw = pstRaw;
  pstDoc->bSensitive = bSensitive;
  return pstDoc;
}

dm_json_mut_val_t *dm_json_mut_obj(dm_io dm_json_mut_doc_t *pstDoc)
{
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw))
  {
    return NULL;
  }
  return (dm_json_mut_val_t *)yyjson_mut_obj(pstDoc->pstRaw);
}

dm_json_mut_val_t *dm_json_mut_arr(dm_io dm_json_mut_doc_t *pstDoc)
{
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw))
  {
    return NULL;
  }
  return (dm_json_mut_val_t *)yyjson_mut_arr(pstDoc->pstRaw);
}

void dm_json_mut_set_root(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstRoot)
{
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw))
  {
    return;
  }
  yyjson_mut_doc_set_root(pstDoc->pstRaw, (yyjson_mut_val *)pstRoot);
  return;
}

bool_t dm_json_mut_obj_add_str(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                               dm_in const char *pcKey, dm_in const char *pcVal)
{
  yyjson_mut_val *pstK = NULL;
  yyjson_mut_val *pstV = NULL;

  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw) || (NULL == pstObj) || (NULL == pcKey) ||
      (NULL == pcVal))
  {
    return DM_FALSE;
  }
  pstK = yyjson_mut_strcpy(pstDoc->pstRaw, pcKey);
  pstV = yyjson_mut_strcpy(pstDoc->pstRaw, pcVal);
  if ((NULL == pstK) || (NULL == pstV))
  {
    return DM_FALSE;
  }
  return yyjson_mut_obj_add((yyjson_mut_val *)pstObj, pstK, pstV) ? DM_TRUE : DM_FALSE;
}

bool_t dm_json_mut_obj_add_int(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                               dm_in const char *pcKey, dm_in int64 i64Val)
{
  yyjson_mut_val *pstK = NULL;
  yyjson_mut_val *pstV = NULL;

  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw) || (NULL == pstObj) || (NULL == pcKey))
  {
    return DM_FALSE;
  }
  pstK = yyjson_mut_strcpy(pstDoc->pstRaw, pcKey);
  pstV = yyjson_mut_sint(pstDoc->pstRaw, (int64_t)i64Val);
  if ((NULL == pstK) || (NULL == pstV))
  {
    return DM_FALSE;
  }
  return yyjson_mut_obj_add((yyjson_mut_val *)pstObj, pstK, pstV) ? DM_TRUE : DM_FALSE;
}

bool_t dm_json_mut_obj_add_u64(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                               dm_in const char *pcKey, dm_in uint64 u64Val)
{
  yyjson_mut_val *pstK = NULL;
  yyjson_mut_val *pstV = NULL;

  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw) || (NULL == pstObj) || (NULL == pcKey))
  {
    return DM_FALSE;
  }
  pstK = yyjson_mut_strcpy(pstDoc->pstRaw, pcKey);
  pstV = yyjson_mut_uint(pstDoc->pstRaw, (uint64_t)u64Val);
  if ((NULL == pstK) || (NULL == pstV))
  {
    return DM_FALSE;
  }
  return yyjson_mut_obj_add((yyjson_mut_val *)pstObj, pstK, pstV) ? DM_TRUE : DM_FALSE;
}

bool_t dm_json_mut_obj_add_bool(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                                dm_in const char *pcKey, dm_in bool_t bVal)
{
  yyjson_mut_val *pstK = NULL;
  yyjson_mut_val *pstV = NULL;

  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw) || (NULL == pstObj) || (NULL == pcKey))
  {
    return DM_FALSE;
  }
  pstK = yyjson_mut_strcpy(pstDoc->pstRaw, pcKey);
  pstV = yyjson_mut_bool(pstDoc->pstRaw, (DM_FALSE != bVal));
  if ((NULL == pstK) || (NULL == pstV))
  {
    return DM_FALSE;
  }
  return yyjson_mut_obj_add((yyjson_mut_val *)pstObj, pstK, pstV) ? DM_TRUE : DM_FALSE;
}

void dm_json_mut_free(dm_io dm_json_mut_doc_t *pstDoc)
{
  if (NULL == pstDoc)
  {
    return;
  }
  if (NULL != pstDoc->pstRaw)
  {
    yyjson_mut_doc_free(pstDoc->pstRaw);
    pstDoc->pstRaw = NULL;
  }
  if (DM_TRUE == pstDoc->bSensitive)
  {
    dm_mem_zeroize(pstDoc, sizeof(*pstDoc));
  }
  dm_mem_tag_free(pstDoc);
  return;
}

char *dm_json_write(dm_in const dm_json_mut_doc_t *pstDoc, dm_out size_t *puLen)
{
  yyjson_alc stAlc = dm__json_get_alc(DM_FALSE);

  if (NULL != puLen)
  {
    *puLen = 0u;
  }
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw))
  {
    return NULL;
  }
  return yyjson_mut_write_opts(pstDoc->pstRaw, YYJSON_WRITE_NOFLAG, &stAlc, puLen, NULL);
}

void dm_json_free(dm_io char *pcStr)
{
  if (NULL == pcStr)
  {
    return;
  }
  dm_mem_tag_free(pcStr);
  return;
}

char *dm_json_write_sensitive(dm_in const dm_json_mut_doc_t *pstDoc, dm_out size_t *puLen)
{
  yyjson_alc stAlc = dm__json_get_alc(DM_TRUE);

  if (NULL != puLen)
  {
    *puLen = 0u;
  }
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw))
  {
    return NULL;
  }
  return yyjson_mut_write_opts(pstDoc->pstRaw, YYJSON_WRITE_NOFLAG, &stAlc, puLen, NULL);
}

void dm_json_free_sensitive(dm_io char *pcStr)
{
  dm__json_sens_free(NULL, pcStr);
  return;
}
