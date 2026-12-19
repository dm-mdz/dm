/**
 ******************************************************************************
 * @file    test_ext_json.c
 * @brief   DM 可选扩展 dm_ext_json（DM_EXT_JSON=ON）全量单元测试。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define TEST_HAS_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#ifndef TEST_HAS_ASAN
#define TEST_HAS_ASAN 1
#endif
#endif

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

static void test_tc_dm_020_json_limits_strict_int64(void)
{
  static const char s_acPayload[] =
      "{\"id\":9007199254740993,\"neg\":-9007199254740993,"
      "\"ts\":1764820800123,\"ok\":true,\"pi\":3.5,\"nested\":{\"k\":\"v\"}}";
  static const char s_acBadUtf8[] = {'{', '"', 'a', '"', ':', '"', '\xFF', '"', '}', '\0'};
  size_t uBigLen = DM_JSON_DEFAULT_MAX_BYTES + 1u;
  char *pcBig = NULL;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;

  /* 1) 1MB + 1B 上限拦截 */
  pcBig = (char *)dm_malloc_tag(uBigLen, DM_MEM_TAG_EXT_6);
  TEST_CHECK(NULL != pcBig, "TC-DM-020: alloc 1MB+1B buffer");
  memset(pcBig, ' ', uBigLen);
  pcBig[0] = '{';
  pcBig[uBigLen - 1u] = '}';
  pstDoc = dm_json_read(pcBig, uBigLen, 0u, &iErr);
  TEST_CHECK(NULL == pstDoc, "TC-DM-020: 1MB+1B must return NULL");
  TEST_CHECK_INT(iErr, DM_OVERFLOW, "TC-DM-020: 1MB+1B must set DM_OVERFLOW");
  dm_free_tag(pcBig);

  /* 2) 严格 RFC 8259：注释 / 尾逗号 / NaN / 非法 UTF-8 全拦截 */
  pstDoc = dm_json_read("/* comment */ {\"a\":1}", 21u, 0u, &iErr);
  TEST_CHECK(NULL == pstDoc, "TC-DM-020: comment rejected");
  TEST_CHECK_INT(iErr, DM_JSON_SYNTAX, "TC-DM-020: comment -> DM_JSON_SYNTAX");

  pstDoc = dm_json_read("{\"a\":1,}", 8u, 0u, &iErr);
  TEST_CHECK(NULL == pstDoc, "TC-DM-020: trailing comma rejected");
  TEST_CHECK_INT(iErr, DM_JSON_SYNTAX, "TC-DM-020: trailing comma -> DM_JSON_SYNTAX");

  pstDoc = dm_json_read("{\"a\":NaN}", 9u, 0u, &iErr);
  TEST_CHECK(NULL == pstDoc, "TC-DM-020: NaN rejected");
  TEST_CHECK_INT(iErr, DM_JSON_SYNTAX, "TC-DM-020: NaN -> DM_JSON_SYNTAX");

  pstDoc = dm_json_read(s_acBadUtf8, sizeof(s_acBadUtf8) - 1u, 0u, &iErr);
  TEST_CHECK(NULL == pstDoc, "TC-DM-020: invalid UTF-8 rejected");
  TEST_CHECK_INT(iErr, DM_JSON_SYNTAX, "TC-DM-020: invalid UTF-8 -> DM_JSON_SYNTAX");

  /* 3) 64 位整数精确无损 + JSON Pointer */
  pstDoc = dm_json_read(s_acPayload, sizeof(s_acPayload) - 1u, 0u, &iErr);
  TEST_CHECK(NULL != pstDoc, "TC-DM-020: valid JSON read");
  TEST_CHECK_INT(iErr, DM_OK, "TC-DM-020: valid JSON err == DM_OK");
  pstRoot = dm_json_doc_root(pstDoc);
  TEST_CHECK(NULL != pstRoot, "TC-DM-020: doc root");
  TEST_CHECK(9007199254740993ULL == dm_json_u64(pstRoot, "/id", 0u), "TC-DM-020: u64 exact 2^53+1");
  TEST_CHECK(-9007199254740993LL == dm_json_int(pstRoot, "/neg", 0),
             "TC-DM-020: int64 exact -(2^53+1)");
  TEST_CHECK(1764820800123LL == dm_json_int(pstRoot, "/ts", 0), "TC-DM-020: ts int64");
  TEST_CHECK(DM_TRUE == dm_json_bool(pstRoot, "/ok", DM_FALSE), "TC-DM-020: bool true");
  TEST_CHECK(fabs(dm_json_double(pstRoot, "/pi", 0.0) - 3.5) < 1e-9, "TC-DM-020: double 3.5");
  TEST_CHECK(0 == strcmp(dm_json_str(pstRoot, "/nested/k", ""), "v"), "TC-DM-020: nested str");
  TEST_CHECK(0 == strcmp(dm_json_str(pstRoot, "/missing", "def"), "def"),
             "TC-DM-020: missing default");

  dm_json_doc_free(pstDoc);
  return;
}

