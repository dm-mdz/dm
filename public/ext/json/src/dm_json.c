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

typedef struct dm__json_read_cfg
{
  size_t uMaxBytes;
  uint32 u32Flags;
  bool_t bSensitive;
} dm__json_read_cfg_st;

static dm_json_doc_t *dm__json_read_impl(dm_in const char *pcText, dm_in size_t uLen,
                                         dm_in const dm__json_read_cfg_st *pstCfg,
                                         dm_out int *piErr)
{
  size_t uLimit = (0u == pstCfg->uMaxBytes) ? (size_t)DM_JSON_DEFAULT_MAX_BYTES : pstCfg->uMaxBytes;
  yyjson_alc stAlc;
  yyjson_read_err stErr;
  yyjson_read_flag uRawFlags = YYJSON_READ_NOFLAG;
  yyjson_doc *pstRaw = NULL;
  dm_json_doc_t *pstDoc = NULL;
  int iTag = (DM_TRUE == pstCfg->bSensitive) ? DM_MEM_TAG_JSON_SENS : DM_MEM_TAG_JSON;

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

  stAlc = dm__json_get_alc(pstCfg->bSensitive);
  memset(&stErr, 0, sizeof(stErr));
  /* 默认 YYJSON_READ_NOFLAG：严格 RFC 8259，拒绝注释、尾逗号、NaN/Infinity 与非法 UTF-8 */
  if (0u != (pstCfg->u32Flags & DM_JSON_READ_NUMBER_AS_RAW))
  {
    uRawFlags |= YYJSON_READ_NUMBER_AS_RAW;
  }
  pstRaw = yyjson_read_opts((char *)pcText, uLen, uRawFlags, &stAlc, &stErr);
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
  pstDoc->bSensitive = pstCfg->bSensitive;
  return pstDoc;
}

dm_json_doc_t *dm_json_read_opts(dm_in const char *pcText, dm_in size_t uLen,
                                 dm_in size_t uMaxBytes, dm_in uint32 u32Flags, dm_out int *piErr)
{
  dm__json_read_cfg_st stCfg;

  stCfg.uMaxBytes = uMaxBytes;
  stCfg.u32Flags = u32Flags;
  stCfg.bSensitive = DM_FALSE;
  return dm__json_read_impl(pcText, uLen, &stCfg, piErr);
}

dm_json_doc_t *dm_json_read(dm_in const char *pcText, dm_in size_t uLen, dm_in size_t uMaxBytes,
                            dm_out int *piErr)
{
  return dm_json_read_opts(pcText, uLen, uMaxBytes, DM_JSON_READ_DEFAULT, piErr);
}

