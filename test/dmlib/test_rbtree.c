/**
 ******************************************************************************
 * @file    test_rbtree.c
 * @author  MDZ
 * @version 0.1.0
 * @brief   DM v3.4.1 Layer-2 侵入式红黑树全量单测（五性质严格校验 + 大规模乱序插删 + 0 堆分配）。
 ******************************************************************************
 */

#include <dm/rbtree.h>
#include <dm.h>
#include <dm/mem.h>

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

typedef struct test_rb_item
{
  int iKey;
  int iVal;
  dm_rb_node_st stNode;
} test_rb_item_st;

static uint64 test__mem_total_allocs(void)
{
  uint64 u64Sum = 0u;
  int iTag = 0;

  for (iTag = 0; iTag < DM_MEM_TAG_COUNT; iTag++)
  {
    dm_mem_tag_stat_st stStat;
    dm_mem_tag_stat(iTag, &stStat);
    u64Sum += stStat.u64TotalAllocs;
  }
  return u64Sum;
}

static bool_t test__rb_insert(dm_io dm_rb_root_st *pstRoot, dm_io test_rb_item_st *pstItem)
{
  dm_rb_node_st **ppstLink = &pstRoot->pstNode;
  dm_rb_node_st *pstParent = NULL;

  while (NULL != *ppstLink)
  {
    test_rb_item_st *pstCur = DM_RB_ENTRY(*ppstLink, test_rb_item_st, stNode);
    pstParent = *ppstLink;
    if (pstItem->iKey < pstCur->iKey)
    {
      ppstLink = &(*ppstLink)->pstLeft;
    }
    else if (pstItem->iKey > pstCur->iKey)
    {
      ppstLink = &(*ppstLink)->pstRight;
    }
    else
    {
      return DM_FALSE;
    }
  }
  dm_rb_link_node(&pstItem->stNode, pstParent, ppstLink);
  dm_rb_insert_color(&pstItem->stNode, pstRoot);
  return DM_TRUE;
}

static test_rb_item_st *test__rb_find(dm_in const dm_rb_root_st *pstRoot, dm_in int iKey)
{
  dm_rb_node_st *pstCur = pstRoot->pstNode;

  while (NULL != pstCur)
  {
    test_rb_item_st *pstItem = DM_RB_ENTRY(pstCur, test_rb_item_st, stNode);
    if (iKey < pstItem->iKey)
    {
      pstCur = pstCur->pstLeft;
    }
    else if (iKey > pstItem->iKey)
    {
      pstCur = pstCur->pstRight;
    }
    else
    {
      return pstItem;
    }
  }
  return NULL;
}

/* 严格红黑树五性质校验器：
 *   1. 根节点必须为黑；
 *   2. 父指针双向一致且颜色位合法；
 *   3. 无红红相邻（红节点的子节点必黑）；
 *   4. 任意根到 NIL 叶路径黑高完全一致；
 *   5. 严格 BST 键序且节点总数精确匹配。 */
static int test__rb_verify_subtree(dm_in const dm_rb_node_st *pstNode,
                                   dm_in const dm_rb_node_st *pstExpectedParent, dm_in int iMinKey,
                                   dm_in int iMaxKey, dm_io size_t *puCount)
{
  const dm_rb_node_st *pstParent = NULL;
  uintptr_t uColor = 0u;
  const test_rb_item_st *pstItem = NULL;
  int iLeftBh = 0;
  int iRightBh = 0;

  if (NULL == pstNode)
  {
    return 1; /* NIL 叶计为 1 黑节点 */
  }
  pstParent = (const dm_rb_node_st *)(pstNode->uParentColor & (~(uintptr_t)1u));
  uColor = pstNode->uParentColor & (uintptr_t)1u;
  if (pstParent != pstExpectedParent)
  {
    return -1;
  }

  pstItem = DM_RB_ENTRY(pstNode, test_rb_item_st, stNode);
  if ((pstItem->iKey <= iMinKey) || (pstItem->iKey >= iMaxKey))
  {
    return -2;
  }

  if (0u == uColor) /* RED */
  {
    if ((NULL != pstNode->pstLeft) && (0u == (pstNode->pstLeft->uParentColor & (uintptr_t)1u)))
    {
      return -3;
    }
    if ((NULL != pstNode->pstRight) && (0u == (pstNode->pstRight->uParentColor & (uintptr_t)1u)))
    {
      return -4;
    }
  }

  (*puCount)++;
  iLeftBh = test__rb_verify_subtree(pstNode->pstLeft, pstNode, iMinKey, pstItem->iKey, puCount);
  if (iLeftBh < 0)
  {
    return iLeftBh;
  }
  iRightBh = test__rb_verify_subtree(pstNode->pstRight, pstNode, pstItem->iKey, iMaxKey, puCount);
  if (iRightBh < 0)
  {
    return iRightBh;
  }
  if (iLeftBh != iRightBh)
  {
    return -5;
  }
  return iLeftBh + ((1u == uColor) ? 1 : 0);
}