static void test_tc_dm_021_json_sensitive_zeroize(void)
{
  static const char s_acSecretJson[] =
      "{\"api_key\":\"sk-ant-secret-998877665544332211\",\"pin\":9876543210123}";
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  dm_json_mut_doc_t *pstMut = NULL;
  dm_json_mut_val_t *pstObj = NULL;
  dm_mem_tag_stat_st stStat;
  char *pcNorm = NULL;
  char *pcSens = NULL;
  size_t uLen = 0u;
  int iErr = DM_OK;
  uint32 u32I = 0u;
  char acKey[32];
  char acVal[64];

  /* 1) 敏感解析 + DM_MEM_TAG_EXT_7 记账 */
  pstDoc = dm_json_read_sensitive(s_acSecretJson, sizeof(s_acSecretJson) - 1u, 0u, &iErr);
  TEST_CHECK(NULL != pstDoc, "TC-DM-021: read_sensitive");
  TEST_CHECK_INT(iErr, DM_OK, "TC-DM-021: read_sensitive err");
  pstRoot = dm_json_doc_root(pstDoc);
  TEST_CHECK(0 == strcmp(dm_json_str(pstRoot, "/api_key", ""), "sk-ant-secret-998877665544332211"),
             "TC-DM-021: read_sensitive value");

  dm_mem_tag_stat(DM_MEM_TAG_EXT_7, &stStat);
  TEST_CHECK(stStat.u64LiveBytes > 0u, "TC-DM-021: DM_MEM_TAG_EXT_7 must be > 0");

  /* 2) 敏感可变文档持续写入 128 键迫使 sens_realloc 扩容搬迁 */
  pstMut = dm_json_mut_new(DM_TRUE);
  TEST_CHECK(NULL != pstMut, "TC-DM-021: mut_new(DM_TRUE)");
  pstObj = dm_json_mut_obj(pstMut);
  TEST_CHECK(NULL != pstObj, "TC-DM-021: mut_obj");
  dm_json_mut_set_root(pstMut, pstObj);
  TEST_CHECK(DM_TRUE == dm_json_mut_obj_add_int(pstMut, pstObj, "ver", -42), "TC-DM-021: add_int");
  TEST_CHECK(DM_TRUE == dm_json_mut_obj_add_u64(pstMut, pstObj, "id", 9007199254740993ULL),
             "TC-DM-021: add_u64");
  TEST_CHECK(DM_TRUE == dm_json_mut_obj_add_bool(pstMut, pstObj, "sec", DM_TRUE),
             "TC-DM-021: add_bool");

  for (u32I = 0u; u32I < 128u; u32I++)
  {
    (void)snprintf(acKey, sizeof(acKey), "secret_field_%03u", u32I);
    (void)snprintf(acVal, sizeof(acVal), "TOKEN_PLAIN_SECRET_PAYLOAD_%03u_XYZ", u32I);
    TEST_CHECK(DM_TRUE == dm_json_mut_obj_add_str(pstMut, pstObj, acKey, acVal),
               "TC-DM-021: mut_obj_add_str grow");
  }

  /* 3) 普通序列化 & 释放 */
  pcNorm = dm_json_write(pstMut, &uLen);
  TEST_CHECK((NULL != pcNorm) && (uLen > 1000u), "TC-DM-021: dm_json_write");
  dm_json_free(pcNorm);

  /* 4) 敏感序列化（大文档走 sens_realloc）：验证 16B SENSJSON 头 */
  pcSens = dm_json_write_sensitive(pstMut, &uLen);
  TEST_CHECK((NULL != pcSens) && (uLen > 1000u), "TC-DM-021: dm_json_write_sensitive");
  TEST_CHECK(NULL != strstr(pcSens, "TOKEN_PLAIN_SECRET_PAYLOAD_127_XYZ"),
             "TC-DM-021: sensitive payload present before free");

  {
    const uint64 *pu64Hdr = (const uint64 *)(const void *)(pcSens - 16);
    const uint64 *pu64Size = (const uint64 *)(const void *)(pcSens - 8);

    TEST_CHECK(0x53454E534A534F4EULL == *pu64Hdr, "TC-DM-021: SENSJSON magic header");
    TEST_CHECK(*pu64Size >= (uint64)(uLen + 1u), "TC-DM-021: SENSJSON size header >= len+1");
  }

  dm_json_free_sensitive(pcSens);
  dm_json_mut_free(pstMut);
  pstMut = NULL;

  /* 5) 小敏感文档（落 DM SLUB 档位）：释放后逐字节验证载荷全 0x00 无明文残留 */
  pstMut = dm_json_mut_new(DM_TRUE);
  TEST_CHECK(NULL != pstMut, "TC-DM-021: small mut_new(DM_TRUE)");
  pstObj = dm_json_mut_obj(pstMut);
  TEST_CHECK(NULL != pstObj, "TC-DM-021: small mut_obj");
  dm_json_mut_set_root(pstMut, pstObj);
  TEST_CHECK(DM_TRUE == dm_json_mut_obj_add_str(pstMut, pstObj, "secret",
                                                "SENSITIVE_TOKEN_AABBCCDDEEFF001122334455"),
             "TC-DM-021: small add_str");
  pcSens = dm_json_write_sensitive(pstMut, &uLen);
  TEST_CHECK((NULL != pcSens) && (uLen > 32u) && (uLen < 512u),
             "TC-DM-021: small dm_json_write_sensitive");
  {
    const uint64 *pu64Hdr = (const uint64 *)(const void *)(pcSens - 16);
    const uint64 *pu64Size = (const uint64 *)(const void *)(pcSens - 8);

    TEST_CHECK(0x53454E534A534F4EULL == *pu64Hdr, "TC-DM-021: small SENSJSON magic");
    TEST_CHECK(*pu64Size >= (uint64)(uLen + 1u), "TC-DM-021: small SENSJSON size");
  }
  dm_json_free_sensitive(pcSens);

#ifndef TEST_HAS_ASAN
  /* DM SLUB 释放后仅用块头前 8B 存空闲链表指针，偏移 +16 起载荷必全为 0x00 */
  {
    const volatile uint8 *pu8Payload = (const volatile uint8 *)pcSens;
    size_t uIdx = 0u;
    size_t uNonZero = 0u;

    for (uIdx = 0u; uIdx < uLen; uIdx++)
    {
      if (0u != pu8Payload[uIdx])
      {
        uNonZero++;
      }
    }
    TEST_CHECK(0u == uNonZero, "TC-DM-021: sensitive payload must be 100% zeroed after free");
  }
#endif

  dm_json_mut_free(pstMut);
  dm_json_doc_free(pstDoc);

  dm_mem_tag_stat(DM_MEM_TAG_EXT_6, &stStat);
  TEST_CHECK(0u == stStat.u64LiveBytes, "TC-DM-021: DM_MEM_TAG_EXT_6 live bytes == 0");
  dm_mem_tag_stat(DM_MEM_TAG_EXT_7, &stStat);
  TEST_CHECK(0u == stStat.u64LiveBytes, "TC-DM-021: DM_MEM_TAG_EXT_7 live bytes == 0");
  return;
}

