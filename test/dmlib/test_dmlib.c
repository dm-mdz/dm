/**
 ******************************************************************************
 * @file    test_dmlib.c
 * @brief   dm 基础设施测试:list / hash / mem 标签统计 / tlv / log。
 *          输出英文、注释中文;断言失败只记账不中断,一次跑完看全貌。
 ******************************************************************************
 */

#define DM_LOG_MOD "tlog"
#include <dm.h>
#ifdef DM_ENABLE_GATHER
#include <dm/gather.h>
#endif
#include <dm/diag.h>
#include <dm/hash.h>
#include <dm/list.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/tlv.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================ 迷你断言 ============================ */
static int g_iPass = 0;
static int g_iFail = 0;

#define TEST_CASE(name) printf("-- %s\n", (name))
#define TEST_CHECK(expr)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (expr)                                                                                      \
    {                                                                                              \
      g_iPass++;                                                                                   \
    }                                                                                              \
    else                                                                                           \
    {                                                                                              \
      g_iFail++;                                                                                   \
      printf("   FAIL %d  %s\n", __LINE__, #expr);                                                 \
    }                                                                                              \
  } while (0)

/* ============================ list ============================ */
typedef struct test_item
{
  dm_list_node_st stNode;
  int iValue;
} test_item_st;

static void test_list(void)
{
  dm_list_st stList;
  test_item_st astItem[5];
  dm_list_node_st *pstNode = NULL;
  dm_list_node_st *pstNext = NULL;
  int iSum = 0;
  int iIdx = 0;

  TEST_CASE("list: add head/tail, order, delete, foreach safe");
  dm_list_init(&stList);
  TEST_CHECK(dm_list_is_empty(&stList));
  TEST_CHECK(NULL == dm_list_del_head(&stList));
  for (iIdx = 0; iIdx < 5; iIdx++)
  {
    astItem[iIdx].iValue = iIdx;
    dm_list_node_init(&astItem[iIdx].stNode);
  }
  dm_list_add_tail(&stList, &astItem[1].stNode);
  dm_list_add_tail(&stList, &astItem[2].stNode);
  dm_list_add_head(&stList, &astItem[0].stNode);
  dm_list_add_tail(&stList, &astItem[3].stNode);
  TEST_CHECK(0 == DM_LIST_ENTRY(dm_list_first(&stList), test_item_st, stNode)->iValue);
  TEST_CHECK(3 == DM_LIST_ENTRY(dm_list_last(&stList), test_item_st, stNode)->iValue);

  iIdx = 0;
  DM_LIST_FOREACH(&stList, pstNode)
  {
    TEST_CHECK(iIdx == DM_LIST_ENTRY(pstNode, test_item_st, stNode)->iValue);
    iIdx++;
  }
  TEST_CHECK(4 == iIdx);
  TEST_CHECK(1 == DM_LIST_NEXT_ENTRY(&astItem[0].stNode, test_item_st, stNode)->iValue);

  /* 安全遍历中删除偶数项 */
  DM_LIST_FOREACH_SAFE(&stList, pstNode, pstNext)
  {
    if (0 == (DM_LIST_ENTRY(pstNode, test_item_st, stNode)->iValue % 2))
    {
      dm_list_del_node(pstNode);
    }
  }
  DM_LIST_FOREACH(&stList, pstNode)
  {
    iSum += DM_LIST_ENTRY(pstNode, test_item_st, stNode)->iValue;
  }
  TEST_CHECK(4 == iSum); /* 剩 1 + 3 */
  TEST_CHECK(&astItem[1].stNode == dm_list_del_head(&stList));
  TEST_CHECK(&astItem[3].stNode == dm_list_del_tail(&stList));
  TEST_CHECK(dm_list_is_empty(&stList));
  return;
}

/* ============================ hash ============================ */
static int g_iFreed = 0;

static void test_hash_free(dm_in void *pvValue)
{
  (void)pvValue;
  g_iFreed++;
  return;
}

static void test_hash(void)
{
  dm_hash_table_st stTable;
  static int aiValue[1000];
  uint32 u32Key = 0;
  int iMiss = 0;

  TEST_CASE("hash: init args, add/find/del, collisions, destroy frees values");
  memset(&stTable, 0, sizeof(stTable));
  TEST_CHECK(DM_INVALID == dm_hash_init(NULL, 8, NULL));
  TEST_CHECK(DM_INVALID == dm_hash_init(&stTable, 0, NULL));
  TEST_CHECK(DM_SUCCESS == dm_hash_init(&stTable, 7, NULL)); /* 桶少、键多:逼出链式冲突 */
  TEST_CHECK(dm_hash_is_empty(&stTable));

  for (u32Key = 0; u32Key < 1000u; u32Key++)
  {
    aiValue[u32Key] = (int)u32Key * 3;
    TEST_CHECK(DM_SUCCESS == dm_hash_add(&stTable, u32Key, &aiValue[u32Key]));
  }
  TEST_CHECK(1000u == dm_hash_count(&stTable));
  for (u32Key = 0; u32Key < 1000u; u32Key++)
  {
    int *piValue = (int *)dm_hash_find(&stTable, u32Key);
    if ((NULL == piValue) || (*piValue != (int)u32Key * 3))
    {
      iMiss++;
    }
  }
  TEST_CHECK(0 == iMiss);
  TEST_CHECK(NULL == dm_hash_find(&stTable, 5000u));

  TEST_CHECK(DM_SUCCESS == dm_hash_del(&stTable, 10u, test_hash_free));
  TEST_CHECK(NULL == dm_hash_find(&stTable, 10u));
  TEST_CHECK(DM_SUCCESS != dm_hash_del(&stTable, 10u, test_hash_free));
  TEST_CHECK(999u == dm_hash_count(&stTable));

  /* DM_HASH_FOREACH 无悬空 if/else 隐患且遍历计数准确 */
  {
    dm_hash_node_st *pstHNode = NULL;
    dm_list_node_st *pstLNode = NULL;
    uint32 u32Bkt = 0u;
    uint32 u32Visited = 0u;
    if (1)
    {
      DM_HASH_FOREACH(&stTable, pstHNode, u32Bkt, pstLNode)
      {
        if (NULL != pstHNode)
        {
          u32Visited++;
        }
      }
    }
    TEST_CHECK(999u == u32Visited);
  }

  dm_hash_destroy(&stTable, test_hash_free);
  TEST_CHECK(1000 == g_iFreed);
  TEST_CHECK(NULL == stTable.pstBuckets && 0u == dm_hash_count(&stTable));
  return;
}