static bool_t verify_rb_invariants(dm_in const dm_rb_root_st *pstRoot, dm_in size_t uExpectedCount)
{
  size_t uActual = 0u;
  int iBh = 0;

  if (NULL == pstRoot->pstNode)
  {
    return (0u == uExpectedCount) ? DM_TRUE : DM_FALSE;
  }
  if (0u == (pstRoot->pstNode->uParentColor & (uintptr_t)1u))
  {
    return DM_FALSE; /* 根必须为黑 */
  }
  iBh = test__rb_verify_subtree(pstRoot->pstNode, NULL, INT_MIN, INT_MAX, &uActual);
  if ((iBh < 0) || (uActual != uExpectedCount))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void test_basic_edge_and_null_safety(void)
{
  dm_rb_root_st stRoot = DM_RB_ROOT_INIT;
  test_rb_item_st stA;
  test_rb_item_st stB;
  test_rb_item_st stNewA;
  dm_rb_node_st *pstN = NULL;
  size_t uNodeSz = sizeof(dm_rb_node_st);

  TEST_CASE("rbtree: layout(24B on 64-bit), empty/single/pair, replace_node & NULL safety");
  TEST_CHECK(uNodeSz == (3u * sizeof(void *)));
  TEST_CHECK(DM_RB_EMPTY_ROOT(&stRoot));
  TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, 0u));

  /* 空指针与空树安全 */
  TEST_CHECK(NULL == dm_rb_first(NULL));
  TEST_CHECK(NULL == dm_rb_last(NULL));
  TEST_CHECK(NULL == dm_rb_first(&stRoot));
  TEST_CHECK(NULL == dm_rb_last(&stRoot));
  TEST_CHECK(NULL == dm_rb_next(NULL));
  TEST_CHECK(NULL == dm_rb_prev(NULL));
  dm_rb_link_node(NULL, NULL, NULL);
  dm_rb_insert_color(NULL, &stRoot);
  dm_rb_insert_color(&stA.stNode, NULL);
  dm_rb_erase(NULL, &stRoot);
  dm_rb_erase(&stA.stNode, NULL);
  dm_rb_replace_node(NULL, &stNewA.stNode, &stRoot);
  dm_rb_replace_node(&stA.stNode, NULL, &stRoot);
  dm_rb_replace_node(&stA.stNode, &stNewA.stNode, NULL);

  /* CLEAR / EMPTY 节点防御 */
  memset(&stA, 0, sizeof(stA));
  DM_RB_CLEAR_NODE(&stA.stNode);
  TEST_CHECK(DM_RB_EMPTY_NODE(&stA.stNode));
  TEST_CHECK(NULL == dm_rb_next(&stA.stNode));
  TEST_CHECK(NULL == dm_rb_prev(&stA.stNode));
  dm_rb_erase(&stA.stNode, &stRoot); /* 空闲节点防误删 */

  /* 单节点插入/遍历/替换/删除 */
  stA.iKey = 10;
  stA.iVal = 100;
  TEST_CHECK(DM_TRUE == test__rb_insert(&stRoot, &stA));
  TEST_CHECK(!DM_RB_EMPTY_ROOT(&stRoot));
  TEST_CHECK(!DM_RB_EMPTY_NODE(&stA.stNode));
  TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, 1u));
  TEST_CHECK(&stA.stNode == dm_rb_first(&stRoot));
  TEST_CHECK(&stA.stNode == dm_rb_last(&stRoot));
  TEST_CHECK(NULL == dm_rb_next(&stA.stNode));
  TEST_CHECK(NULL == dm_rb_prev(&stA.stNode));

  /* 双节点 */
  memset(&stB, 0, sizeof(stB));
  stB.iKey = 20;
  stB.iVal = 200;
  TEST_CHECK(DM_TRUE == test__rb_insert(&stRoot, &stB));
  TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, 2u));
  TEST_CHECK(&stA.stNode == dm_rb_first(&stRoot));
  TEST_CHECK(&stB.stNode == dm_rb_last(&stRoot));
  TEST_CHECK(&stB.stNode == dm_rb_next(&stA.stNode));
  TEST_CHECK(&stA.stNode == dm_rb_prev(&stB.stNode));

  /* 原地替换（含自替换幂等 + 替换后指针/父子一致） */
  memset(&stNewA, 0, sizeof(stNewA));
  stNewA.iKey = 10;
  stNewA.iVal = 999;
  dm_rb_replace_node(&stA.stNode, &stA.stNode, &stRoot);
  dm_rb_replace_node(&stA.stNode, &stNewA.stNode, &stRoot);
  DM_RB_CLEAR_NODE(&stA.stNode);
  TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, 2u));
  pstN = dm_rb_first(&stRoot);
  TEST_CHECK((&stNewA.stNode == pstN) && (999 == DM_RB_ENTRY(pstN, test_rb_item_st, stNode)->iVal));
  TEST_CHECK(&stB.stNode == dm_rb_next(&stNewA.stNode));
  TEST_CHECK(&stNewA.stNode == dm_rb_prev(&stB.stNode));

  dm_rb_erase(&stNewA.stNode, &stRoot);
  DM_RB_CLEAR_NODE(&stNewA.stNode);
  TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, 1u));
  dm_rb_erase(&stB.stNode, &stRoot);
  DM_RB_CLEAR_NODE(&stB.stNode);
  TEST_CHECK(DM_RB_EMPTY_ROOT(&stRoot));
  TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, 0u));
  return;
}