static void test_tc_dm_022_json_dom_readonly(void)
{
  static const char s_acDom[] = "{\"n\":null,\"bt\":true,\"bf\":false,\"neg\":-9007199254740993,"
                                "\"pos\":42,\"big\":18446744073709551615,\"dbl\":3.25,"
                                "\"str\":\"hello\",\"nul\":\"a\\u0000b\",\"empty_s\":\"\","
                                "\"arr\":[10,\"two\",true,null],\"empty_a\":[],"
                                "\"obj\":{\"k1\":1,\"k2\":\"v2\"},\"empty_o\":{}}";
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const dm_json_val_t *pstVal = NULL;
  const dm_json_val_t *pstArr = NULL;
  const dm_json_val_t *pstObj = NULL;
  const char *pcStr = NULL;
  const char *pcKey = NULL;
  size_t uLen = 0u;
  size_t uKeyLen = 0u;
  int64 i64Val = 0;
  uint64 u64Val = 0u;
  double dVal = 0.0;
  bool_t bVal = DM_FALSE;
  int iErr = DM_OK;
  dm_json_obj_iter_st stIt;
  size_t uCount = 0u;

  pstDoc = dm_json_read(s_acDom, sizeof(s_acDom) - 1u, 0u, &iErr);
  TEST_CHECK((NULL != pstDoc) && (DM_OK == iErr), "TC-DM-022: read DOM json");
  pstRoot = dm_json_doc_root(pstDoc);
  TEST_CHECK(DM_JSON_OBJ == dm_json_val_type(pstRoot), "TC-DM-022: root type OBJ");
  TEST_CHECK(14u == dm_json_obj_size(pstRoot), "TC-DM-022: root obj size 14");

  /* 1) 全类型判定与标量取值 */
  TEST_CHECK(DM_JSON_NULL == dm_json_val_type(dm_json_obj_get(pstRoot, "n")),
             "TC-DM-022: type NULL");
  pstVal = dm_json_obj_get(pstRoot, "bt");
  TEST_CHECK(DM_JSON_BOOL == dm_json_val_type(pstVal), "TC-DM-022: type BOOL true");
  TEST_CHECK((DM_TRUE == dm_json_val_bool(pstVal, &bVal)) && (DM_TRUE == bVal),
             "TC-DM-022: val_bool true");
  pstVal = dm_json_obj_get(pstRoot, "bf");
  TEST_CHECK((DM_TRUE == dm_json_val_bool(pstVal, &bVal)) && (DM_FALSE == bVal),
             "TC-DM-022: val_bool false");

  pstVal = dm_json_obj_get(pstRoot, "neg");
  TEST_CHECK(DM_JSON_INT == dm_json_val_type(pstVal), "TC-DM-022: type INT");
  TEST_CHECK((DM_TRUE == dm_json_val_int(pstVal, &i64Val)) && (-9007199254740993LL == i64Val),
             "TC-DM-022: val_int negative");
  TEST_CHECK(DM_FALSE == dm_json_val_u64(pstVal, &u64Val), "TC-DM-022: negative rejects u64");

  pstVal = dm_json_obj_get(pstRoot, "pos");
  TEST_CHECK(DM_JSON_UINT == dm_json_val_type(pstVal), "TC-DM-022: type UINT");
  TEST_CHECK((DM_TRUE == dm_json_val_int(pstVal, &i64Val)) && (42LL == i64Val),
             "TC-DM-022: pos as int64");
  TEST_CHECK((DM_TRUE == dm_json_val_u64(pstVal, &u64Val)) && (42ULL == u64Val),
             "TC-DM-022: pos as u64");

  pstVal = dm_json_obj_get(pstRoot, "big");
  TEST_CHECK(DM_JSON_UINT == dm_json_val_type(pstVal), "TC-DM-022: type UINT64_MAX");
  TEST_CHECK((DM_TRUE == dm_json_val_u64(pstVal, &u64Val)) && (18446744073709551615ULL == u64Val),
             "TC-DM-022: val_u64 UINT64_MAX");
  TEST_CHECK(DM_FALSE == dm_json_val_int(pstVal, &i64Val), "TC-DM-022: UINT64_MAX rejects int64");

  pstVal = dm_json_obj_get(pstRoot, "dbl");
  TEST_CHECK(DM_JSON_REAL == dm_json_val_type(pstVal), "TC-DM-022: type REAL");
  TEST_CHECK((DM_TRUE == dm_json_val_double(pstVal, &dVal)) && (fabs(dVal - 3.25) < 1e-9),
             "TC-DM-022: val_double 3.25");
  TEST_CHECK(DM_FALSE == dm_json_val_int(pstVal, &i64Val), "TC-DM-022: real rejects int");
  TEST_CHECK((DM_TRUE == dm_json_val_double(dm_json_obj_get(pstRoot, "pos"), &dVal)) &&
                 (fabs(dVal - 42.0) < 1e-9),
             "TC-DM-022: int as double");

  /* 2) 字符串含嵌入式 \u0000 精确串长与 puLen==NULL */
  pstVal = dm_json_obj_get(pstRoot, "str");
  TEST_CHECK(DM_JSON_STR == dm_json_val_type(pstVal), "TC-DM-022: type STR");
  pcStr = dm_json_val_str(pstVal, NULL);
  TEST_CHECK((NULL != pcStr) && (0 == strcmp(pcStr, "hello")), "TC-DM-022: val_str puLen=NULL");

  pstVal = dm_json_obj_get(pstRoot, "nul");
  pcStr = dm_json_val_str(pstVal, &uLen);
  TEST_CHECK((NULL != pcStr) && (3u == uLen) && (0 == memcmp(pcStr, "a\0b", 3u)),
             "TC-DM-022: embedded NUL string length == 3");

  pstVal = dm_json_obj_get(pstRoot, "empty_s");
  uLen = 99u;
  pcStr = dm_json_val_str(pstVal, &uLen);
  TEST_CHECK((NULL != pcStr) && (0u == uLen) && ('\0' == pcStr[0]), "TC-DM-022: empty str len 0");

  uLen = 77u;
  TEST_CHECK((NULL == dm_json_val_str(dm_json_obj_get(pstRoot, "pos"), &uLen)) && (0u == uLen),
             "TC-DM-022: non-str returns NULL and zeroes len");
  TEST_CHECK(NULL == dm_json_obj_get(pstRoot, "missing_key"), "TC-DM-022: missing key NULL");

  /* 3) 数组大小、下标访问、空数组与越界 */
  pstArr = dm_json_obj_get(pstRoot, "arr");
  TEST_CHECK(DM_JSON_ARR == dm_json_val_type(pstArr), "TC-DM-022: type ARR");
  TEST_CHECK(4u == dm_json_arr_size(pstArr), "TC-DM-022: arr size 4");
  TEST_CHECK((DM_TRUE == dm_json_val_int(dm_json_arr_get(pstArr, 0u), &i64Val)) && (10LL == i64Val),
             "TC-DM-022: arr[0] == 10");
  TEST_CHECK(0 == strcmp(dm_json_val_str(dm_json_arr_get(pstArr, 1u), NULL), "two"),
             "TC-DM-022: arr[1] == two");
  TEST_CHECK(DM_JSON_NULL == dm_json_val_type(dm_json_arr_get(pstArr, 3u)),
             "TC-DM-022: arr[3] == null");
  TEST_CHECK(NULL == dm_json_arr_get(pstArr, 4u), "TC-DM-022: arr out-of-bounds NULL");
  TEST_CHECK(NULL == dm_json_arr_get(pstArr, SIZE_MAX), "TC-DM-022: arr SIZE_MAX NULL");
  TEST_CHECK(0u == dm_json_arr_size(dm_json_obj_get(pstRoot, "empty_a")),
             "TC-DM-022: empty arr size 0");
  TEST_CHECK(NULL == dm_json_arr_get(dm_json_obj_get(pstRoot, "empty_a"), 0u),
             "TC-DM-022: empty arr get(0) NULL");
  TEST_CHECK(0u == dm_json_arr_size(pstRoot), "TC-DM-022: obj passed to arr_size -> 0");
  TEST_CHECK(NULL == dm_json_arr_get(pstRoot, 0u), "TC-DM-022: obj passed to arr_get -> NULL");

  /* 4) 对象遍历（正常、空对象、非对象、可选输出参数 NULL） */
  pstObj = dm_json_obj_get(pstRoot, "obj");
  TEST_CHECK(2u == dm_json_obj_size(pstObj), "TC-DM-022: nested obj size 2");
  dm_json_obj_iter_init(pstObj, &stIt);
  TEST_CHECK(DM_TRUE == dm_json_obj_iter_next(&stIt, &pcKey, &uKeyLen, &pstVal),
             "TC-DM-022: iter 1st");
  TEST_CHECK((2u == uKeyLen) && (0 == strcmp(pcKey, "k1")) &&
                 (DM_TRUE == dm_json_val_int(pstVal, &i64Val)) && (1LL == i64Val),
             "TC-DM-022: iter k1=1");
  TEST_CHECK(DM_TRUE == dm_json_obj_iter_next(&stIt, &pcKey, &uKeyLen, &pstVal),
             "TC-DM-022: iter 2nd");
  TEST_CHECK((2u == uKeyLen) && (0 == strcmp(pcKey, "k2")) &&
                 (0 == strcmp(dm_json_val_str(pstVal, NULL), "v2")),
             "TC-DM-022: iter k2=v2");
  TEST_CHECK(DM_FALSE == dm_json_obj_iter_next(&stIt, &pcKey, &uKeyLen, &pstVal),
             "TC-DM-022: iter exhausted");
  TEST_CHECK((NULL == pcKey) && (0u == uKeyLen) && (NULL == pstVal),
             "TC-DM-022: iter exhausted clears outputs");

  dm_json_obj_iter_init(pstObj, &stIt);
  uCount = 0u;
  while (DM_TRUE == dm_json_obj_iter_next(&stIt, NULL, NULL, NULL))
  {
    uCount++;
  }
  TEST_CHECK(2u == uCount, "TC-DM-022: iter with NULL out params");

  dm_json_obj_iter_init(dm_json_obj_get(pstRoot, "empty_o"), &stIt);
  TEST_CHECK(DM_FALSE == dm_json_obj_iter_next(&stIt, &pcKey, &uKeyLen, &pstVal),
             "TC-DM-022: empty obj iter immediate false");
  dm_json_obj_iter_init(pstArr, &stIt);
  TEST_CHECK(DM_FALSE == dm_json_obj_iter_next(&stIt, &pcKey, &uKeyLen, &pstVal),
             "TC-DM-022: non-obj iter immediate false");
  TEST_CHECK(0u == dm_json_obj_size(pstArr), "TC-DM-022: arr passed to obj_size -> 0");

  dm_json_doc_free(pstDoc);
  return;
}