/* ============================ mem ============================ */
static void test_mem(void)
{
  size_t uBase = dm_mem_tag_count();
  uint8 *pu8A = NULL;
  uint8 *pu8B = NULL;

  TEST_CASE("mem tag: alloc/realloc/free keep live count exact");
  pu8A = (uint8 *)dm_malloc_tag(100, DM_MEM_TAG_LINK_TX);
  pu8B = (uint8 *)dm_calloc_tag(10, 10, DM_MEM_TAG_LINK_RX);
  TEST_CHECK(NULL != pu8A && NULL != pu8B);
  TEST_CHECK(uBase + 2u == dm_mem_tag_count());
  TEST_CHECK(0 == pu8B[0] && 0 == pu8B[99]);

  memset(pu8A, 0xAB, 100);
  pu8A = (uint8 *)dm_realloc_tag(pu8A, 4096);
  TEST_CHECK(NULL != pu8A && 0xAB == pu8A[99]);
  TEST_CHECK(uBase + 2u == dm_mem_tag_count());

  /* calloc 乘法溢出:返回 NULL,计数不变 */
  TEST_CHECK(NULL == dm_calloc_tag((size_t)-1, 16, DM_MEM_TAG_LINK_RX));
  TEST_CHECK(uBase + 2u == dm_mem_tag_count());

  dm_free_tag(pu8A);
  dm_free_tag(pu8B);
  dm_free_tag(NULL);
  TEST_CHECK(uBase == dm_mem_tag_count());

  /* 统一 SLUB 收口验证：dm_malloc/calloc/realloc/free、hash 标签、混用与 >4KB 大块 */
  {
    dm_mem_tag_stat_st stBefore = {0};
    dm_mem_tag_stat_st stAfter = {0};
    dm_mem_tag_stat_st stHash = {0};
    uint64 u64Bad0 = dm_mem_bad_free_count();
    uint8 *pu8M = NULL;
    uint8 *pu8C = NULL;
    uint8 *pu8Big = NULL;
    dm_hash_table_st stHt;
    int iVal = 123;

    dm_mem_tag_stat(DM_MEM_TAG_UV_OTHER, &stBefore);
    pu8M = (uint8 *)dm_malloc(64u);
    pu8C = (uint8 *)dm_calloc(4u, 32u);
    TEST_CHECK(NULL != pu8M && NULL != pu8C && 0u == pu8C[127]);
    pu8M[0] = 0x3Cu;
    pu8M = (uint8 *)dm_realloc(pu8M, 256u);
    TEST_CHECK(NULL != pu8M && 0x3Cu == pu8M[0]);
    dm_mem_tag_stat(DM_MEM_TAG_UV_OTHER, &stAfter);
    TEST_CHECK(stAfter.u64LiveBlocks == stBefore.u64LiveBlocks + 2u);
    dm_free(pu8M);
    dm_free(pu8C);
    dm_mem_tag_stat(DM_MEM_TAG_UV_OTHER, &stAfter);
    TEST_CHECK(stAfter.u64LiveBlocks == stBefore.u64LiveBlocks);

    /* 默认 SLUB 模式下共头容错验证：dm_malloc <-> dm_free_tag 与 dm_malloc_tag <-> dm_free */
    pu8M = (uint8 *)dm_malloc(48u);
    pu8C = (uint8 *)dm_malloc_tag(48u, DM_MEM_TAG_SCENARIO);
    TEST_CHECK(NULL != pu8M && NULL != pu8C);
    errno = ENOENT;
    dm_free_tag(pu8M);
    TEST_CHECK(ENOENT == errno);
    errno = EAGAIN;
    dm_free(pu8C);
    TEST_CHECK(EAGAIN == errno);
    errno = EINVAL;
    dm_free_tag(NULL);
    TEST_CHECK(EINVAL == errno);
    TEST_CHECK(dm_mem_bad_free_count() == u64Bad0);

    /* 边界语义：malloc(0)/calloc(0,16)/realloc(NULL,64)/realloc(p,0)/reallocf(p,128) */
    TEST_CHECK(NULL == dm_malloc(0u));
    pu8C = (uint8 *)dm_calloc(0u, 16u);
    dm_free(pu8C);
    pu8M = (uint8 *)dm_realloc(NULL, 64u);
    TEST_CHECK(NULL != pu8M);
    pu8M[0] = 0x55u;
    pu8M = (uint8 *)dm_reallocf(pu8M, 128u);
    TEST_CHECK(NULL != pu8M && 0x55u == pu8M[0]);
    TEST_CHECK(NULL == dm_realloc(pu8M, 0u));
    dm_mem_tag_stat(DM_MEM_TAG_UV_OTHER, &stAfter);
    TEST_CHECK(stAfter.u64LiveBlocks == stBefore.u64LiveBlocks);

    /* >4KB 大块直通 libc malloc/realloc/free：无递归、字节精确且保留 errno */
    pu8Big = (uint8 *)dm_malloc(8192u);
    TEST_CHECK(NULL != pu8Big);
    pu8Big[8191] = 0x7Eu;
    pu8Big = (uint8 *)dm_realloc(pu8Big, 16384u);
    TEST_CHECK(NULL != pu8Big && 0x7Eu == pu8Big[8191]);
    dm_mem_tag_stat(DM_MEM_TAG_UV_OTHER, &stAfter);
    TEST_CHECK(stAfter.u64LiveBlocks == stBefore.u64LiveBlocks + 1u);
    TEST_CHECK(stAfter.u64LiveBytes == stBefore.u64LiveBytes + 16384u);
    errno = EPERM;
    dm_free(pu8Big);
    TEST_CHECK(EPERM == errno);
    dm_mem_tag_stat(DM_MEM_TAG_UV_OTHER, &stAfter);
    TEST_CHECK(stAfter.u64LiveBlocks == stBefore.u64LiveBlocks);

    /* dm_mem_tag_get_name 只读查询 */
    TEST_CHECK(0 == strcmp(dm_mem_tag_get_name(DM_MEM_TAG_SERVICE_GATHER), "svc.gather"));
    TEST_CHECK(0 == strcmp(dm_mem_tag_get_name(DM_MEM_TAG_MOD), "mod"));
    TEST_CHECK(NULL == dm_mem_tag_get_name(-1));
    TEST_CHECK(NULL == dm_mem_tag_get_name(DM_MEM_TAG_COUNT));

    /* hash.h 独立记入 DM_MEM_TAG_INFRA_HASH（1 桶 + 1 节点 = 2 块）并在 destroy 后归零 */
    memset(&stHt, 0, sizeof(stHt));
    TEST_CHECK(DM_SUCCESS == dm_hash_init(&stHt, 8u, NULL));
    TEST_CHECK(DM_SUCCESS == dm_hash_add(&stHt, 1u, &iVal));
    dm_mem_tag_stat(DM_MEM_TAG_INFRA_HASH, &stHash);
    TEST_CHECK(2u == stHash.u64LiveBlocks);
    dm_hash_destroy(&stHt, NULL);
    dm_mem_tag_stat(DM_MEM_TAG_INFRA_HASH, &stHash);
    TEST_CHECK(0u == stHash.u64LiveBlocks);
    TEST_CHECK(uBase == dm_mem_tag_count());

    /* SLUB 批量 1024B 热页滞回 + dm_mem_trim() 全量归还验证 */
    {
      void *apvBatch[1000];
      int iRound = 0;
      int iIdx = 0;
      for (iRound = 0; iRound < 3; iRound++)
      {
        for (iIdx = 0; iIdx < 1000; iIdx++)
        {
          apvBatch[iIdx] = dm_malloc_tag(1024u, DM_MEM_TAG_LINK_TX);
          if (NULL != apvBatch[iIdx])
          {
            ((uint8 *)apvBatch[iIdx])[0] = (uint8)(iIdx & 0xFF);
          }
        }
        for (iIdx = 0; iIdx < 1000; iIdx++)
        {
          dm_free_tag(apvBatch[iIdx]);
        }
      }
      dm_mem_trim();
      TEST_CHECK(uBase == dm_mem_tag_count());
      TEST_CHECK(dm_mem_bad_free_count() == u64Bad0);
    }
  }
  return;
}