static void test_ordered_5k_and_traversal(void)
{
  static test_rb_item_st s_astItems[5000];
  dm_rb_root_st stRoot = DM_RB_ROOT_INIT;
  dm_rb_node_st *pstNode = NULL;
  uint64 u64Allocs0 = 0u;
  uint64 u64Allocs1 = 0u;
  int i = 0;
  int iExpect = 0;

  TEST_CASE("rbtree: 5,000 ascending inserts, fwd/rev traversal, descending erases & 0 heap");
  u64Allocs0 = test__mem_total_allocs();

  for (i = 0; i < 5000; i++)
  {
    s_astItems[i].iKey = i;
    s_astItems[i].iVal = i * 7;
    TEST_CHECK(DM_TRUE == test__rb_insert(&stRoot, &s_astItems[i]));
    if ((i < 64) || (0 == (i % 500)))
    {
      TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, (size_t)(i + 1)));
    }
  }
  TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, 5000u));

  /* 正向遍历 dm_rb_first + dm_rb_next */
  iExpect = 0;
  for (pstNode = dm_rb_first(&stRoot); NULL != pstNode; pstNode = dm_rb_next(pstNode))
  {
    test_rb_item_st *pstItem = DM_RB_ENTRY(pstNode, test_rb_item_st, stNode);
    if ((pstItem->iKey != iExpect) || (pstItem->iVal != (iExpect * 7)))
    {
      break;
    }
    iExpect++;
  }
  TEST_CHECK(5000 == iExpect);

  /* 反向遍历 dm_rb_last + dm_rb_prev */
  iExpect = 4999;
  for (pstNode = dm_rb_last(&stRoot); NULL != pstNode; pstNode = dm_rb_prev(pstNode))
  {
    test_rb_item_st *pstItem = DM_RB_ENTRY(pstNode, test_rb_item_st, stNode);
    if (pstItem->iKey != iExpect)
    {
      break;
    }
    iExpect--;
  }
  TEST_CHECK(-1 == iExpect);

  /* 递减删除 5,000 节点并周期复验五性质 */
  for (i = 4999; i >= 0; i--)
  {
    dm_rb_erase(&s_astItems[i].stNode, &stRoot);
    DM_RB_CLEAR_NODE(&s_astItems[i].stNode);
    if ((i < 64) || (0 == (i % 500)))
    {
      TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, (size_t)i));
    }
  }
  TEST_CHECK(DM_RB_EMPTY_ROOT(&stRoot));

  u64Allocs1 = test__mem_total_allocs();
  TEST_CHECK(u64Allocs0 == u64Allocs1); /* 全程 0 次堆分配 */
  return;
}

static uint32 test__xorshift32(dm_io uint32 *pu32State)
{
  uint32 uX = *pu32State;
  uX ^= (uX << 13u);
  uX ^= (uX >> 17u);
  uX ^= (uX << 5u);
  *pu32State = uX;
  return uX;
}

