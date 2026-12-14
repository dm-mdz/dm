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
  static const char s_acBadUtf8[] = {'{', '"', 'a', '"', ':', '"', (char)0xFF, '"', '}', '\0'};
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

int main(void)
{
  size_t uBaseLeaked = 0u;
  const char *pcTagJ = NULL;
  const char *pcTagS = NULL;

  dm_mem_tag_init();
  uBaseLeaked = dm_mem_leaked_bytes();

  test_tc_dm_020_json_limits_strict_int64();
  test_tc_dm_021_json_sensitive_zeroize();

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