static void test_tc_dm_023_json_mut_construct_and_write_opts(void)
{
  static const char s_acSrc[] = "{\"nested\":{\"tag\":\"orig\",\"nums\":[7,8]}}";
  dm_json_doc_t *pstSrcDoc = NULL;
  const dm_json_val_t *pstSrcNested = NULL;
  dm_json_mut_doc_t *pstMut = NULL;
  dm_json_mut_val_t *pstRoot = NULL;
  dm_json_mut_val_t *pstArr = NULL;
  dm_json_mut_val_t *pstCopy = NULL;
  dm_json_mut_val_t *pstStr = NULL;
  char acDynKey[16];
  char acDynStr[8];
  char *pcCompact = NULL;
  char *pcPretty = NULL;
  char *pcUnknownFlag = NULL;
  size_t uCompactLen = 0u;
  size_t uPrettyLen = 0u;
  dm_json_doc_t *pstVerify = NULL;
  const dm_json_val_t *pstVRoot = NULL;
  const dm_json_val_t *pstVArr = NULL;
  const char *pcBin = NULL;
  size_t uBinLen = 0u;
  int64 i64Val = 0;
  uint64 u64Val = 0u;
  double dVal = 0.0;
  bool_t bVal = DM_FALSE;
  int iErr = DM_OK;

  pstSrcDoc = dm_json_read(s_acSrc, sizeof(s_acSrc) - 1u, 0u, &iErr);
  TEST_CHECK((NULL != pstSrcDoc) && (DM_OK == iErr), "TC-DM-023: read src doc");
  pstSrcNested = dm_json_obj_get(dm_json_doc_root(pstSrcDoc), "nested");
  TEST_CHECK(NULL != pstSrcNested, "TC-DM-023: src nested");

  pstMut = dm_json_mut_new(DM_FALSE);
  TEST_CHECK(NULL != pstMut, "TC-DM-023: mut_new");
  pstRoot = dm_json_mut_obj(pstMut);
  TEST_CHECK(NULL != pstRoot, "TC-DM-023: mut_obj");
  dm_json_mut_set_root(pstMut, pstRoot);

  /* 深拷贝后立即释放源文档，验证无悬空指针 */
  pstCopy = dm_json_mut_copy(pstMut, pstSrcNested);
  TEST_CHECK(NULL != pstCopy, "TC-DM-023: mut_copy");
  dm_json_doc_free(pstSrcDoc);
  pstSrcDoc = NULL;

  /* 构造数组含全部标量类型 + strn 拷贝防悬空 + 嵌入式 \0 */
  pstArr = dm_json_mut_arr(pstMut);
  TEST_CHECK(NULL != pstArr, "TC-DM-023: mut_arr");
  TEST_CHECK(DM_TRUE == dm_json_mut_arr_add(pstArr, dm_json_mut_null(pstMut)),
             "TC-DM-023: arr_add null");
  TEST_CHECK(DM_TRUE == dm_json_mut_arr_add(pstArr, dm_json_mut_bool(pstMut, DM_TRUE)),
             "TC-DM-023: arr_add bool true");
  TEST_CHECK(DM_TRUE == dm_json_mut_arr_add(pstArr, dm_json_mut_bool(pstMut, DM_FALSE)),
             "TC-DM-023: arr_add bool false");
  TEST_CHECK(DM_TRUE == dm_json_mut_arr_add(pstArr, dm_json_mut_int(pstMut, -1234567890123LL)),
             "TC-DM-023: arr_add int");
  TEST_CHECK(DM_TRUE ==
                 dm_json_mut_arr_add(pstArr, dm_json_mut_u64(pstMut, 18446744073709551615ULL)),
             "TC-DM-023: arr_add u64");
  TEST_CHECK(DM_TRUE == dm_json_mut_arr_add(pstArr, dm_json_mut_double(pstMut, 2.5)),
             "TC-DM-023: arr_add double");

  acDynStr[0] = 'x';
  acDynStr[1] = '\0';
  acDynStr[2] = 'y';
  pstStr = dm_json_mut_strn(pstMut, acDynStr, 3u);
  memset(acDynStr, 'Z', sizeof(acDynStr));
  TEST_CHECK((NULL != pstStr) && (DM_TRUE == dm_json_mut_arr_add(pstArr, pstStr)),
             "TC-DM-023: arr_add strn with NUL");
  TEST_CHECK(DM_TRUE == dm_json_mut_arr_add(pstArr, dm_json_mut_strn(pstMut, "", 0u)),
             "TC-DM-023: arr_add empty strn");

  /* obj_put 拷贝键名 + 同键覆盖 + obj_del 删除 */
  memcpy(acDynKey, "dyn_key", 8u);
  TEST_CHECK(DM_TRUE == dm_json_mut_obj_put(pstMut, pstRoot, acDynKey, dm_json_mut_int(pstMut, 1)),
             "TC-DM-023: obj_put initial");
  memset(acDynKey, 'X', sizeof(acDynKey));
  TEST_CHECK(DM_TRUE == dm_json_mut_obj_put(pstMut, pstRoot, "dyn_key",
                                            dm_json_mut_strn(pstMut, "updated", 7u)),
             "TC-DM-023: obj_put override");
  TEST_CHECK(DM_TRUE == dm_json_mut_obj_put(pstMut, pstRoot, "to_del", dm_json_mut_int(pstMut, 9)),
             "TC-DM-023: obj_put to_del");
  TEST_CHECK(DM_TRUE == dm_json_mut_obj_del(pstRoot, "to_del"), "TC-DM-023: obj_del existing");
  TEST_CHECK(DM_FALSE == dm_json_mut_obj_del(pstRoot, "to_del"), "TC-DM-023: obj_del twice false");
  TEST_CHECK(DM_FALSE == dm_json_mut_obj_del(pstRoot, "no_such"), "TC-DM-023: obj_del missing");

  TEST_CHECK(DM_TRUE == dm_json_mut_obj_put(pstMut, pstRoot, "items", pstArr),
             "TC-DM-023: obj_put items");
  TEST_CHECK(DM_TRUE == dm_json_mut_obj_put(pstMut, pstRoot, "copied", pstCopy),
             "TC-DM-023: obj_put copied");

  /* 序列化：紧凑 vs 两空格缩进 vs 未知 flag 忽略 */
  pcCompact = dm_json_write_opts(pstMut, DM_JSON_WRITE_COMPACT, &uCompactLen);
  TEST_CHECK((NULL != pcCompact) && (uCompactLen > 0u) && (NULL == strchr(pcCompact, '\n')),
             "TC-DM-023: write_opts compact single-line");

  pcUnknownFlag = dm_json_write_opts(pstMut, (1u << 15), NULL);
  TEST_CHECK((NULL != pcUnknownFlag) && (0 == strcmp(pcCompact, pcUnknownFlag)),
             "TC-DM-023: unknown flag ignored");
  dm_json_free(pcUnknownFlag);

  pcPretty = dm_json_write_opts(pstMut, DM_JSON_WRITE_PRETTY_2SP, &uPrettyLen);
  TEST_CHECK((NULL != pcPretty) && (uPrettyLen > uCompactLen), "TC-DM-023: write_opts pretty 2sp");
  TEST_CHECK(NULL != strstr(pcPretty, "\n  \"dyn_key\": \"updated\""),
             "TC-DM-023: pretty 2-space indent verified");
  TEST_CHECK(NULL != strstr(pcPretty, "\n    \"tag\": \"orig\""),
             "TC-DM-023: pretty nested 4-space indent verified");

  /* 回环解析验证全部写入内容 */
  pstVerify = dm_json_read(pcPretty, uPrettyLen, 0u, &iErr);
  TEST_CHECK((NULL != pstVerify) && (DM_OK == iErr), "TC-DM-023: re-parse pretty output");
  pstVRoot = dm_json_doc_root(pstVerify);
  TEST_CHECK(3u == dm_json_obj_size(pstVRoot), "TC-DM-023: root has 3 keys after override+del");
  TEST_CHECK(NULL == dm_json_obj_get(pstVRoot, "to_del"), "TC-DM-023: deleted key absent");
  TEST_CHECK(0 == strcmp(dm_json_val_str(dm_json_obj_get(pstVRoot, "dyn_key"), NULL), "updated"),
             "TC-DM-023: overridden key updated");
  TEST_CHECK(0 == strcmp(dm_json_str(pstVRoot, "/copied/tag", ""), "orig"),
             "TC-DM-023: deep copy tag intact");
  TEST_CHECK(8LL == dm_json_int(pstVRoot, "/copied/nums/1", 0),
             "TC-DM-023: deep copy nested array intact");

  pstVArr = dm_json_obj_get(pstVRoot, "items");
  TEST_CHECK(8u == dm_json_arr_size(pstVArr), "TC-DM-023: items arr size 8");
  TEST_CHECK(DM_JSON_NULL == dm_json_val_type(dm_json_arr_get(pstVArr, 0u)),
             "TC-DM-023: items[0] null");
  TEST_CHECK((DM_TRUE == dm_json_val_bool(dm_json_arr_get(pstVArr, 1u), &bVal)) &&
                 (DM_TRUE == bVal),
             "TC-DM-023: items[1] true");
  TEST_CHECK((DM_TRUE == dm_json_val_bool(dm_json_arr_get(pstVArr, 2u), &bVal)) &&
                 (DM_FALSE == bVal),
             "TC-DM-023: items[2] false");
  TEST_CHECK((DM_TRUE == dm_json_val_int(dm_json_arr_get(pstVArr, 3u), &i64Val)) &&
                 (-1234567890123LL == i64Val),
             "TC-DM-023: items[3] int64");
  TEST_CHECK((DM_TRUE == dm_json_val_u64(dm_json_arr_get(pstVArr, 4u), &u64Val)) &&
                 (18446744073709551615ULL == u64Val),
             "TC-DM-023: items[4] uint64");
  TEST_CHECK((DM_TRUE == dm_json_val_double(dm_json_arr_get(pstVArr, 5u), &dVal)) &&
                 (fabs(dVal - 2.5) < 1e-9),
             "TC-DM-023: items[5] double");
  pcBin = dm_json_val_str(dm_json_arr_get(pstVArr, 6u), &uBinLen);
  TEST_CHECK((NULL != pcBin) && (3u == uBinLen) && (0 == memcmp(pcBin, "x\0y", 3u)),
             "TC-DM-023: items[6] embedded NUL round-trip");
  pcBin = dm_json_val_str(dm_json_arr_get(pstVArr, 7u), &uBinLen);
  TEST_CHECK((NULL != pcBin) && (0u == uBinLen), "TC-DM-023: items[7] empty str round-trip");

  dm_json_doc_free(pstVerify);
  dm_json_free(pcCompact);
  dm_json_free(pcPretty);
  dm_json_mut_free(pstMut);
  return;
}