dm_json_doc_t *dm_json_read_sensitive(dm_in const char *pcText, dm_in size_t uLen,
                                      dm_in size_t uMaxBytes, dm_out int *piErr)
{
  dm__json_read_cfg_st stCfg;

  stCfg.uMaxBytes = uMaxBytes;
  stCfg.u32Flags = DM_JSON_READ_DEFAULT;
  stCfg.bSensitive = DM_TRUE;
  return dm__json_read_impl(pcText, uLen, &stCfg, piErr);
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

/* ==================== 只读 DOM 节点查询与遍历 ==================== */

dm_json_type_et dm_json_val_type(dm_in const dm_json_val_t *pstVal)
{
  const yyjson_val *pstRaw = (const yyjson_val *)pstVal;

  if (NULL == pstRaw)
  {
    return DM_JSON_NONE;
  }
  switch (yyjson_get_type(pstRaw))
  {
  case YYJSON_TYPE_NULL:
    return DM_JSON_NULL;
  case YYJSON_TYPE_BOOL:
    return DM_JSON_BOOL;
  case YYJSON_TYPE_NUM:
    switch (yyjson_get_subtype(pstRaw))
    {
    case YYJSON_SUBTYPE_SINT:
      return DM_JSON_INT;
    case YYJSON_SUBTYPE_UINT:
      return DM_JSON_UINT;
    case YYJSON_SUBTYPE_REAL:
      return DM_JSON_REAL;
    default:
      return DM_JSON_NONE;
    }
  case YYJSON_TYPE_STR:
    return DM_JSON_STR;
  case YYJSON_TYPE_ARR:
    return DM_JSON_ARR;
  case YYJSON_TYPE_OBJ:
    return DM_JSON_OBJ;
  case YYJSON_TYPE_RAW:
    return DM_JSON_RAW;
  default:
    return DM_JSON_NONE;
  }
}

const char *dm_json_val_str(dm_in const dm_json_val_t *pstVal, dm_out size_t *puLen)
{
  const yyjson_val *pstRaw = (const yyjson_val *)pstVal;

  if (NULL != puLen)
  {
    *puLen = 0u;
  }
  if ((NULL == pstRaw) || (!yyjson_is_str(pstRaw)))
  {
    return NULL;
  }
  if (NULL != puLen)
  {
    *puLen = yyjson_get_len(pstRaw);
  }
  return yyjson_get_str(pstRaw);
}

const char *dm_json_val_raw(dm_in const dm_json_val_t *pstVal, dm_out size_t *puLen)
{
  const yyjson_val *pstRaw = (const yyjson_val *)pstVal;

  if (NULL != puLen)
  {
    *puLen = 0u;
  }
  if ((NULL == pstRaw) || (!yyjson_is_raw(pstRaw)))
  {
    return NULL;
  }
  if (NULL != puLen)
  {
    *puLen = yyjson_get_len(pstRaw);
  }
  return yyjson_get_raw(pstRaw);
}

bool_t dm_json_val_int(dm_in const dm_json_val_t *pstVal, dm_out int64 *pi64Out)
{
  const yyjson_val *pstRaw = (const yyjson_val *)pstVal;

  if ((NULL == pstRaw) || (NULL == pi64Out))
  {
    return DM_FALSE;
  }
  if (yyjson_is_sint(pstRaw))
  {
    *pi64Out = (int64)yyjson_get_sint(pstRaw);
    return DM_TRUE;
  }
  if (yyjson_is_uint(pstRaw))
  {
    uint64 u64Val = (uint64)yyjson_get_uint(pstRaw);
    if (u64Val <= (uint64)INT64_MAX)
    {
      *pi64Out = (int64)u64Val;
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t dm_json_val_u64(dm_in const dm_json_val_t *pstVal, dm_out uint64 *pu64Out)
{
  const yyjson_val *pstRaw = (const yyjson_val *)pstVal;

  if ((NULL == pstRaw) || (NULL == pu64Out))
  {
    return DM_FALSE;
  }
  if (yyjson_is_uint(pstRaw))
  {
    *pu64Out = (uint64)yyjson_get_uint(pstRaw);
    return DM_TRUE;
  }
  if (yyjson_is_sint(pstRaw))
  {
    int64 i64Val = (int64)yyjson_get_sint(pstRaw);
    if (i64Val >= 0)
    {
      *pu64Out = (uint64)i64Val;
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t dm_json_val_double(dm_in const dm_json_val_t *pstVal, dm_out double *pdOut)
{
  const yyjson_val *pstRaw = (const yyjson_val *)pstVal;

  if ((NULL == pstRaw) || (NULL == pdOut) || (!yyjson_is_num(pstRaw)))
  {
    return DM_FALSE;
  }
  *pdOut = yyjson_get_num(pstRaw);
  return DM_TRUE;
}

bool_t dm_json_val_bool(dm_in const dm_json_val_t *pstVal, dm_out bool_t *pbOut)
{
  const yyjson_val *pstRaw = (const yyjson_val *)pstVal;

  if ((NULL == pstRaw) || (NULL == pbOut) || (!yyjson_is_bool(pstRaw)))
  {
    return DM_FALSE;
  }
  *pbOut = yyjson_get_bool(pstRaw) ? DM_TRUE : DM_FALSE;
  return DM_TRUE;
}

const dm_json_val_t *dm_json_obj_get(dm_in const dm_json_val_t *pstObj, dm_in const char *pcKey)
{
  if ((NULL == pstObj) || (NULL == pcKey))
  {
    return NULL;
  }
  return (const dm_json_val_t *)yyjson_obj_get((const yyjson_val *)pstObj, pcKey);
}

size_t dm_json_obj_size(dm_in const dm_json_val_t *pstObj)
{
  if (NULL == pstObj)
  {
    return 0u;
  }
  return yyjson_obj_size((const yyjson_val *)pstObj);
}

void dm_json_obj_iter_init(dm_in const dm_json_val_t *pstObj, dm_out dm_json_obj_iter_st *pstIt)
{
  yyjson_obj_iter stRaw;

  if (NULL == pstIt)
  {
    return;
  }
  pstIt->uIdx = 0u;
  pstIt->uMax = 0u;
  pstIt->pvCur = NULL;
  if (NULL == pstObj)
  {
    return;
  }
  memset(&stRaw, 0, sizeof(stRaw));
  if (yyjson_obj_iter_init((const yyjson_val *)pstObj, &stRaw))
  {
    pstIt->uIdx = stRaw.idx;
    pstIt->uMax = stRaw.max;
    pstIt->pvCur = (const void *)stRaw.cur;
  }
  return;
}

bool_t dm_json_obj_iter_next(dm_io dm_json_obj_iter_st *pstIt, dm_out const char **ppcKey,
                             dm_out size_t *puKeyLen, dm_out const dm_json_val_t **ppstVal)
{
  yyjson_obj_iter stRaw;
  yyjson_val *pstKey = NULL;

  if (NULL != ppcKey)
  {
    *ppcKey = NULL;
  }
  if (NULL != puKeyLen)
  {
    *puKeyLen = 0u;
  }
  if (NULL != ppstVal)
  {
    *ppstVal = NULL;
  }
  if ((NULL == pstIt) || (NULL == pstIt->pvCur) || (pstIt->uIdx >= pstIt->uMax))
  {
    return DM_FALSE;
  }
  stRaw.idx = pstIt->uIdx;
  stRaw.max = pstIt->uMax;
  stRaw.cur = (yyjson_val *)pstIt->pvCur;
  stRaw.obj = NULL;
  pstKey = yyjson_obj_iter_next(&stRaw);
  pstIt->uIdx = stRaw.idx;
  pstIt->uMax = stRaw.max;
  pstIt->pvCur = (const void *)stRaw.cur;
  if (NULL == pstKey)
  {
    return DM_FALSE;
  }
  if (NULL != ppcKey)
  {
    *ppcKey = yyjson_get_str(pstKey);
  }
  if (NULL != puKeyLen)
  {
    *puKeyLen = yyjson_get_len(pstKey);
  }
  if (NULL != ppstVal)
  {
    *ppstVal = (const dm_json_val_t *)yyjson_obj_iter_get_val(pstKey);
  }
  return DM_TRUE;
}

size_t dm_json_arr_size(dm_in const dm_json_val_t *pstArr)
{
  if (NULL == pstArr)
  {
    return 0u;
  }
  return yyjson_arr_size((const yyjson_val *)pstArr);
}

const dm_json_val_t *dm_json_arr_get(dm_in const dm_json_val_t *pstArr, dm_in size_t uIdx)
{
  if (NULL == pstArr)
  {
    return NULL;
  }
  return (const dm_json_val_t *)yyjson_arr_get((const yyjson_val *)pstArr, uIdx);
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

dm_json_mut_val_t *dm_json_mut_null(dm_io dm_json_mut_doc_t *pstDoc)
{
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw))
  {
    return NULL;
  }
  return (dm_json_mut_val_t *)yyjson_mut_null(pstDoc->pstRaw);
}

dm_json_mut_val_t *dm_json_mut_bool(dm_io dm_json_mut_doc_t *pstDoc, dm_in bool_t bVal)
{
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw))
  {
    return NULL;
  }
  return (dm_json_mut_val_t *)yyjson_mut_bool(pstDoc->pstRaw, (DM_FALSE != bVal));
}

dm_json_mut_val_t *dm_json_mut_int(dm_io dm_json_mut_doc_t *pstDoc, dm_in int64 i64Val)
{
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw))
  {
    return NULL;
  }
  return (dm_json_mut_val_t *)yyjson_mut_sint(pstDoc->pstRaw, (int64_t)i64Val);
}

dm_json_mut_val_t *dm_json_mut_u64(dm_io dm_json_mut_doc_t *pstDoc, dm_in uint64 u64Val)
{
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw))
  {
    return NULL;
  }
  return (dm_json_mut_val_t *)yyjson_mut_uint(pstDoc->pstRaw, (uint64_t)u64Val);
}