/* ============================ tlv & frame64 ============================ */
static void test_mem_zeroize(void)
{
  uint8 au8Buf[33];
  uint8 *pu8Heap = NULL;
  size_t uIdx = 0u;
  size_t uBefore = 0u;

  TEST_CASE("mem_zeroize: NULL/zero-len guard, exact wipe, boundary preserved");
  dm_mem_zeroize(NULL, 0u);
  dm_mem_zeroize(NULL, 64u);

  memset(au8Buf, 0xA5, sizeof(au8Buf));
  dm_mem_zeroize(au8Buf, 0u);
  TEST_CHECK(0xA5u == au8Buf[0]);
  TEST_CHECK(0xA5u == au8Buf[32]);

  dm_mem_zeroize(au8Buf, 32u);
  for (uIdx = 0u; uIdx < 32u; uIdx++)
  {
    TEST_CHECK(0u == au8Buf[uIdx]);
  }
  TEST_CHECK(0xA5u == au8Buf[32]);

  uBefore = dm_mem_leaked_bytes();
  pu8Heap = (uint8 *)dm_malloc_tag(17u, DM_MEM_TAG_UV_OTHER);
  TEST_CHECK(NULL != pu8Heap);
  if (NULL != pu8Heap)
  {
    memset(pu8Heap, 0x5A, 17u);
    dm_mem_zeroize(pu8Heap, 17u);
    for (uIdx = 0u; uIdx < 17u; uIdx++)
    {
      TEST_CHECK(0u == pu8Heap[uIdx]);
    }
    dm_free_tag(pu8Heap);
  }
  TEST_CHECK(uBefore == dm_mem_leaked_bytes());
  return;
}

static void test_tlv(void)
{
  uint8 au8Buf[128];
  uint8 au8Small[8];
  uint8 au8Bad[16];
  uint8 au8EmbedNul[4] = {'a', '\0', 'b', 'c'};
  dm_tlv_wr_st stWr = {0};
  dm_tlv_rd_st stRd = {0};
  dm_tlv_item_st stItem = {0};
  uint8 u8Val = 0u;
  uint16 u16Val = 0u;
  uint32 u32Val = 0u;
  int32 i32Val = 0;
  uint64 u64Val = 0u;
  int64 i64Val = 0;
  char acStr[16];
  int iGot = 0;
  int iRet = 0;

  TEST_CASE("tlv: big-endian 64-bit, round trip, unknown skip, strict bounds & overflow");
  /* frame.h 64-bit 大端往返 */
  dm_frame_wr64(au8Bad, 0x0102030405060708ull);
  TEST_CHECK(0x01u == au8Bad[0] && 0x08u == au8Bad[7]);
  TEST_CHECK(0x0102030405060708ull == dm_frame_rd64(au8Bad));

  /* 正常多字段编码（含未知 tag 0x9999 用于验证前后兼容跳过） */
  dm_tlv_wr_init(&stWr, au8Buf, sizeof(au8Buf));
  TEST_CHECK(0 == dm_tlv_put_u8(&stWr, 1u, 0x7Fu));
  TEST_CHECK(0 == dm_tlv_put_u16(&stWr, 2u, 0x1234u));
  TEST_CHECK(0 == dm_tlv_put_u32(&stWr, 3u, 0xA1B2C3D4u));
  TEST_CHECK(0 == dm_tlv_put_i32(&stWr, 4u, -42));
  TEST_CHECK(0 == dm_tlv_put_u64(&stWr, 5u, 0x0102030405060708ull));
  TEST_CHECK(0 == dm_tlv_put_i64(&stWr, 6u, -1234567890123ll));
  TEST_CHECK(0 == dm_tlv_put_bytes(&stWr, 0x9999u, "skip", 4u));
  TEST_CHECK(0 == dm_tlv_put_str(&stWr, 7u, "dm_tlv"));
  TEST_CHECK(dm_tlv_wr_ok(&stWr));
  TEST_CHECK(dm_tlv_wr_len(&stWr) > 0u);

  /* 游标零拷贝遍历 + 未知 tag 跳过 */
  dm_tlv_rd_init(&stRd, au8Buf, dm_tlv_wr_len(&stWr));
  while (1 == (iRet = dm_tlv_next(&stRd, &stItem)))
  {
    if (1u == stItem.u16Tag)
    {
      TEST_CHECK(dm_tlv_as_u8(&stItem, &u8Val) && 0x7Fu == u8Val);
      iGot++;
    }
    else if (2u == stItem.u16Tag)
    {
      TEST_CHECK(dm_tlv_as_u16(&stItem, &u16Val) && 0x1234u == u16Val);
      iGot++;
    }
    else if (3u == stItem.u16Tag)
    {
      TEST_CHECK(dm_tlv_as_u32(&stItem, &u32Val) && 0xA1B2C3D4u == u32Val);
      iGot++;
    }
    else if (4u == stItem.u16Tag)
    {
      TEST_CHECK(dm_tlv_as_i32(&stItem, &i32Val) && -42 == i32Val);
      iGot++;
    }
    else if (5u == stItem.u16Tag)
    {
      TEST_CHECK(dm_tlv_as_u64(&stItem, &u64Val) && 0x0102030405060708ull == u64Val);
      iGot++;
    }
    else if (6u == stItem.u16Tag)
    {
      TEST_CHECK(dm_tlv_as_i64(&stItem, &i64Val) && -1234567890123ll == i64Val);
      iGot++;
    }
    else if (7u == stItem.u16Tag)
    {
      TEST_CHECK(dm_tlv_as_cstr(&stItem, acStr, sizeof(acStr)) && 0 == strcmp(acStr, "dm_tlv"));
      TEST_CHECK(!dm_tlv_as_cstr(&stItem, acStr, 4u)); /* 缓冲不足必须拒收且 NUL 结尾 */
      TEST_CHECK('\0' == acStr[0]);
      iGot++;
    }
  }
  TEST_CHECK(0 == iRet && 7 == iGot);

  /* 粘滞写溢出：写满后保持错误态且不再写入 */
  dm_tlv_wr_init(&stWr, au8Small, sizeof(au8Small));
  TEST_CHECK(-1 == dm_tlv_put_u32(&stWr, 1u, 1u)); /* 需要 6+4=10B > 8B */
  TEST_CHECK(!dm_tlv_wr_ok(&stWr) && 0u == dm_tlv_wr_len(&stWr));
  TEST_CHECK(-1 == dm_tlv_put_u8(&stWr, 2u, 1u)); /* 粘滞错误拒收后续写入 */

  /* 截断头 / 截断值 / 0xFFFFFFFF 长度回绕攻击全部返回 -1 */
  dm_tlv_rd_init(&stRd, au8Buf, 5u);
  TEST_CHECK(-1 == dm_tlv_next(&stRd, &stItem));
  dm_frame_wr16(au8Bad, 1u);
  dm_frame_wr32(au8Bad + 2u, 0xFFFFFFFFu);
  dm_tlv_rd_init(&stRd, au8Bad, sizeof(au8Bad));
  TEST_CHECK(-1 == dm_tlv_next(&stRd, &stItem));
  dm_frame_wr32(au8Bad + 2u, 20u);
  dm_tlv_rd_init(&stRd, au8Bad, 10u);
  TEST_CHECK(-1 == dm_tlv_next(&stRd, &stItem));

  /* 内嵌 NUL 字节串被 as_cstr 拒收，且宽错型解码拒收 */
  dm_tlv_wr_init(&stWr, au8Buf, sizeof(au8Buf));
  TEST_CHECK(0 == dm_tlv_put_bytes(&stWr, 8u, au8EmbedNul, 4u));
  dm_tlv_rd_init(&stRd, au8Buf, dm_tlv_wr_len(&stWr));
  TEST_CHECK(1 == dm_tlv_next(&stRd, &stItem));
  TEST_CHECK(!dm_tlv_as_cstr(&stItem, acStr, sizeof(acStr)));
  TEST_CHECK(!dm_tlv_as_u16(&stItem, &u16Val)); /* 长度 4 != 2 */
  return;
}