static void test_tc_dm_024_json_null_robustness(void)
{
  dm_json_obj_iter_st stIt;
  dm_json_mut_doc_t *pstMut = NULL;
  dm_json_mut_val_t *pstObj = NULL;
  dm_json_mut_val_t *pstArr = NULL;
  dm_json_mut_val_t *pstInt = NULL;
  const char *pcKey = "sentinel";
  size_t uLen = 123u;
  const dm_json_val_t *pstVal = NULL;
  int64 i64Val = 0;
  uint64 u64Val = 0u;
  double dVal = 0.0;
  bool_t bVal = DM_FALSE;

  TEST_CHECK(DM_JSON_NONE == dm_json_val_type(NULL), "TC-DM-024: val_type(NULL)");
  TEST_CHECK((NULL == dm_json_val_str(NULL, &uLen)) && (0u == uLen), "TC-DM-024: val_str(NULL)");
  uLen = 123u;
  TEST_CHECK((NULL == dm_json_val_raw(NULL, &uLen)) && (0u == uLen), "TC-DM-024: val_raw(NULL)");
  TEST_CHECK(NULL == dm_json_val_raw(NULL, NULL), "TC-DM-024: val_raw(NULL, NULL)");
  TEST_CHECK(DM_FALSE == dm_json_val_int(NULL, &i64Val), "TC-DM-024: val_int(NULL)");
  TEST_CHECK(DM_FALSE == dm_json_val_u64(NULL, &u64Val), "TC-DM-024: val_u64(NULL)");
  TEST_CHECK(DM_FALSE == dm_json_val_double(NULL, &dVal), "TC-DM-024: val_double(NULL)");
  TEST_CHECK(DM_FALSE == dm_json_val_bool(NULL, &bVal), "TC-DM-024: val_bool(NULL)");
  TEST_CHECK(NULL == dm_json_obj_get(NULL, "k"), "TC-DM-024: obj_get(NULL, k)");
  TEST_CHECK(0u == dm_json_obj_size(NULL), "TC-DM-024: obj_size(NULL)");
  dm_json_obj_iter_init(NULL, NULL);
  dm_json_obj_iter_init(NULL, &stIt);
  uLen = 45u;
  TEST_CHECK(DM_FALSE == dm_json_obj_iter_next(&stIt, &pcKey, &uLen, &pstVal),
             "TC-DM-024: obj_iter_next empty");
  TEST_CHECK((NULL == pcKey) && (0u == uLen) && (NULL == pstVal),
             "TC-DM-024: obj_iter_next clears out");
  TEST_CHECK(DM_FALSE == dm_json_obj_iter_next(NULL, NULL, NULL, NULL),
             "TC-DM-024: obj_iter_next(NULL)");
  TEST_CHECK(0u == dm_json_arr_size(NULL), "TC-DM-024: arr_size(NULL)");
  TEST_CHECK(NULL == dm_json_arr_get(NULL, 0u), "TC-DM-024: arr_get(NULL)");

  TEST_CHECK(NULL == dm_json_mut_null(NULL), "TC-DM-024: mut_null(NULL)");
  TEST_CHECK(NULL == dm_json_mut_bool(NULL, DM_TRUE), "TC-DM-024: mut_bool(NULL)");
  TEST_CHECK(NULL == dm_json_mut_int(NULL, 1), "TC-DM-024: mut_int(NULL)");
  TEST_CHECK(NULL == dm_json_mut_u64(NULL, 1u), "TC-DM-024: mut_u64(NULL)");
  TEST_CHECK(NULL == dm_json_mut_double(NULL, 1.0), "TC-DM-024: mut_double(NULL)");
  TEST_CHECK(NULL == dm_json_mut_strn(NULL, "a", 1u), "TC-DM-024: mut_strn(NULL doc)");
  TEST_CHECK(NULL == dm_json_mut_copy(NULL, NULL), "TC-DM-024: mut_copy(NULL)");
  TEST_CHECK(DM_FALSE == dm_json_mut_obj_put(NULL, NULL, "k", NULL), "TC-DM-024: mut_obj_put NULL");
  TEST_CHECK(DM_FALSE == dm_json_mut_obj_del(NULL, "k"), "TC-DM-024: mut_obj_del(NULL)");
  TEST_CHECK(DM_FALSE == dm_json_mut_arr_add(NULL, NULL), "TC-DM-024: mut_arr_add(NULL)");
  uLen = 88u;
  TEST_CHECK((NULL == dm_json_write_opts(NULL, DM_JSON_WRITE_PRETTY_2SP, &uLen)) && (0u == uLen),
             "TC-DM-024: write_opts(NULL)");

  /* 类型错配与敏感文档 mut_copy 零泄漏校验 */
  pstMut = dm_json_mut_new(DM_TRUE);
  TEST_CHECK(NULL != pstMut, "TC-DM-024: sens mut_new");
  pstObj = dm_json_mut_obj(pstMut);
  pstArr = dm_json_mut_arr(pstMut);
  pstInt = dm_json_mut_int(pstMut, 7);
  TEST_CHECK(NULL == dm_json_mut_strn(pstMut, NULL, 0u), "TC-DM-024: mut_strn(NULL str)");
  TEST_CHECK(NULL == dm_json_mut_copy(pstMut, NULL), "TC-DM-024: mut_copy(NULL src)");
  TEST_CHECK(DM_FALSE == dm_json_mut_obj_put(pstMut, pstObj, "k", NULL),
             "TC-DM-024: obj_put NULL val");
  TEST_CHECK(DM_FALSE == dm_json_mut_obj_put(pstMut, pstObj, NULL, pstInt),
             "TC-DM-024: obj_put NULL key");
  TEST_CHECK(DM_FALSE == dm_json_mut_obj_put(pstMut, pstArr, "k", pstInt),
             "TC-DM-024: obj_put onto arr");
  TEST_CHECK(DM_FALSE == dm_json_mut_obj_del(pstArr, "k"), "TC-DM-024: obj_del onto arr");
  TEST_CHECK(DM_FALSE == dm_json_mut_obj_del(pstObj, NULL), "TC-DM-024: obj_del NULL key");
  TEST_CHECK(DM_FALSE == dm_json_mut_arr_add(pstObj, pstInt), "TC-DM-024: arr_add onto obj");
  TEST_CHECK(DM_FALSE == dm_json_mut_arr_add(pstArr, NULL), "TC-DM-024: arr_add NULL val");
  {
    static const char s_acSensSrc[] = "{\"tok\":\"sec_copy_123\"}";
    dm_json_doc_t *pstSensSrc = NULL;
    dm_json_mut_val_t *pstSensCopy = NULL;
    dm_mem_tag_stat_st stStat;
    int iErr = DM_OK;

    pstSensSrc = dm_json_read_sensitive(s_acSensSrc, sizeof(s_acSensSrc) - 1u, 0u, &iErr);
    TEST_CHECK((NULL != pstSensSrc) && (DM_OK == iErr), "TC-DM-024: sens read");
    pstSensCopy = dm_json_mut_copy(pstMut, dm_json_doc_root(pstSensSrc));
    TEST_CHECK(NULL != pstSensCopy, "TC-DM-024: sens mut_copy");
    dm_json_mut_set_root(pstMut, pstSensCopy);
    dm_json_doc_free(pstSensSrc);
    dm_json_mut_free(pstMut);
    pstMut = NULL;
    dm_mem_tag_stat(DM_MEM_TAG_EXT_7, &stStat);
    TEST_CHECK(0u == stStat.u64LiveBytes, "TC-DM-024: sens mut_copy live bytes == 0");
  }
  dm_json_mut_free(pstMut);
  return;
}