dm_json_mut_val_t *dm_json_mut_double(dm_io dm_json_mut_doc_t *pstDoc, dm_in double dVal)
{
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw))
  {
    return NULL;
  }
  return (dm_json_mut_val_t *)yyjson_mut_real(pstDoc->pstRaw, dVal);
}

dm_json_mut_val_t *dm_json_mut_strn(dm_io dm_json_mut_doc_t *pstDoc, dm_in const char *pcVal,
                                    dm_in size_t uLen)
{
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw) || (NULL == pcVal))
  {
    return NULL;
  }
  return (dm_json_mut_val_t *)yyjson_mut_strncpy(pstDoc->pstRaw, pcVal, uLen);
}

dm_json_mut_val_t *dm_json_mut_copy(dm_io dm_json_mut_doc_t *pstDoc,
                                    dm_in const dm_json_val_t *pstSrc)
{
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw) || (NULL == pstSrc))
  {
    return NULL;
  }
  return (dm_json_mut_val_t *)yyjson_val_mut_copy(pstDoc->pstRaw, (const yyjson_val *)pstSrc);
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

bool_t dm_json_mut_obj_put(dm_io dm_json_mut_doc_t *pstDoc, dm_io dm_json_mut_val_t *pstObj,
                           dm_in const char *pcKey, dm_io dm_json_mut_val_t *pstVal)
{
  yyjson_mut_val *pstRawObj = (yyjson_mut_val *)pstObj;
  yyjson_mut_val *pstK = NULL;

  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw) || (NULL == pstRawObj) || (NULL == pcKey) ||
      (NULL == pstVal))
  {
    return DM_FALSE;
  }
  if (!yyjson_mut_is_obj(pstRawObj))
  {
    return DM_FALSE;
  }
  pstK = yyjson_mut_strcpy(pstDoc->pstRaw, pcKey);
  if (NULL == pstK)
  {
    return DM_FALSE;
  }
  return yyjson_mut_obj_put(pstRawObj, pstK, (yyjson_mut_val *)pstVal) ? DM_TRUE : DM_FALSE;
}