/* ============================ log ============================ */
static void test_log_worker(dm_io void *pvArg)
{
  int iId = *(int *)pvArg;
  int i = 0;

  for (i = 0; i < 16; i++)
  {
    DM_LOG_WARN("worker=%d seq=%d", iId, i);
  }
  return;
}

static void test_log(void)
{
  char acTmp[256] = {0};
  char acDir[320] = {0};
  char acFile[384] = {0};
  char acLong[2600];
  char acBuf[12288];
  size_t uTmpLen = sizeof(acTmp);
  size_t uRead = 0u;
  FILE *fp = NULL;
  dm_thread_t astTh[2];
  int aiId[2] = {1, 2};
  dm_fs_st stFs;

  TEST_CASE("log: format(ms/tid/mod), level filter, truncation newline, mt");
  TEST_CHECK(0 == dm_os_tmpdir(acTmp, &uTmpLen));
  snprintf(acDir, sizeof(acDir), "%s/dm_dmlib_tlog_%d", acTmp, (int)dm_os_getpid());
  snprintf(acFile, sizeof(acFile), "%s/tlog.log", acDir);
  remove(acFile);

  TEST_CHECK(DM_SUCCESS == dm_log_init(acDir, "tlog", DM_LOG_LEVEL_INFO, 0, 0));
  dm_log_set_console(0);
  TEST_CHECK(DM_LOG_LEVEL_INFO == dm_log_get_level());

  DM_LOG_DEBUG("filtered_debug_marker");
  DM_LOG_INFO("info_ok_%d", 42);
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  TEST_CHECK(DM_LOG_LEVEL_WARN == dm_log_get_level());
  DM_LOG_INFO("filtered_info_marker");
  DM_LOG_WARN("warn_ok");
  DM_LOG_ERROR("err_ok");

  /* 超长正文（>2400B）：截断后末尾仍必须带 '\n'，后一条日志独立成行 */
  memset(acLong, 'X', sizeof(acLong) - 1u);
  acLong[sizeof(acLong) - 1u] = '\0';
  DM_LOG_ERROR("long=%s", acLong);
  DM_LOG_ERROR("after_long_line");

  /* 多线程并发写日志，同时主线程动态切换级别 */
  {
    int iOk0 = dm_thread_create(&astTh[0], test_log_worker, &aiId[0]);
    int iOk1 = dm_thread_create(&astTh[1], test_log_worker, &aiId[1]);
    TEST_CHECK(0 == iOk0);
    TEST_CHECK(0 == iOk1);
    dm_log_set_level(DM_LOG_LEVEL_DEBUG);
    dm_log_set_level(DM_LOG_LEVEL_WARN);
    if (0 == iOk0)
    {
      dm_thread_join(&astTh[0]);
    }
    if (0 == iOk1)
    {
      dm_thread_join(&astTh[1]);
    }
  }
  dm_log_set_level(DM_LOG_LEVEL_INFO);
  dm_log_close();

  /* 二次 init 复验：主线程仍保持 T00 且重新追加落盘成功 */
  TEST_CHECK(DM_SUCCESS == dm_log_init(acDir, "tlog", DM_LOG_LEVEL_INFO, 0, 0));
  dm_log_set_console(0);
  DM_LOG_INFO("reinit_ok");
  dm_log_close();

  fp = fopen(acFile, "rb");
  TEST_CHECK(NULL != fp);
  if (NULL != fp)
  {
    uRead = fread(acBuf, 1u, sizeof(acBuf) - 1u, fp);
    acBuf[uRead] = '\0';
    fclose(fp);
    TEST_CHECK(uRead > 0u);
    TEST_CHECK('\n' == acBuf[uRead - 1u]);
    TEST_CHECK(NULL == strstr(acBuf, "filtered_debug_marker"));
    TEST_CHECK(NULL == strstr(acBuf, "filtered_info_marker"));
    TEST_CHECK(NULL != strstr(acBuf, " I T00 tlog  test_dmlib.c:"));
    TEST_CHECK(NULL != strstr(acBuf, "info_ok_42\n"));
    TEST_CHECK(NULL != strstr(acBuf, " W T00 tlog  test_dmlib.c:"));
    TEST_CHECK(NULL != strstr(acBuf, " E T00 tlog  test_dmlib.c:"));
    /* 毫秒格式检查：YYYY-MM-DD HH:MM:SS.mmm（第 19 位为 '.'） */
    TEST_CHECK((uRead > 24u) && ('.' == acBuf[19]) && (' ' == acBuf[23]));
    /* 截断行末尾补 '\n'，after_long_line 独立行（前面紧跟换行符后才是日期） */
    TEST_CHECK(NULL != strstr(acBuf, "XXXX\n20"));
    TEST_CHECK(NULL != strstr(acBuf, "after_long_line\n"));
    /* 两子线程分别拿到互斥的 T01 与 T02 编号 */
    TEST_CHECK(NULL != strstr(acBuf, " W T01 tlog  test_dmlib.c:"));
    TEST_CHECK(NULL != strstr(acBuf, " W T02 tlog  test_dmlib.c:"));
    /* 二次 init 复验落盘 */
    TEST_CHECK(NULL != strstr(acBuf, "reinit_ok\n"));
  }

  remove(acFile);
  memset(&stFs, 0, sizeof(stFs));
  dm_fs_rmdir(NULL, &stFs, acDir, NULL);
  dm_fs_req_cleanup(&stFs);
  return;
}

#ifdef DM_ENABLE_GATHER
/* ============================ gather (N:1 共享单 timer) ============================ */
typedef struct test_gather_rec
{
  int iCalls;
  int iLastTimedOut;
  uint32 u32LastCount;
  uint64 au64Keys[8];
  char aacData[8][32];
  int iDestroySelf;
  dm_gather_t *pstSelf;
} test_gather_rec_st;

static void test_gather_cb(dm_in const dm_gather_item_st *pastItems, dm_in uint32 u32Count,
                           dm_in int bTimedOut, dm_io void *pvUser)
{
  test_gather_rec_st *pstRec = (test_gather_rec_st *)pvUser;
  uint32 u32I = 0u;

  pstRec->iCalls++;
  pstRec->iLastTimedOut = bTimedOut;
  pstRec->u32LastCount = u32Count;
  for (u32I = 0u; (u32I < u32Count) && (u32I < 8u); u32I++)
  {
    size_t uCopy = (pastItems[u32I].u32Len < 31u) ? (size_t)pastItems[u32I].u32Len : 31u;
    pstRec->au64Keys[u32I] = pastItems[u32I].u64Key;
    if ((uCopy > 0u) && (NULL != pastItems[u32I].pu8Data))
    {
      memcpy(pstRec->aacData[u32I], pastItems[u32I].pu8Data, uCopy);
    }
    pstRec->aacData[u32I][uCopy] = '\0';
  }
  if ((0 != pstRec->iDestroySelf) && (NULL != pstRec->pstSelf))
  {
    dm_gather_destroy(pstRec->pstSelf);
    pstRec->pstSelf = NULL;
  }
  return;
}

typedef struct
{
  dm_gather_t *pstG;
  int iCalls;
  uint32 u32TotalItems;
} test_win_reenter_st;