static void test_tc_dm_025_json_read_opts_raw_number(void)
{
  static const char s_acPayload[] = "{\"a\":1e2,\"b\":0.00001,\"c\":-42,\"s\":\"1e2\"}";
  char acBuf[64];
  size_t uPayLen = sizeof(s_acPayload) - 1u;
  dm_json_doc_t *pstDocRaw = NULL;
  dm_json_doc_t *pstDocDef = NULL;
  dm_json_doc_t *pstDocRead = NULL;
  dm_json_doc_t *pstDocUnk = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const dm_json_val_t *pstVal = NULL;
  const char *pcRaw = NULL;
  const char *pcStr = NULL;
  size_t uLen = 0u;
  int64 i64Val = 0;
  uint64 u64Val = 0u;
  double dVal = 0.0;
  int iErr = DM_OK;
  dm_mem_tag_stat_st stStat;

  /* 1) DM_JSON_READ_NUMBER_AS_RAW：保留原始数字字面量且不依赖调用方入参缓冲 */
  memcpy(acBuf, s_acPayload, uPayLen + 1u);
  pstDocRaw = dm_json_read_opts(acBuf, uPayLen, 0u, DM_JSON_READ_NUMBER_AS_RAW, &iErr);
  memset(acBuf, 'X', sizeof(acBuf));
  TEST_CHECK((NULL != pstDocRaw) && (DM_OK == iErr), "TC-DM-025: read_opts raw number");
  pstRoot = dm_json_doc_root(pstDocRaw);
  TEST_CHECK(DM_JSON_OBJ == dm_json_val_type(pstRoot), "TC-DM-025: raw doc root type OBJ");

  uLen = 99u;
  TEST_CHECK((NULL == dm_json_val_raw(pstRoot, &uLen)) && (0u == uLen),
             "TC-DM-025: obj node val_raw returns NULL and zeroes len");

  pstVal = dm_json_obj_get(pstRoot, "a");
  TEST_CHECK(DM_JSON_RAW == dm_json_val_type(pstVal), "TC-DM-025: a type DM_JSON_RAW");
  pcRaw = dm_json_val_raw(pstVal, &uLen);
  TEST_CHECK((NULL != pcRaw) && (3u == uLen) && (0 == strcmp(pcRaw, "1e2")),
             "TC-DM-025: a raw == \"1e2\" len 3");
  pcRaw = dm_json_val_raw(pstVal, NULL);
  TEST_CHECK((NULL != pcRaw) && (0 == strcmp(pcRaw, "1e2")), "TC-DM-025: a raw with puLen==NULL");
  TEST_CHECK(NULL == dm_json_val_str(pstVal, &uLen), "TC-DM-025: raw node rejects val_str");
  TEST_CHECK(DM_FALSE == dm_json_val_double(pstVal, &dVal),
             "TC-DM-025: raw node rejects val_double");
  TEST_CHECK(DM_FALSE == dm_json_val_int(pstVal, &i64Val), "TC-DM-025: raw node rejects val_int");
  TEST_CHECK(DM_FALSE == dm_json_val_u64(pstVal, &u64Val), "TC-DM-025: raw node rejects val_u64");

  pstVal = dm_json_obj_get(pstRoot, "b");
  TEST_CHECK(DM_JSON_RAW == dm_json_val_type(pstVal), "TC-DM-025: b type DM_JSON_RAW");
  pcRaw = dm_json_val_raw(pstVal, &uLen);
  TEST_CHECK((NULL != pcRaw) && (7u == uLen) && (0 == strcmp(pcRaw, "0.00001")),
             "TC-DM-025: b raw == \"0.00001\" len 7");

  pstVal = dm_json_obj_get(pstRoot, "c");
  TEST_CHECK(DM_JSON_RAW == dm_json_val_type(pstVal), "TC-DM-025: c type DM_JSON_RAW");
  pcRaw = dm_json_val_raw(pstVal, &uLen);
  TEST_CHECK((NULL != pcRaw) && (3u == uLen) && (0 == strcmp(pcRaw, "-42")),
             "TC-DM-025: c raw == \"-42\" len 3");

  pstVal = dm_json_obj_get(pstRoot, "s");
  TEST_CHECK(DM_JSON_STR == dm_json_val_type(pstVal), "TC-DM-025: s type DM_JSON_STR");
  uLen = 77u;
  TEST_CHECK((NULL == dm_json_val_raw(pstVal, &uLen)) && (0u == uLen),
             "TC-DM-025: string node val_raw returns NULL and zeroes len");
  pcStr = dm_json_val_str(pstVal, &uLen);
  TEST_CHECK((NULL != pcStr) && (3u == uLen) && (0 == strcmp(pcStr, "1e2")),
             "TC-DM-025: string node still readable via val_str");

  /* 2) DM_JSON_READ_DEFAULT 与 dm_json_read 行为完全一致；未知标志位忽略 */
  pstDocDef = dm_json_read_opts(s_acPayload, uPayLen, 0u, DM_JSON_READ_DEFAULT, &iErr);
  TEST_CHECK((NULL != pstDocDef) && (DM_OK == iErr), "TC-DM-025: read_opts default");
  pstDocRead = dm_json_read(s_acPayload, uPayLen, 0u, &iErr);
  TEST_CHECK((NULL != pstDocRead) && (DM_OK == iErr), "TC-DM-025: dm_json_read");
  pstDocUnk = dm_json_read_opts(s_acPayload, uPayLen, 0u, (1u << 15), NULL);
  TEST_CHECK(NULL != pstDocUnk, "TC-DM-025: read_opts unknown flag with piErr==NULL");

  pstRoot = dm_json_doc_root(pstDocDef);
  TEST_CHECK(DM_JSON_REAL == dm_json_val_type(dm_json_obj_get(pstRoot, "a")),
             "TC-DM-025: default a is REAL");
  TEST_CHECK((DM_TRUE == dm_json_val_double(dm_json_obj_get(pstRoot, "a"), &dVal)) &&
                 (fabs(dVal - 100.0) < 1e-9),
             "TC-DM-025: default a == 100.0");
  uLen = 55u;
  TEST_CHECK((NULL == dm_json_val_raw(dm_json_obj_get(pstRoot, "a"), &uLen)) && (0u == uLen),
             "TC-DM-025: default a rejects val_raw");
  TEST_CHECK((DM_TRUE == dm_json_val_double(dm_json_obj_get(pstRoot, "b"), &dVal)) &&
                 (fabs(dVal - 0.00001) < 1e-12),
             "TC-DM-025: default b == 0.00001");
  TEST_CHECK((DM_TRUE == dm_json_val_int(dm_json_obj_get(pstRoot, "c"), &i64Val)) &&
                 (-42LL == i64Val),
             "TC-DM-025: default c == -42");
  TEST_CHECK(DM_JSON_REAL == dm_json_val_type(dm_json_obj_get(dm_json_doc_root(pstDocRead), "a")),
             "TC-DM-025: dm_json_read matches default a REAL");
  TEST_CHECK(DM_JSON_INT == dm_json_val_type(dm_json_obj_get(dm_json_doc_root(pstDocRead), "c")),
             "TC-DM-025: dm_json_read matches default c INT");
  TEST_CHECK(DM_JSON_REAL == dm_json_val_type(dm_json_obj_get(dm_json_doc_root(pstDocUnk), "a")),
             "TC-DM-025: unknown flag keeps default REAL");

  dm_json_doc_free(pstDocRaw);
  dm_json_doc_free(pstDocDef);
  dm_json_doc_free(pstDocRead);
  dm_json_doc_free(pstDocUnk);

  /* 3) NULL、空串、超 uMaxBytes 与语法错误拦截 */
  TEST_CHECK(NULL == dm_json_read_opts(NULL, 4u, 0u, DM_JSON_READ_NUMBER_AS_RAW, &iErr),
             "TC-DM-025: NULL text returns NULL");
  TEST_CHECK_INT(iErr, DM_INVALID, "TC-DM-025: NULL text -> DM_INVALID");

  TEST_CHECK(NULL == dm_json_read_opts("", 0u, 0u, DM_JSON_READ_NUMBER_AS_RAW, &iErr),
             "TC-DM-025: empty text returns NULL");
  TEST_CHECK_INT(iErr, DM_INVALID, "TC-DM-025: empty text -> DM_INVALID");

  TEST_CHECK(NULL == dm_json_read_opts(s_acPayload, uPayLen, 8u, DM_JSON_READ_NUMBER_AS_RAW, &iErr),
             "TC-DM-025: uLen > uMaxBytes returns NULL");
  TEST_CHECK_INT(iErr, DM_OVERFLOW, "TC-DM-025: uLen > uMaxBytes -> DM_OVERFLOW");

  TEST_CHECK(NULL == dm_json_read_opts("{\"a\":1e}", 8u, 0u, DM_JSON_READ_NUMBER_AS_RAW, &iErr),
             "TC-DM-025: malformed number rejected");
  TEST_CHECK_INT(iErr, DM_JSON_SYNTAX, "TC-DM-025: malformed number -> DM_JSON_SYNTAX");

  TEST_CHECK(NULL == dm_json_read_opts("{\"a\":1,}", 8u, 0u, DM_JSON_READ_NUMBER_AS_RAW, &iErr),
             "TC-DM-025: trailing comma rejected in raw mode");
  TEST_CHECK_INT(iErr, DM_JSON_SYNTAX, "TC-DM-025: trailing comma -> DM_JSON_SYNTAX");

  TEST_CHECK(NULL == dm_json_read_opts("{\"a\":1e}", 8u, 0u, DM_JSON_READ_NUMBER_AS_RAW, NULL),
             "TC-DM-025: syntax error with piErr==NULL safe");

  dm_mem_tag_stat(DM_MEM_TAG_EXT_6, &stStat);
  TEST_CHECK(0u == stStat.u64LiveBytes, "TC-DM-025: DM_MEM_TAG_EXT_6 live bytes == 0");
  return;
}