static void test_random_10k_stress(void)
{
  static test_rb_item_st s_astItems[10000];
  static test_rb_item_st s_astReplace[64];
  static int s_aiOrder[10000];
  dm_rb_root_st stRoot = DM_RB_ROOT_INIT;
  uint32 u32Rng = 0xD44D2026u;
  uint64 u64Allocs0 = 0u;
  uint64 u64Allocs1 = 0u;
  int i = 0;

  TEST_CASE("rbtree: 10,000 random shuffled insert/find/replace/erase stress + 0 heap");
  for (i = 0; i < 10000; i++)
  {
    s_aiOrder[i] = i;
  }
  for (i = 9999; i > 0; i--)
  {
    int iJ = (int)(test__xorshift32(&u32Rng) % (uint32)(i + 1));
    int iTmp = s_aiOrder[i];
    s_aiOrder[i] = s_aiOrder[iJ];
    s_aiOrder[iJ] = iTmp;
  }

  u64Allocs0 = test__mem_total_allocs();

  /* 随机乱序插入 10,000 节点 */
  for (i = 0; i < 10000; i++)
  {
    int iKey = s_aiOrder[i];
    s_astItems[iKey].iKey = iKey;
    s_astItems[iKey].iVal = iKey ^ 0x5A5A;
    TEST_CHECK(DM_TRUE == test__rb_insert(&stRoot, &s_astItems[iKey]));
    if (0 == ((i + 1) % 1000))
    {
      TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, (size_t)(i + 1)));
    }
  }
  TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, 10000u));

  /* 全量查找校验 */
  {
    int iFoundOk = 1;
    for (i = 0; i < 10000; i++)
    {
      test_rb_item_st *pstHit = test__rb_find(&stRoot, i);
      if ((NULL == pstHit) || (pstHit->iVal != (i ^ 0x5A5A)))
      {
        iFoundOk = 0;
        break;
      }
    }
    TEST_CHECK(1 == iFoundOk);
  }

  /* 替换 64 个分散节点（覆盖根、左/右子树、叶节点） */
  for (i = 0; i < 64; i++)
  {
    int iKey = i * 150;
    s_astReplace[i].iKey = iKey;
    s_astReplace[i].iVal = -iKey - 1;
    dm_rb_replace_node(&s_astItems[iKey].stNode, &s_astReplace[i].stNode, &stRoot);
    DM_RB_CLEAR_NODE(&s_astItems[iKey].stNode);
  }
  TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, 10000u));
  for (i = 0; i < 64; i++)
  {
    int iKey = i * 150;
    test_rb_item_st *pstHit = test__rb_find(&stRoot, iKey);
    TEST_CHECK((&s_astReplace[i] == pstHit) && (pstHit->iVal == (-iKey - 1)));
  }

  /* 重新洗牌并乱序删除全部 10,000 节点 */
  for (i = 9999; i > 0; i--)
  {
    int iJ = (int)(test__xorshift32(&u32Rng) % (uint32)(i + 1));
    int iTmp = s_aiOrder[i];
    s_aiOrder[i] = s_aiOrder[iJ];
    s_aiOrder[iJ] = iTmp;
  }
  for (i = 0; i < 10000; i++)
  {
    int iKey = s_aiOrder[i];
    test_rb_item_st *pstHit = test__rb_find(&stRoot, iKey);
    TEST_CHECK(NULL != pstHit);
    if (NULL != pstHit)
    {
      dm_rb_erase(&pstHit->stNode, &stRoot);
      DM_RB_CLEAR_NODE(&pstHit->stNode);
    }
    if ((i >= 9950) || (0 == ((i + 1) % 1000)))
    {
      TEST_CHECK(DM_TRUE == verify_rb_invariants(&stRoot, (size_t)(9999 - i)));
    }
  }
  TEST_CHECK(DM_RB_EMPTY_ROOT(&stRoot));

  u64Allocs1 = test__mem_total_allocs();
  TEST_CHECK(u64Allocs0 == u64Allocs1); /* 全程 0 次堆分配 */
  return;
}

int main(void)
{
  size_t uMemBase = 0u;
  uint64 u64BadBase = 0u;

  setvbuf(stdout, NULL, _IONBF, 0);
  printf("==== DM v3.4.1 Layer-2 intrusive rbtree tests ====\n");

  dm_mem_tag_init();
  uMemBase = dm_mem_tag_count();
  u64BadBase = dm_mem_bad_free_count();

  test_basic_edge_and_null_safety();
  test_ordered_5k_and_traversal();
  test_random_10k_stress();

  TEST_CHECK(uMemBase == dm_mem_tag_count());
  TEST_CHECK(u64BadBase == dm_mem_bad_free_count());

  printf("==== %d passed, %d failed ====\n", g_iPass, g_iFail);
  return (0 == g_iFail) ? 0 : 1;
}