static void test__gather_win_reenter_cb(dm_in const dm_gather_item_st *pastItems,
                                        dm_in uint32 u32Count, dm_in int bTimedOut,
                                        dm_io void *pvUser)
{
  test_win_reenter_st *pstRe = (test_win_reenter_st *)pvUser;

  (void)pastItems;
  (void)bTimedOut;
  pstRe->iCalls++;
  pstRe->u32TotalItems += u32Count;
  if (1 == pstRe->iCalls)
  {
    /* 在首次回调内重入 push 两次再次凑满 u32MaxItems=2 */
    TEST_CHECK(DM_SUCCESS == dm_gather_push(pstRe->pstG, 10u, "r1", 2u));
    TEST_CHECK(DM_SUCCESS == dm_gather_push(pstRe->pstG, 11u, "r2", 2u));
  }
  return;
}

static void test_gather(void)
{
  dm_gather_opt_st stOpt;
  dm_gather_t *pstOnce = NULL;
  dm_gather_t *pstWin = NULL;
  dm_gather_t *pstTo = NULL;
  dm_gather_t *pstReent = NULL;
  test_gather_rec_st stRecOnce;
  test_gather_rec_st stRecWin;
  test_gather_rec_st stRecTo;
  test_gather_rec_st stRecReent;
  dm_mem_tag_stat_st stStat;

  TEST_CASE("gather: ONCE barrier, timeout, WINDOW+dedup, flush, re-entrant destroy, 0 leak");

  /* 1) ONCE 模式：满 2 条立刻同步触发，之后 push 返回 DM_BUSY */
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRecOnce, 0, sizeof(stRecOnce));
  stOpt.u8Mode = (uint8)DM_GATHER_ONCE;
  stOpt.u32MaxItems = 2u;
  stOpt.pfOnDone = test_gather_cb;
  stOpt.pvUser = &stRecOnce;
  pstOnce = dm_gather_create(&stOpt);
  TEST_CHECK(NULL != pstOnce);
  TEST_CHECK(DM_SUCCESS == dm_gather_push(pstOnce, 10u, "aa", 2u));
  TEST_CHECK(0 == stRecOnce.iCalls);
  TEST_CHECK(DM_SUCCESS == dm_gather_push(pstOnce, 20u, "bbb", 3u));
  TEST_CHECK((1 == stRecOnce.iCalls) && (0 == stRecOnce.iLastTimedOut) &&
             (2u == stRecOnce.u32LastCount));
  TEST_CHECK((10u == stRecOnce.au64Keys[0]) && (0 == strcmp(stRecOnce.aacData[0], "aa")));
  TEST_CHECK((20u == stRecOnce.au64Keys[1]) && (0 == strcmp(stRecOnce.aacData[1], "bbb")));
  TEST_CHECK(DM_BUSY == dm_gather_push(pstOnce, 30u, "c", 1u));
  dm_gather_destroy(pstOnce);

  /* 2) WINDOW + bDedupByKey：同 Key 覆盖最新载荷不涨计数，满 2 个唯一 Key 触发批次
   * 1，随后超时触发批次 2 */
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRecWin, 0, sizeof(stRecWin));
  stOpt.u8Mode = (uint8)DM_GATHER_WINDOW;
  stOpt.bDedupByKey = 1u;
  stOpt.u32MaxItems = 2u;
  stOpt.u32TimeoutMs = 40u;
  stOpt.pfOnDone = test_gather_cb;
  stOpt.pvUser = &stRecWin;
  pstWin = dm_gather_create(&stOpt);
  TEST_CHECK(NULL != pstWin);
  TEST_CHECK(DM_SUCCESS == dm_gather_push(pstWin, 1u, "v1", 2u));
  TEST_CHECK(DM_SUCCESS == dm_gather_push(pstWin, 1u, "v2", 2u));
  TEST_CHECK(0 == stRecWin.iCalls); /* 去重未满 2 条 */
  TEST_CHECK(DM_SUCCESS == dm_gather_push(pstWin, 2u, "k2", 2u));
  TEST_CHECK((1 == stRecWin.iCalls) && (0 == stRecWin.iLastTimedOut) &&
             (2u == stRecWin.u32LastCount));
  TEST_CHECK(0 == strcmp(stRecWin.aacData[0], "v2"));
  TEST_CHECK(0 == strcmp(stRecWin.aacData[1], "k2"));

  /* 批次 2 仅 push 1 条，与 ONCE 超时实例共享同一个 g_stGatherTimer */
  TEST_CHECK(DM_SUCCESS == dm_gather_push(pstWin, 3u, "late", 4u));

  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRecTo, 0, sizeof(stRecTo));
  stOpt.u8Mode = (uint8)DM_GATHER_ONCE;
  stOpt.u32MaxItems = 5u;
  stOpt.u32TimeoutMs = 30u;
  stOpt.pfOnDone = test_gather_cb;
  stOpt.pvUser = &stRecTo;
  pstTo = dm_gather_create(&stOpt);
  TEST_CHECK(NULL != pstTo);
  TEST_CHECK(DM_SUCCESS == dm_gather_push(pstTo, 99u, "partial", 7u));

  /* 3) 回调内重入 destroy + 手动 flush（0 UAF） */
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stRecReent, 0, sizeof(stRecReent));
  stOpt.u8Mode = (uint8)DM_GATHER_WINDOW;
  stOpt.u32MaxItems = 4u;
  stOpt.pfOnDone = test_gather_cb;
  stOpt.pvUser = &stRecReent;
  pstReent = dm_gather_create(&stOpt);
  TEST_CHECK(NULL != pstReent);
  stRecReent.iDestroySelf = 1;
  stRecReent.pstSelf = pstReent;
  TEST_CHECK(DM_SUCCESS == dm_gather_push(pstReent, 7u, "flushme", 7u));
  dm_gather_flush(pstReent);
  TEST_CHECK((1 == stRecReent.iCalls) && (NULL == stRecReent.pstSelf));

  /* 驱动默认 loop 等待共享 timer 触发两个超时实例（空闲后自动停表自然退出） */
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  TEST_CHECK((1 == stRecTo.iCalls) && (1 == stRecTo.iLastTimedOut) && (1u == stRecTo.u32LastCount));
  TEST_CHECK(0 == strcmp(stRecTo.aacData[0], "partial"));
  TEST_CHECK((2 == stRecWin.iCalls) && (1 == stRecWin.iLastTimedOut) &&
             (1u == stRecWin.u32LastCount));
  TEST_CHECK(0 == strcmp(stRecWin.aacData[0], "late"));

  /* P1-5 回归：WINDOW 模式下在 pfOnDone 内重入 push 再次凑满整批，应循环交付而不永久卡死 DM_BUSY */
  {
    test_win_reenter_st stRe;
    dm_gather_opt_st stReOpt;

    memset(&stRe, 0, sizeof(stRe));
    memset(&stReOpt, 0, sizeof(stReOpt));
    stReOpt.u8Mode = (uint8)DM_GATHER_WINDOW;
    stReOpt.u32MaxItems = 2u;
    stReOpt.u32TimeoutMs = 500u;
    stReOpt.pfOnDone = test__gather_win_reenter_cb;
    stReOpt.pvUser = &stRe;
    stRe.pstG = dm_gather_create(&stReOpt);
    TEST_CHECK(NULL != stRe.pstG);
    TEST_CHECK(DM_SUCCESS == dm_gather_push(stRe.pstG, 1u, "a", 1u));
    TEST_CHECK(DM_SUCCESS == dm_gather_push(stRe.pstG, 2u, "b", 1u));
    TEST_CHECK((2 == stRe.iCalls) && (4u == stRe.u32TotalItems));
    /* 交付完成后仍可继续正常 push（绝不卡死 DM_BUSY） */
    TEST_CHECK(DM_SUCCESS == dm_gather_push(stRe.pstG, 3u, "c", 1u));
    dm_gather_destroy(stRe.pstG);
  }

  dm_gather_destroy(pstWin);
  dm_gather_destroy(pstTo);
  dm_gather_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);

  memset(&stStat, 0, sizeof(stStat));
  dm_mem_tag_stat(DM_MEM_TAG_SERVICE_GATHER, &stStat);
  TEST_CHECK(0u == stStat.u64LiveBlocks);
  return;
}
#endif /* DM_ENABLE_GATHER */