int main(void)
{
  size_t uBaseLeaked = 0u;
  const char *pcTagJ = NULL;
  const char *pcTagS = NULL;

  dm_mem_tag_init();
  uBaseLeaked = dm_mem_leaked_bytes();

  test_tc_dm_020_json_limits_strict_int64();
  test_tc_dm_021_json_sensitive_zeroize();
  test_tc_dm_022_json_dom_readonly();
  test_tc_dm_023_json_mut_construct_and_write_opts();
  test_tc_dm_024_json_null_robustness();
  test_tc_dm_025_json_read_opts_raw_number();

  pcTagJ = dm_mem_tag_get_name(DM_MEM_TAG_EXT_6);
  pcTagS = dm_mem_tag_get_name(DM_MEM_TAG_EXT_7);
  if ((NULL == pcTagJ) || (0 != strcmp(pcTagJ, "ext.json")) || (NULL == pcTagS) ||
      (0 != strcmp(pcTagS, "ext.json_sens")))
  {
    fprintf(stderr, "[FAIL] ext.json tags not registered\n");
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
    fprintf(stderr, "[test_ext_json] FAILED (%d failures)\n", g_iFail);
    return 1;
  }
  printf("[test_ext_json] ALL PASS (leaked=%zu)\n", dm_mem_leaked_bytes() - uBaseLeaked);
  return 0;
}