bool_t dm_json_mut_obj_del(dm_io dm_json_mut_val_t *pstObj, dm_in const char *pcKey)
{
  if ((NULL == pstObj) || (NULL == pcKey))
  {
    return DM_FALSE;
  }
  return (NULL != yyjson_mut_obj_remove_key((yyjson_mut_val *)pstObj, pcKey)) ? DM_TRUE : DM_FALSE;
}

bool_t dm_json_mut_arr_add(dm_io dm_json_mut_val_t *pstArr, dm_io dm_json_mut_val_t *pstVal)
{
  if ((NULL == pstArr) || (NULL == pstVal))
  {
    return DM_FALSE;
  }
  return yyjson_mut_arr_append((yyjson_mut_val *)pstArr, (yyjson_mut_val *)pstVal) ? DM_TRUE
                                                                                   : DM_FALSE;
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

char *dm_json_write_opts(dm_in const dm_json_mut_doc_t *pstDoc, dm_in uint32 u32Flags,
                         dm_out size_t *puLen)
{
  yyjson_alc stAlc = dm__json_get_alc(DM_FALSE);
  yyjson_write_flag uRawFlags = YYJSON_WRITE_NOFLAG;

  if (NULL != puLen)
  {
    *puLen = 0u;
  }
  if ((NULL == pstDoc) || (NULL == pstDoc->pstRaw))
  {
    return NULL;
  }
  if (0u != (u32Flags & DM_JSON_WRITE_PRETTY_2SP))
  {
    uRawFlags |= YYJSON_WRITE_PRETTY_TWO_SPACES;
  }
  return yyjson_mut_write_opts(pstDoc->pstRaw, uRawFlags, &stAlc, puLen, NULL);
}

char *dm_json_write(dm_in const dm_json_mut_doc_t *pstDoc, dm_out size_t *puLen)
{
  return dm_json_write_opts(pstDoc, DM_JSON_WRITE_COMPACT, puLen);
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