/* ============================ custom allocator vs tag_init ============================ */
static int g_iCustomAllocs = 0;
static int g_iCustomFrees = 0;

static void *test_custom_malloc(size_t uSize)
{
  g_iCustomAllocs++;
  return malloc(uSize);
}

static void *test_custom_realloc(void *pvPtr, size_t uSize)
{
  if ((NULL == pvPtr) && (0u != uSize))
  {
    g_iCustomAllocs++;
  }
  else if ((NULL != pvPtr) && (0u == uSize))
  {
    g_iCustomFrees++;
  }
  return realloc(pvPtr, uSize);
}

static void *test_custom_calloc(size_t uCnt, size_t uSize)
{
  g_iCustomAllocs++;
  return calloc(uCnt, uSize);
}

static void test_custom_free(void *pvPtr)
{
  if (NULL != pvPtr)
  {
    g_iCustomFrees++;
  }
  free(pvPtr);
}

static void test_mem_replace_guard(void)
{
  dm_loop_st stLoop;
  void *pv = NULL;
  int iBefore = 0;

  TEST_CASE("mem: dm_replace_allocator is not overwritten by dm_mem_tag_init");
  g_iCustomAllocs = 0;
  g_iCustomFrees = 0;
  TEST_CHECK(DM_SUCCESS == dm_replace_allocator(test_custom_malloc, test_custom_realloc,
                                                test_custom_calloc, test_custom_free));
  /* 重复调用 dm_mem_tag_init 幂等，且绝不覆写已安装的自定义分配器 */
  dm_mem_tag_init();
  dm_mem_tag_init();

  pv = dm_malloc(64u);
  TEST_CHECK(NULL != pv && 1 == g_iCustomAllocs);
  dm_free(pv);
  TEST_CHECK(1 == g_iCustomFrees);

  /* 验证 libuv 侧同样保持走用户自定义分配器（dm_loop_init 必走 uv__calloc） */
  iBefore = g_iCustomAllocs;
  TEST_CHECK(0 == dm_loop_init(&stLoop));
  TEST_CHECK(g_iCustomAllocs > iBefore);
  TEST_CHECK(0 == dm_loop_close(&stLoop));
  TEST_CHECK(g_iCustomAllocs == g_iCustomFrees);
  return;
}

/* ============================ os_argv (跨平台 UTF-8 命令行) ============================ */
#define TEST_ARGV_UTF8_FLAG "--argv-utf8-echo"
/* UTF-8: 中文/"引号"测试 */
#define TEST_ARGV_UTF8_ZH                                                                          \
  "\xE4\xB8\xAD\xE6\x96\x87/\"\xE5\xBC\x95\xE5\x8F\xB7\"\xE6\xB5\x8B\xE8\xAF\x95"

typedef struct test_argv_child
{
  int iExited;
  int64 i64ExitStatus;
} test_argv_child_st;

static void test__argv_child_on_exit(dm_in dm_process_st *pstProc, dm_in int64 i64Status,
                                     dm_in int iTermSig)
{
  test_argv_child_st *pstCtx = (test_argv_child_st *)pstProc->data;
  (void)iTermSig;
  if (NULL != pstCtx)
  {
    pstCtx->iExited = 1;
    pstCtx->i64ExitStatus = i64Status;
  }
  dm_close((dm_handle_st *)pstProc, NULL);
  return;
}

static int test__argv_utf8_child_main(dm_in int iArgc, dm_in char **ppcArgv)
{
  int iOutArgc = 0;
  char **ppcOut = NULL;
  dm_mem_tag_stat_st stStat;
  int iOk = 1;

  if (DM_SUCCESS != dm_os_argv_utf8(iArgc, ppcArgv, &iOutArgc, &ppcOut))
  {
    return 2;
  }
  if ((5 != iOutArgc) || (NULL == ppcOut) || (NULL == ppcOut[0]) || (NULL != ppcOut[5]) ||
      (0 != strcmp(ppcOut[1], TEST_ARGV_UTF8_FLAG)) || (0 != strcmp(ppcOut[2], "")) ||
      (0 != strcmp(ppcOut[3], "hello world")) || (0 != strcmp(ppcOut[4], TEST_ARGV_UTF8_ZH)))
  {
    iOk = 0;
  }
  dm_os_argv_free(iOutArgc, ppcOut);

  memset(&stStat, 0, sizeof(stStat));
  dm_mem_tag_stat(DM_MEM_TAG_INFRA_OS, &stStat);
  if ((0u != stStat.u64LiveBytes) || (0u != stStat.u64LiveBlocks))
  {
    iOk = 0;
  }
  return (0 != iOk) ? 0 : 1;
}

static void test_os_argv_utf8(dm_in int iMainArgc, dm_in char **ppcMainArgv)
{
  int iOutArgc = 123;
  char **ppcOut = NULL;
  dm_mem_tag_stat_st stStat;
  char acSelf[1024] = {0};
  size_t uSelfLen = sizeof(acSelf);
  const char *pcTagName = NULL;

  TEST_CASE("os_argv: NULL/invalid checks, argc=0, UTF-8/space/quote child spawn, 0 SLUB leak");

  pcTagName = dm_mem_tag_get_name(DM_MEM_TAG_INFRA_OS);
  TEST_CHECK((NULL != pcTagName) && (0 == strcmp(pcTagName, "infra.os")));

  /* 1) 非法出参校验与安全空释放 */
  TEST_CHECK(DM_INVALID == dm_os_argv_utf8(0, NULL, NULL, &ppcOut));
  TEST_CHECK(DM_INVALID == dm_os_argv_utf8(0, NULL, &iOutArgc, NULL));
  dm_os_argv_free(0, NULL);
  dm_os_argv_free(4, NULL);

#if !defined(_WIN32)
  /* 2) POSIX 非法入参、argc=0、空串/空格/引号/中文深拷贝 */
  TEST_CHECK(DM_INVALID == dm_os_argv_utf8(-1, NULL, &iOutArgc, &ppcOut));
  TEST_CHECK((0 == iOutArgc) && (NULL == ppcOut));
  TEST_CHECK(DM_INVALID == dm_os_argv_utf8(2, NULL, &iOutArgc, &ppcOut));
  TEST_CHECK((0 == iOutArgc) && (NULL == ppcOut));

  TEST_CHECK(DM_SUCCESS == dm_os_argv_utf8(0, NULL, &iOutArgc, &ppcOut));
  TEST_CHECK((0 == iOutArgc) && (NULL != ppcOut) && (NULL == ppcOut[0]));
  dm_os_argv_free(iOutArgc, ppcOut);

  {
    char *apcFake[] = {"prog", "", "hello world", TEST_ARGV_UTF8_ZH, NULL};
    TEST_CHECK(DM_SUCCESS == dm_os_argv_utf8(5, apcFake, &iOutArgc, &ppcOut));
    TEST_CHECK((5 == iOutArgc) && (NULL != ppcOut) && (NULL == ppcOut[5]));
    if ((5 == iOutArgc) && (NULL != ppcOut))
    {
      TEST_CHECK((ppcOut[0] != apcFake[0]) && (0 == strcmp(ppcOut[0], "prog")));
      TEST_CHECK(0 == strcmp(ppcOut[1], ""));
      TEST_CHECK(0 == strcmp(ppcOut[2], "hello world"));
      TEST_CHECK(0 == strcmp(ppcOut[3], TEST_ARGV_UTF8_ZH));
      TEST_CHECK(0 == strcmp(ppcOut[4], ""));
    }
    dm_os_argv_free(iOutArgc, ppcOut);
  }
#endif

  /* 3) 当前进程实参（含 Win32 GetCommandLineW/CommandLineToArgvW 路径） */
  TEST_CHECK(DM_SUCCESS == dm_os_argv_utf8(iMainArgc, ppcMainArgv, &iOutArgc, &ppcOut));
  TEST_CHECK((iOutArgc >= 1) && (NULL != ppcOut) && (NULL != ppcOut[0]) &&
             (NULL == ppcOut[iOutArgc]));
  dm_os_argv_free(iOutArgc, ppcOut);

  /* 4) 真实子进程往返：验证三端（尤其 Win11 CommandLineToArgvW）空串/空格/引号/中文 UTF-8 实参 */
  TEST_CHECK(0 == dm_exepath(acSelf, &uSelfLen));
  {
    dm_loop_st stLoop;
    dm_process_st stProc;
    dm_process_options_st stOpt;
    test_argv_child_st stChild;
    char acFlag[] = TEST_ARGV_UTF8_FLAG;
    char acEmpty[] = "";
    char acSpace[] = "hello world";
    char acZh[] = TEST_ARGV_UTF8_ZH;
    char *apcArgs[] = {acSelf, acFlag, acEmpty, acSpace, acZh, NULL};

    memset(&stLoop, 0, sizeof(stLoop));
    memset(&stProc, 0, sizeof(stProc));
    memset(&stOpt, 0, sizeof(stOpt));
    memset(&stChild, 0, sizeof(stChild));
    TEST_CHECK(0 == dm_loop_init(&stLoop));
    stOpt.file = acSelf;
    stOpt.args = apcArgs;
    stOpt.exit_cb = test__argv_child_on_exit;
    stProc.data = &stChild;
    TEST_CHECK(0 == dm_spawn(&stLoop, &stProc, &stOpt));
    (void)dm_run(&stLoop, DM_RUN_DEFAULT);
    TEST_CHECK(0 == dm_loop_close(&stLoop));
    TEST_CHECK((1 == stChild.iExited) && (0 == stChild.i64ExitStatus));
  }

  /* 5) SLUB DM_MEM_TAG_INFRA_OS 0 泄漏断言 */
  memset(&stStat, 0, sizeof(stStat));
  dm_mem_tag_stat(DM_MEM_TAG_INFRA_OS, &stStat);
  TEST_CHECK((0u == stStat.u64LiveBytes) && (0u == stStat.u64LiveBlocks));
  TEST_CHECK(stStat.u64TotalAllocs > 0u);
  return;
}

static void test_version(void)
{
  TEST_CASE("version: dm_version_string() == 3.5.3 and DM_VERSION_HEX == 0x030503");
  TEST_CHECK(0 == strcmp(dm_version_string(), "3.5.3"));
  TEST_CHECK(0x030503u == dm_version());
  TEST_CHECK(0x030503u == dm_version_hex());
  return;
}

static void test__worker_loop_probe(void *pvArg)
{
  bool_t *pbInLoop = (bool_t *)pvArg;

  if (NULL != pbInLoop)
  {
    *pbInLoop = dm_in_loop();
  }
  return;
}

static void test_ext_neutral_contract(void)
{
  size_t uBefore = 0u;
  size_t uDuring = 0u;
  size_t uAfter = 0u;
  void *pvBuf = NULL;
  dm_thread_t stTid;
  bool_t bWorkerInLoop = DM_TRUE;

  TEST_CASE("ext_neutral_contract: loop/init affinity, ext errno/tag, dm_mem_leaked_bytes");
  TEST_CHECK(DM_FALSE == dm_in_init());
  dm_set_init_phase(DM_TRUE);
  TEST_CHECK(DM_TRUE == dm_in_init());
  dm_set_init_phase(DM_FALSE);
  TEST_CHECK(DM_FALSE == dm_in_init());

  dm_set_loop_thread();
  TEST_CHECK(DM_TRUE == dm_in_loop());
  memset(&stTid, 0, sizeof(stTid));
  TEST_CHECK(0 == dm_thread_create(&stTid, test__worker_loop_probe, &bWorkerInLoop));
  TEST_CHECK(0 == dm_thread_join(&stTid));
  TEST_CHECK(DM_FALSE == bWorkerInLoop);

  TEST_CHECK(0 == strcmp(dm_errno_str(DM_ERR_EXT_BASE), "extension error"));
  TEST_CHECK(0 == strcmp(dm_errno_str(DM_ERR_EXT_MIN), "extension error"));

  dm_mem_tag_name(DM_MEM_TAG_EXT_0, "ext.slot0");
  TEST_CHECK(0 == strcmp(dm_mem_tag_get_name(DM_MEM_TAG_EXT_0), "ext.slot0"));
  uBefore = dm_mem_leaked_bytes();
  pvBuf = dm_malloc_tag(128u, DM_MEM_TAG_EXT_0);
  TEST_CHECK(NULL != pvBuf);
  uDuring = dm_mem_leaked_bytes();
  TEST_CHECK(uDuring >= (uBefore + 128u));
  dm_free_tag(pvBuf);
  uAfter = dm_mem_leaked_bytes();
  TEST_CHECK(uAfter == uBefore);
  return;
}

typedef struct
{
  int iWorkerId;
  int iErrCount;
  const char *pcVerPtr;
} test__dm_race_ctx_st;

static void test__dm_race_worker(void *pvArg)
{
  test__dm_race_ctx_st *pstCtx = (test__dm_race_ctx_st *)pvArg;
  const char *pcFirst = NULL;
  int iIter = 0;

  if (NULL == pstCtx)
  {
    return;
  }
  pcFirst = dm_version_string();
  pstCtx->pcVerPtr = pcFirst;
  for (iIter = 0; iIter < 2000; iIter++)
  {
    const char *pcCur = dm_version_string();
    if ((pcCur != pcFirst) || (0 != strcmp(pcCur, DM_VERSION_STRING)))
    {
      pstCtx->iErrCount++;
    }
    if (0 == (pstCtx->iWorkerId % 2))
    {
      dm_set_loop_thread();
      dm_set_init_phase((0 == (iIter % 2)) ? DM_TRUE : DM_FALSE);
    }
    else
    {
      (void)dm_in_loop();
      (void)dm_in_init();
    }
  }
  return;
}

static void test_dm_thread_safety(void)
{
  enum
  {
    DM_RACE_THREADS = 4
  };
  dm_thread_t astTids[DM_RACE_THREADS];
  test__dm_race_ctx_st astCtx[DM_RACE_THREADS];
  const char *pcMainVer = NULL;
  int iIdx = 0;

  TEST_CASE("dm_thread_safety: concurrent dm_version_string, loop/init affinity");
  pcMainVer = dm_version_string();
  TEST_CHECK(0 == strcmp(pcMainVer, DM_VERSION_STRING));
  memset(astTids, 0, sizeof(astTids));
  memset(astCtx, 0, sizeof(astCtx));

  for (iIdx = 0; iIdx < DM_RACE_THREADS; iIdx++)
  {
    astCtx[iIdx].iWorkerId = iIdx;
    TEST_CHECK(0 == dm_thread_create(&astTids[iIdx], test__dm_race_worker, &astCtx[iIdx]));
  }
  for (iIdx = 0; iIdx < DM_RACE_THREADS; iIdx++)
  {
    TEST_CHECK(0 == dm_thread_join(&astTids[iIdx]));
    TEST_CHECK(0 == astCtx[iIdx].iErrCount);
    TEST_CHECK(pcMainVer == astCtx[iIdx].pcVerPtr);
  }

  dm_set_init_phase(DM_FALSE);
  dm_set_loop_thread();
  TEST_CHECK(DM_TRUE == dm_in_loop());
  TEST_CHECK(DM_FALSE == dm_in_init());
  return;
}

/* ============================ dm/diag.h ============================ */
#define TEST_DIAG_THREADS 8u
#define TEST_DIAG_ITERS 10000u

typedef struct test__diag_worker_ctx
{
  dm_barrier_t *pstBarrier;
  dm_diag_u64_st *pstCnt;
  dm_diag_u64_st *pstWarn;
  dm_diag_u64_st *pstAllowed;
} test__diag_worker_ctx_st;

static void test__diag_worker(void *pvArg)
{
  test__diag_worker_ctx_st *pstCtx = (test__diag_worker_ctx_st *)pvArg;
  uint32 u32I = 0u;

  (void)dm_barrier_wait(pstCtx->pstBarrier);
  if (DM_TRUE == dm_diag_warn_allow(pstCtx->pstWarn, 100000000ULL))
  {
    dm_diag_inc(pstCtx->pstAllowed);
  }
  for (u32I = 0u; u32I < TEST_DIAG_ITERS; u32I++)
  {
    dm_diag_inc(pstCtx->pstCnt);
  }
  return;
}

static void test_diag(void)
{
  dm_diag_u64_st stCnt = DM_DIAG_INIT;
  dm_diag_u64_st stWarn = DM_DIAG_INIT;
  dm_diag_u64_st stAllowed = DM_DIAG_INIT;
  dm_diag_u64_st stL3 = DM_DIAG_INIT;
  dm_diag_u64_st stFuture = DM_DIAG_INIT;
  dm_barrier_t stBarrier;
  dm_thread_t astThreads[TEST_DIAG_THREADS];
  test__diag_worker_ctx_st astCtx[TEST_DIAG_THREADS];
  uint32 u32I = 0u;
  uint64 u64Now = 0ULL;
  uint64 u64Until = 0ULL;
  uint64 u64Future = 0ULL;
  int iCancelCode = DM_CANCELLED;

  TEST_CASE("diag: lockless L1 counters, L2 CAS warn throttle, L3 auto-expire & DM_CANCELLED");
  TEST_CHECK(0 == strcmp(dm_errno_str(DM_CANCELLED), "operation cancelled"));
  TEST_CHECK((DM_ERRNO_BASE - 26) == iCancelCode);

  /* NULL 防护 */
  dm_diag_inc(NULL);
  dm_diag_add(NULL, 42ULL);
  dm_diag_store(NULL, 99ULL);
  TEST_CHECK(0ULL == dm_diag_load(NULL));
  TEST_CHECK(DM_FALSE == dm_diag_warn_allow(NULL, DM_DIAG_WARN_WIN_NS));
  dm_diag_l3_arm(NULL, 5u);
  TEST_CHECK(DM_FALSE == dm_diag_l3_enabled(NULL));

  /* L1 基础读写 */
  TEST_CHECK(0ULL == dm_diag_load(&stCnt));
  dm_diag_inc(&stCnt);
  dm_diag_add(&stCnt, 9ULL);
  TEST_CHECK(10ULL == dm_diag_load(&stCnt));
  dm_diag_store(&stCnt, 0ULL);
  TEST_CHECK(0ULL == dm_diag_load(&stCnt));

  /* 8 线程并发 L1 递增 + L2 同窗仅放行 1 次 */
  TEST_CHECK(0 == dm_barrier_init(&stBarrier, TEST_DIAG_THREADS));
  for (u32I = 0u; u32I < TEST_DIAG_THREADS; u32I++)
  {
    astCtx[u32I].pstBarrier = &stBarrier;
    astCtx[u32I].pstCnt = &stCnt;
    astCtx[u32I].pstWarn = &stWarn;
    astCtx[u32I].pstAllowed = &stAllowed;
    TEST_CHECK(0 == dm_thread_create(&astThreads[u32I], test__diag_worker, &astCtx[u32I]));
  }
  for (u32I = 0u; u32I < TEST_DIAG_THREADS; u32I++)
  {
    TEST_CHECK(0 == dm_thread_join(&astThreads[u32I]));
  }
  dm_barrier_destroy(&stBarrier);
  TEST_CHECK(((uint64)TEST_DIAG_THREADS * (uint64)TEST_DIAG_ITERS) == dm_diag_load(&stCnt));
  TEST_CHECK(1ULL == dm_diag_load(&stAllowed));

  /* L2 过窗再次放行 + 立即再次拒绝 */
  dm_sleep(120u);
  TEST_CHECK(DM_TRUE == dm_diag_warn_allow(&stWarn, 100000000ULL));
  TEST_CHECK(DM_FALSE == dm_diag_warn_allow(&stWarn, 100000000ULL));

  /* L2 并发倒序时间戳防护：pstLastNs 领先于当前采样时必须拒绝且不回滚覆盖 */
  u64Future = dm_hrtime() + (10ULL * 1000000000ULL);
  dm_diag_store(&stFuture, u64Future);
  TEST_CHECK(DM_FALSE == dm_diag_warn_allow(&stFuture, 1000000000ULL));
  TEST_CHECK(u64Future == dm_diag_load(&stFuture));

  /* L3 动态追踪：默认关闭、超限钳位 300s、0 秒立即关、1 秒自动过期 */
  TEST_CHECK(DM_FALSE == dm_diag_l3_enabled(&stL3));
  dm_diag_l3_arm(&stL3, 999u);
  TEST_CHECK(DM_TRUE == dm_diag_l3_enabled(&stL3));
  u64Now = dm_hrtime();
  u64Until = dm_diag_load(&stL3);
  TEST_CHECK((u64Until > u64Now) && ((u64Until - u64Now) <= (301ULL * 1000000000ULL)));
  dm_diag_l3_arm(&stL3, 0u);
  TEST_CHECK(DM_FALSE == dm_diag_l3_enabled(&stL3));
  dm_diag_l3_arm(&stL3, 1u);
  TEST_CHECK(DM_TRUE == dm_diag_l3_enabled(&stL3));
  dm_sleep(1100u);
  TEST_CHECK(DM_FALSE == dm_diag_l3_enabled(&stL3));
  return;
}

int main(int iArgc, char **ppcArgv)
{
  if ((iArgc >= 2) && (0 == strcmp(ppcArgv[1], TEST_ARGV_UTF8_FLAG)))
  {
    return test__argv_utf8_child_main(iArgc, ppcArgv);
  }
  setvbuf(stdout, NULL, _IONBF, 0);
  printf("==== dmlib tests ====\n");
  test_version();
  test_list();
  test_hash();
  test_mem();
  test_mem_zeroize();
  test_tlv();
  test_log();
#ifdef DM_ENABLE_GATHER
  test_gather();
#endif
  test_os_argv_utf8(iArgc, ppcArgv);
  test_ext_neutral_contract();
  test_dm_thread_safety();
  test_diag();
  test_mem_replace_guard();
  printf("==== %d passed, %d failed ====\n", g_iPass, g_iFail);
  return (g_iFail > 0) ? 1 : 0;
}
