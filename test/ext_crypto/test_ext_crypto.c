/**
 ******************************************************************************
 * @file    test_ext_crypto.c
 * @brief   DM 可选扩展 dm_ext_crypto（DM_EXT_CRYPTO=ON）单元测试。
 *          覆盖 CSPRNG、HKDF-SHA256、AES-256-GCM、Ed25519、X25519、篡改擦零与 0 泄漏。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/mem.h>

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

static int test__hex_nibble(char c)
{
  if ((c >= '0') && (c <= '9'))
  {
    return c - '0';
  }
  if ((c >= 'a') && (c <= 'f'))
  {
    return 10 + (c - 'a');
  }
  if ((c >= 'A') && (c <= 'F'))
  {
    return 10 + (c - 'A');
  }
  return -1;
}

static size_t test__hex_decode(const char *pcHex, uint8 *pu8Out, size_t uCap)
{
  size_t uLen = strlen(pcHex);
  size_t uBytes = uLen / 2u;
  size_t uI = 0u;

  if ((0u != (uLen & 1u)) || (uBytes > uCap))
  {
    return 0u;
  }
  for (uI = 0u; uI < uBytes; uI++)
  {
    int iHi = test__hex_nibble(pcHex[uI * 2u]);
    int iLo = test__hex_nibble(pcHex[(uI * 2u) + 1u]);
    if ((iHi < 0) || (iLo < 0))
    {
      return 0u;
    }
    pu8Out[uI] = (uint8)(((uint32)iHi << 4u) | (uint32)iLo);
  }
  return uBytes;
}

#define TEST_AES_CONC_THREADS 8u
#define TEST_AES_CONC_ROUNDS 16u

typedef struct test_aes_conc_ctx
{
  dm_barrier_t *pstBarrier;
  uint32 u32Tid;
  int iFail;
} test_aes_conc_ctx_st;

static void test__crypto_aes_conc_worker(void *pvArg)
{
  static const uint8 s_au8ExpCt14[16] = {
      0xceu, 0xa7u, 0x40u, 0x3du, 0x4du, 0x60u, 0x6bu, 0x6eu,
      0x07u, 0x4eu, 0xc5u, 0xd3u, 0xbau, 0xf3u, 0x9du, 0x18u,
  };
  static const uint8 s_au8ExpTag14[16] = {
      0xd0u, 0xd1u, 0xc8u, 0xa7u, 0x99u, 0x99u, 0x6bu, 0xf0u,
      0x26u, 0x5bu, 0x98u, 0xb5u, 0xd4u, 0x8au, 0xb9u, 0x19u,
  };
  test_aes_conc_ctx_st *pstCtx = (test_aes_conc_ctx_st *)pvArg;
  uint8 au8Key[DM_CRYPTO_AES256_KEY_LEN];
  uint8 au8Nonce[DM_CRYPTO_GCM_NONCE_LEN];
  uint8 au8Aad[16];
  uint8 au8Plain[64];
  uint8 au8Cipher[64];
  uint8 au8Out[64];
  uint8 au8Tag[DM_CRYPTO_GCM_TAG_LEN];
  dm_crypto_gcm_opt_st stOpt;
  uint32 u32R = 0u;
  uint32 u32B = 0u;

  /* 8 线程屏障同步，确保并发命中进程内首次 AES-256-GCM 加解密路径 */
  (void)dm_barrier_wait(pstCtx->pstBarrier);

  /* 第 0 轮：校验 NIST SP 800-38D Case 14 确定性密文与认证标签 */
  memset(au8Key, 0, sizeof(au8Key));
  memset(au8Nonce, 0, sizeof(au8Nonce));
  memset(au8Plain, 0, sizeof(au8Plain));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pu8Key = au8Key;
  stOpt.pu8Nonce = au8Nonce;
  stOpt.pu8Input = au8Plain;
  stOpt.uInputLen = 16u;
  if ((DM_OK != dm_crypto_aes256_gcm_seal(&stOpt, au8Cipher, au8Tag)) ||
      (0 != memcmp(au8Cipher, s_au8ExpCt14, 16u)) || (0 != memcmp(au8Tag, s_au8ExpTag14, 16u)))
  {
    pstCtx->iFail++;
    return;
  }
  stOpt.pu8Input = au8Cipher;
  if ((DM_OK != dm_crypto_aes256_gcm_open(&stOpt, au8Tag, au8Out)) ||
      (0 != memcmp(au8Out, au8Plain, 16u)))
  {
    pstCtx->iFail++;
    return;
  }

  /* 后续多轮：每线程独立密钥/Nonce/AAD 并发加解密闭环 */
  for (u32R = 0u; u32R < TEST_AES_CONC_ROUNDS; u32R++)
  {
    for (u32B = 0u; u32B < sizeof(au8Key); u32B++)
    {
      au8Key[u32B] = (uint8)((pstCtx->u32Tid * 31u) + (u32R * 7u) + u32B);
    }
    for (u32B = 0u; u32B < sizeof(au8Nonce); u32B++)
    {
      au8Nonce[u32B] = (uint8)((pstCtx->u32Tid * 17u) + u32R + u32B);
    }
    for (u32B = 0u; u32B < sizeof(au8Aad); u32B++)
    {
      au8Aad[u32B] = (uint8)(0xA0u + pstCtx->u32Tid + u32B);
    }
    for (u32B = 0u; u32B < sizeof(au8Plain); u32B++)
    {
      au8Plain[u32B] = (uint8)((u32R * 13u) + u32B + pstCtx->u32Tid);
    }

    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.pu8Key = au8Key;
    stOpt.pu8Nonce = au8Nonce;
    stOpt.pu8Aad = au8Aad;
    stOpt.uAadLen = sizeof(au8Aad);
    stOpt.pu8Input = au8Plain;
    stOpt.uInputLen = sizeof(au8Plain);
    if (DM_OK != dm_crypto_aes256_gcm_seal(&stOpt, au8Cipher, au8Tag))
    {
      pstCtx->iFail++;
      break;
    }
    stOpt.pu8Input = au8Cipher;
    if ((DM_OK != dm_crypto_aes256_gcm_open(&stOpt, au8Tag, au8Out)) ||
        (0 != memcmp(au8Out, au8Plain, sizeof(au8Plain))))
    {
      pstCtx->iFail++;
      break;
    }
  }
  return;
}

static void test__crypto_aes_gcm_concurrent_first(void)
{
  dm_barrier_t stBarrier;
  dm_thread_t astThreads[TEST_AES_CONC_THREADS];
  test_aes_conc_ctx_st astCtx[TEST_AES_CONC_THREADS];
  uint32 u32I = 0u;

  TEST_CASE("DM-012: 8-thread barrier concurrent first AES-256-GCM seal/open");
  TEST_CHECK(0 == dm_barrier_init(&stBarrier, TEST_AES_CONC_THREADS));
  memset(astCtx, 0, sizeof(astCtx));
  for (u32I = 0u; u32I < TEST_AES_CONC_THREADS; u32I++)
  {
    astCtx[u32I].pstBarrier = &stBarrier;
    astCtx[u32I].u32Tid = u32I;
    TEST_CHECK(0 ==
               dm_thread_create(&astThreads[u32I], test__crypto_aes_conc_worker, &astCtx[u32I]));
  }
  for (u32I = 0u; u32I < TEST_AES_CONC_THREADS; u32I++)
  {
    TEST_CHECK(0 == dm_thread_join(&astThreads[u32I]));
    TEST_CHECK(0 == astCtx[u32I].iFail);
  }
  dm_barrier_destroy(&stBarrier);
  return;
}

static void test__crypto_hkdf_vectors(void)
{
  /* RFC 5869 Appendix A.1 */
  uint8 au8Ikm1[22];
  uint8 au8Salt1[13];
  uint8 au8Info1[10];
  uint8 au8Exp1[42];
  uint8 au8Out[42];
  dm_crypto_hkdf_opt_st stOpt;
  /* RFC 5869 Appendix A.3 */
  uint8 au8Exp3[42];

  TEST_CASE("TC-DM-012a: RFC 5869 HKDF-SHA256 vectors");
  TEST_CHECK(22u == test__hex_decode("0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b", au8Ikm1,
                                     sizeof(au8Ikm1)));
  TEST_CHECK(13u == test__hex_decode("000102030405060708090a0b0c", au8Salt1, sizeof(au8Salt1)));
  TEST_CHECK(10u == test__hex_decode("f0f1f2f3f4f5f6f7f8f9", au8Info1, sizeof(au8Info1)));
  TEST_CHECK(42u == test__hex_decode("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ec"
                                     "c4c5bf34007208d5b887185865",
                                     au8Exp1, sizeof(au8Exp1)));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pu8Ikm = au8Ikm1;
  stOpt.uIkmLen = sizeof(au8Ikm1);
  stOpt.pu8Salt = au8Salt1;
  stOpt.uSaltLen = sizeof(au8Salt1);
  stOpt.pu8Info = au8Info1;
  stOpt.uInfoLen = sizeof(au8Info1);
  TEST_CHECK(DM_OK == dm_crypto_hkdf_sha256(&stOpt, au8Out, sizeof(au8Out)));
  TEST_CHECK(DM_TRUE == dm_crypto_const_eq(au8Out, au8Exp1, sizeof(au8Exp1)));

  TEST_CHECK(42u == test__hex_decode("8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c"
                                     "738d2d9d201395faa4b61a96c8",
                                     au8Exp3, sizeof(au8Exp3)));
  stOpt.pu8Salt = NULL;
  stOpt.uSaltLen = 0u;
  stOpt.pu8Info = NULL;
  stOpt.uInfoLen = 0u;
  TEST_CHECK(DM_OK == dm_crypto_hkdf_sha256(&stOpt, au8Out, sizeof(au8Out)));
  TEST_CHECK(DM_TRUE == dm_crypto_const_eq(au8Out, au8Exp3, sizeof(au8Exp3)));

  TEST_CHECK(DM_RANGE == dm_crypto_hkdf_sha256(&stOpt, au8Out, 0u));
  TEST_CHECK(DM_RANGE == dm_crypto_hkdf_sha256(&stOpt, au8Out, DM_CRYPTO_HKDF_MAX_OUT + 1u));
  return;
}

static void test__crypto_aes_gcm_vectors(void)
{
  /* NIST SP 800-38D Test Case 14 & Test Case 16 */
  uint8 au8Key14[32];
  uint8 au8Iv14[12];
  uint8 au8Pt14[16];
  uint8 au8ExpCt14[16];
  uint8 au8ExpTag14[16];
  uint8 au8Ct[64];
  uint8 au8Pt[64];
  uint8 au8Tag[16];
  dm_crypto_gcm_opt_st stOpt;

  uint8 au8Key16[32];
  uint8 au8Iv16[12];
  uint8 au8Pt16[60];
  uint8 au8Aad16[20];
  uint8 au8ExpCt16[60];
  uint8 au8ExpTag16[16];

  TEST_CASE("TC-DM-012b: NIST SP 800-38D AES-256-GCM vectors");
  memset(au8Key14, 0, sizeof(au8Key14));
  memset(au8Iv14, 0, sizeof(au8Iv14));
  memset(au8Pt14, 0, sizeof(au8Pt14));
  TEST_CHECK(16u == test__hex_decode("cea7403d4d606b6e074ec5d3baf39d18", au8ExpCt14, 16u));
  TEST_CHECK(16u == test__hex_decode("d0d1c8a799996bf0265b98b5d48ab919", au8ExpTag14, 16u));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pu8Key = au8Key14;
  stOpt.pu8Nonce = au8Iv14;
  stOpt.pu8Input = au8Pt14;
  stOpt.uInputLen = sizeof(au8Pt14);
  TEST_CHECK(DM_OK == dm_crypto_aes256_gcm_seal(&stOpt, au8Ct, au8Tag));
  TEST_CHECK(0 == memcmp(au8Ct, au8ExpCt14, 16u));
  TEST_CHECK(0 == memcmp(au8Tag, au8ExpTag14, 16u));

  stOpt.pu8Input = au8Ct;
  TEST_CHECK(DM_OK == dm_crypto_aes256_gcm_open(&stOpt, au8Tag, au8Pt));
  TEST_CHECK(0 == memcmp(au8Pt, au8Pt14, 16u));

  /* Case 16 with AAD */
  TEST_CHECK(32u == test__hex_decode("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467"
                                     "308308",
                                     au8Key16, 32u));
  TEST_CHECK(12u == test__hex_decode("cafebabefacedbaddecaf888", au8Iv16, 12u));
  TEST_CHECK(60u == test__hex_decode("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a"
                                     "318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba63"
                                     "7b39",
                                     au8Pt16, 60u));
  TEST_CHECK(20u == test__hex_decode("feedfacedeadbeeffeedfacedeadbeefabaddad2", au8Aad16, 20u));
  TEST_CHECK(60u == test__hex_decode("522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd25"
                                     "55d1aa8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9"
                                     "f662",
                                     au8ExpCt16, 60u));
  TEST_CHECK(16u == test__hex_decode("76fc6ece0f4e1768cddf8853bb2d551b", au8ExpTag16, 16u));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pu8Key = au8Key16;
  stOpt.pu8Nonce = au8Iv16;
  stOpt.pu8Aad = au8Aad16;
  stOpt.uAadLen = sizeof(au8Aad16);
  stOpt.pu8Input = au8Pt16;
  stOpt.uInputLen = sizeof(au8Pt16);
  TEST_CHECK(DM_OK == dm_crypto_aes256_gcm_seal(&stOpt, au8Ct, au8Tag));
  TEST_CHECK(0 == memcmp(au8Ct, au8ExpCt16, 60u));
  TEST_CHECK(0 == memcmp(au8Tag, au8ExpTag16, 16u));

  /* 原地加解密验证 */
  memcpy(au8Pt, au8Pt16, 60u);
  stOpt.pu8Input = au8Pt;
  TEST_CHECK(DM_OK == dm_crypto_aes256_gcm_seal(&stOpt, au8Pt, au8Tag));
  TEST_CHECK(0 == memcmp(au8Pt, au8ExpCt16, 60u));
  TEST_CHECK(DM_OK == dm_crypto_aes256_gcm_open(&stOpt, au8Tag, au8Pt));
  TEST_CHECK(0 == memcmp(au8Pt, au8Pt16, 60u));
  return;
}

static void test__crypto_ed25519_x25519_vectors(void)
{
  /* RFC 8032 §7.1 Vector 1 & 2 & 3 (SHA-512 Ed25519，与 Go crypto/ed25519 100% 一致) */
  uint8 au8Priv[64];
  uint8 au8Pub[32];
  uint8 au8Sig[64];
  uint8 au8ExpSig[64];
  uint8 au8Msg2[1] = {0x72u};
  uint8 au8Msg3[2] = {0xafu, 0x82u};
  /* RFC 7748 §6.1 X25519 */
  uint8 au8APriv[32];
  uint8 au8APub[32];
  uint8 au8BPriv[32];
  uint8 au8BPub[32];
  uint8 au8ExpSec[32];
  uint8 au8Sec1[32];
  uint8 au8Sec2[32];

  TEST_CASE("TC-DM-012c: RFC 8032 Ed25519 & RFC 7748 X25519 vectors");
  /* Vector 1 (empty message) */
  TEST_CHECK(32u == test__hex_decode("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031c"
                                     "ae7f60",
                                     au8Priv, 32u));
  TEST_CHECK(32u == test__hex_decode("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f7"
                                     "07511a",
                                     au8Pub, 32u));
  memcpy(au8Priv + 32u, au8Pub, 32u);
  TEST_CHECK(64u == test__hex_decode("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522"
                                     "4901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe246551"
                                     "41438e7a100b",
                                     au8ExpSig, 64u));
  TEST_CHECK(DM_OK == dm_crypto_ed25519_sign(au8Priv, NULL, 0u, au8Sig));
  TEST_CHECK(0 == memcmp(au8Sig, au8ExpSig, 64u));
  TEST_CHECK(DM_OK == dm_crypto_ed25519_verify(au8Pub, NULL, 0u, au8ExpSig));

  /* Vector 2 (1-byte 0x72) */
  TEST_CHECK(32u == test__hex_decode("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4f"
                                     "b8a6fb",
                                     au8Priv, 32u));
  TEST_CHECK(32u == test__hex_decode("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12a"
                                     "f4660c",
                                     au8Pub, 32u));
  memcpy(au8Priv + 32u, au8Pub, 32u);
  TEST_CHECK(64u == test__hex_decode("92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223eb"
                                     "db69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d"
                                     "291612bb0c00",
                                     au8ExpSig, 64u));
  TEST_CHECK(DM_OK == dm_crypto_ed25519_sign(au8Priv, au8Msg2, 1u, au8Sig));
  TEST_CHECK(0 == memcmp(au8Sig, au8ExpSig, 64u));
  TEST_CHECK(DM_OK == dm_crypto_ed25519_verify(au8Pub, au8Msg2, 1u, au8ExpSig));

  /* Vector 3 (2-byte 0xaf82) */
  TEST_CHECK(32u == test__hex_decode("c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b"
                                     "4458f7",
                                     au8Priv, 32u));
  TEST_CHECK(32u == test__hex_decode("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548"
                                     "908025",
                                     au8Pub, 32u));
  memcpy(au8Priv + 32u, au8Pub, 32u);
  TEST_CHECK(64u == test__hex_decode("6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db"
                                     "5ac3ac18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027"
                                     "beceea1ec40a",
                                     au8ExpSig, 64u));
  TEST_CHECK(DM_OK == dm_crypto_ed25519_sign(au8Priv, au8Msg3, 2u, au8Sig));
  TEST_CHECK(0 == memcmp(au8Sig, au8ExpSig, 64u));
  TEST_CHECK(DM_OK == dm_crypto_ed25519_verify(au8Pub, au8Msg3, 2u, au8ExpSig));

  /* Ed25519 随机密钥对签验 + 篡改拒绝 */
  TEST_CHECK(DM_OK == dm_crypto_ed25519_keygen(au8Priv, au8Pub));
  TEST_CHECK(0 == memcmp(au8Priv + 32u, au8Pub, 32u));
  TEST_CHECK(DM_OK == dm_crypto_ed25519_sign(au8Priv, (const uint8 *)"hello", 5u, au8Sig));
  TEST_CHECK(DM_OK == dm_crypto_ed25519_verify(au8Pub, (const uint8 *)"hello", 5u, au8Sig));
  au8Sig[0] ^= 0x01u;
  TEST_CHECK(DM_CRYPTO_AUTH ==
             dm_crypto_ed25519_verify(au8Pub, (const uint8 *)"hello", 5u, au8Sig));

  /* RFC 7748 §6.1 X25519 */
  TEST_CHECK(32u == test__hex_decode("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51d"
                                     "b92c2a",
                                     au8APriv, 32u));
  TEST_CHECK(32u == test__hex_decode("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa"
                                     "9b4e6a",
                                     au8APub, 32u));
  TEST_CHECK(32u == test__hex_decode("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff"
                                     "88e0eb",
                                     au8BPriv, 32u));
  TEST_CHECK(32u == test__hex_decode("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f"
                                     "882b4f",
                                     au8BPub, 32u));
  TEST_CHECK(32u == test__hex_decode("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e"
                                     "161742",
                                     au8ExpSec, 32u));
  TEST_CHECK(DM_OK == dm_crypto_x25519_shared(au8APriv, au8BPub, au8Sec1));
  TEST_CHECK(DM_OK == dm_crypto_x25519_shared(au8BPriv, au8APub, au8Sec2));
  TEST_CHECK(0 == memcmp(au8Sec1, au8ExpSec, 32u));
  TEST_CHECK(0 == memcmp(au8Sec2, au8ExpSec, 32u));
  return;
}

static void test__crypto_tamper_weak_and_zero(void)
{
  uint8 au8Key[32];
  uint8 au8Nonce[12];
  uint8 au8Aad[12] = "context-aad";
  uint8 au8PlainIn[32] = "sensitive-payload-1234567890abc";
  uint8 au8Cipher[32];
  uint8 au8Out[32];
  uint8 au8Tag[16];
  uint8 au8Zero32[32];
  uint8 au8Priv[32];
  uint8 au8Pub[32];
  uint8 au8WeakOut[32];
  uint8 au8Rand1[32];
  uint8 au8Rand2[32];
  uint8 au8DiffFirst[4] = {1u, 2u, 3u, 4u};
  uint8 au8DiffLast[4] = {0u, 2u, 3u, 5u};
  uint8 au8Base4[4] = {0u, 2u, 3u, 4u};
  dm_crypto_gcm_opt_st stOpt;

  TEST_CASE("TC-DM-013 & TC-DM-014: GCM tamper, X25519 weak key, const_eq, zero & random");
  memset(au8Zero32, 0, sizeof(au8Zero32));
  TEST_CHECK(DM_OK == dm_crypto_random(au8Key, sizeof(au8Key)));
  TEST_CHECK(DM_OK == dm_crypto_random(au8Nonce, sizeof(au8Nonce)));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pu8Key = au8Key;
  stOpt.pu8Nonce = au8Nonce;
  stOpt.pu8Aad = au8Aad;
  stOpt.uAadLen = sizeof(au8Aad);
  stOpt.pu8Input = au8PlainIn;
  stOpt.uInputLen = sizeof(au8PlainIn);
  TEST_CHECK(DM_OK == dm_crypto_aes256_gcm_seal(&stOpt, au8Cipher, au8Tag));

  /* 1-bit 篡改密文：必返 DM_CRYPTO_AUTH 且输出明文缓冲全擦为 0x00 */
  au8Cipher[0] ^= 0x01u;
  memset(au8Out, 0xAA, sizeof(au8Out));
  stOpt.pu8Input = au8Cipher;
  TEST_CHECK(DM_CRYPTO_AUTH == dm_crypto_aes256_gcm_open(&stOpt, au8Tag, au8Out));
  TEST_CHECK(0 == memcmp(au8Out, au8Zero32, sizeof(au8Out)));
  au8Cipher[0] ^= 0x01u;

  /* 1-bit 篡改 AAD：必返 DM_CRYPTO_AUTH 且输出明文缓冲全擦为 0x00 */
  au8Aad[3] ^= 0x80u;
  memset(au8Out, 0xBB, sizeof(au8Out));
  TEST_CHECK(DM_CRYPTO_AUTH == dm_crypto_aes256_gcm_open(&stOpt, au8Tag, au8Out));
  TEST_CHECK(0 == memcmp(au8Out, au8Zero32, sizeof(au8Out)));
  au8Aad[3] ^= 0x80u;

  /* X25519 全 0 低阶点必返 DM_CRYPTO_WEAK_KEY 且输出全 0 */
  TEST_CHECK(DM_OK == dm_crypto_x25519_keygen(au8Priv, au8Pub));
  memset(au8WeakOut, 0xCC, sizeof(au8WeakOut));
  TEST_CHECK(DM_CRYPTO_WEAK_KEY == dm_crypto_x25519_shared(au8Priv, au8Zero32, au8WeakOut));
  TEST_CHECK(0 == memcmp(au8WeakOut, au8Zero32, sizeof(au8WeakOut)));

  /* dm_crypto_const_eq */
  TEST_CHECK(DM_TRUE == dm_crypto_const_eq(au8Base4, au8Base4, 4u));
  TEST_CHECK(DM_FALSE == dm_crypto_const_eq(au8Base4, au8DiffFirst, 4u));
  TEST_CHECK(DM_FALSE == dm_crypto_const_eq(au8Base4, au8DiffLast, 4u));
  TEST_CHECK(DM_FALSE == dm_crypto_const_eq(NULL, au8Base4, 4u));

  /* dm_crypto_zero & dm_crypto_random */
  memset(au8Out, 0x5A, sizeof(au8Out));
  dm_crypto_zero(au8Out, sizeof(au8Out));
  TEST_CHECK(0 == memcmp(au8Out, au8Zero32, sizeof(au8Out)));
  dm_crypto_zero(NULL, 16u);

  TEST_CHECK(DM_OK == dm_crypto_random(au8Rand1, sizeof(au8Rand1)));
  TEST_CHECK(DM_OK == dm_crypto_random(au8Rand2, sizeof(au8Rand2)));
  TEST_CHECK(DM_FALSE == dm_crypto_const_eq(au8Rand1, au8Rand2, sizeof(au8Rand1)));
  TEST_CHECK(DM_FALSE == dm_crypto_const_eq(au8Rand1, au8Zero32, sizeof(au8Rand1)));
  return;
}

/* ============================ RFC 8439 ChaCha20-Poly1305 ============================ */

#define TEST_CP_CONC_THREADS 8u
#define TEST_CP_CONC_ROUNDS 64u

typedef struct test_cp_conc_ctx
{
  dm_barrier_t *pstBarrier;
  uint32 u32Tid;
  int iFail;
} test_cp_conc_ctx_st;

static void test__crypto_cp_conc_worker(void *pvArg)
{
  test_cp_conc_ctx_st *pstCtx = (test_cp_conc_ctx_st *)pvArg;
  uint8 au8Key[DM_CRYPTO_CHACHAPOLY_KEY_LEN];
  uint8 au8Nonce[DM_CRYPTO_CHACHAPOLY_NONCE_LEN];
  uint8 au8Aad[16];
  uint8 au8Plain[96];
  uint8 au8Cipher[96];
  uint8 au8Dec[96];
  uint8 au8Tag[DM_CRYPTO_CHACHAPOLY_TAG_LEN];
  dm_crypto_chachapoly_opt_st stOpt;
  uint32 u32R = 0u;
  uint32 u32I = 0u;

  (void)dm_barrier_wait(pstCtx->pstBarrier);
  for (u32R = 0u; u32R < TEST_CP_CONC_ROUNDS; u32R++)
  {
    for (u32I = 0u; u32I < sizeof(au8Key); u32I++)
    {
      au8Key[u32I] = (uint8)((pstCtx->u32Tid * 17u) + u32R + u32I);
    }
    for (u32I = 0u; u32I < sizeof(au8Nonce); u32I++)
    {
      au8Nonce[u32I] = (uint8)((pstCtx->u32Tid * 31u) ^ (u32R + u32I));
    }
    for (u32I = 0u; u32I < sizeof(au8Aad); u32I++)
    {
      au8Aad[u32I] = (uint8)(u32I + u32R);
    }
    for (u32I = 0u; u32I < sizeof(au8Plain); u32I++)
    {
      au8Plain[u32I] = (uint8)((u32I * 3u) ^ pstCtx->u32Tid ^ u32R);
    }
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.pu8Key = au8Key;
    stOpt.pu8Nonce = au8Nonce;
    stOpt.pu8Aad = au8Aad;
    stOpt.uAadLen = sizeof(au8Aad);
    stOpt.pu8Input = au8Plain;
    stOpt.uInputLen = sizeof(au8Plain);
    if (DM_OK != dm_crypto_chacha20_poly1305_encrypt(&stOpt, au8Cipher, au8Tag))
    {
      pstCtx->iFail++;
      continue;
    }
    stOpt.pu8Input = au8Cipher;
    if ((DM_OK != dm_crypto_chacha20_poly1305_decrypt(&stOpt, au8Tag, au8Dec)) ||
        (0 != memcmp(au8Dec, au8Plain, sizeof(au8Plain))))
    {
      pstCtx->iFail++;
    }
  }
  return;
}

static void test__crypto_chacha20_poly1305(void)
{
  static const char s_acRfcPlain[] =
      "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
      "sunscreen would be it.";
  uint8 au8Key[DM_CRYPTO_CHACHAPOLY_KEY_LEN];
  uint8 au8Nonce[DM_CRYPTO_CHACHAPOLY_NONCE_LEN];
  uint8 au8Aad[12];
  uint8 au8ExpCt[114];
  uint8 au8ExpTag[DM_CRYPTO_CHACHAPOLY_TAG_LEN];
  uint8 au8Ct[114];
  uint8 au8Pt[114];
  uint8 au8Tag[DM_CRYPTO_CHACHAPOLY_TAG_LEN];
  uint8 au8Zero[114];
  uint8 au8InPlace[114];
  dm_crypto_chachapoly_opt_st stOpt;
  dm_barrier_t stBarrier;
  dm_thread_t astThreads[TEST_CP_CONC_THREADS];
  test_cp_conc_ctx_st astCtx[TEST_CP_CONC_THREADS];
  uint32 u32I = 0u;

  TEST_CASE("ChaCha20-Poly1305 (RFC 8439 §2.8.2): official vector, empty, in-place, tamper & 8T");
  memset(au8Zero, 0, sizeof(au8Zero));

  /* 1) RFC 8439 §2.8.2 官方向量 */
  TEST_CHECK(32u == test__hex_decode("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c"
                                     "9d9e9f",
                                     au8Key, sizeof(au8Key)));
  TEST_CHECK(12u == test__hex_decode("070000004041424344454647", au8Nonce, sizeof(au8Nonce)));
  TEST_CHECK(12u == test__hex_decode("50515253c0c1c2c3c4c5c6c7", au8Aad, sizeof(au8Aad)));
  TEST_CHECK(114u ==
             test__hex_decode("d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
                              "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
                              "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
                              "3ff4def08e4b7a9de576d26586cec64b6116",
                              au8ExpCt, sizeof(au8ExpCt)));
  TEST_CHECK(16u ==
             test__hex_decode("1ae10b594f09e26a7e902ecbd0600691", au8ExpTag, sizeof(au8ExpTag)));

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pu8Key = au8Key;
  stOpt.pu8Nonce = au8Nonce;
  stOpt.pu8Aad = au8Aad;
  stOpt.uAadLen = sizeof(au8Aad);
  stOpt.pu8Input = (const uint8 *)s_acRfcPlain;
  stOpt.uInputLen = 114u;
  TEST_CHECK(DM_OK == dm_crypto_chacha20_poly1305_encrypt(&stOpt, au8Ct, au8Tag));
  TEST_CHECK(0 == memcmp(au8Ct, au8ExpCt, 114u));
  TEST_CHECK(0 == memcmp(au8Tag, au8ExpTag, 16u));

  stOpt.pu8Input = au8Ct;
  TEST_CHECK(DM_OK == dm_crypto_chacha20_poly1305_decrypt(&stOpt, au8Tag, au8Pt));
  TEST_CHECK(0 == memcmp(au8Pt, s_acRfcPlain, 114u));

  /* 2) 原地加解密（pu8Input == pu8Cipher / pu8Plain） */
  memcpy(au8InPlace, s_acRfcPlain, 114u);
  stOpt.pu8Input = au8InPlace;
  TEST_CHECK(DM_OK == dm_crypto_chacha20_poly1305_encrypt(&stOpt, au8InPlace, au8Tag));
  TEST_CHECK(0 == memcmp(au8InPlace, au8ExpCt, 114u));
  TEST_CHECK(0 == memcmp(au8Tag, au8ExpTag, 16u));
  TEST_CHECK(DM_OK == dm_crypto_chacha20_poly1305_decrypt(&stOpt, au8Tag, au8InPlace));
  TEST_CHECK(0 == memcmp(au8InPlace, s_acRfcPlain, 114u));

  /* 3) 空明文 + 非空 AAD；空明文 + 空 AAD */
  stOpt.pu8Input = NULL;
  stOpt.uInputLen = 0u;
  stOpt.pu8Aad = au8Aad;
  stOpt.uAadLen = sizeof(au8Aad);
  TEST_CHECK(DM_OK == dm_crypto_chacha20_poly1305_encrypt(&stOpt, NULL, au8Tag));
  TEST_CHECK(DM_OK == dm_crypto_chacha20_poly1305_decrypt(&stOpt, au8Tag, NULL));

  stOpt.pu8Aad = NULL;
  stOpt.uAadLen = 0u;
  TEST_CHECK(DM_OK == dm_crypto_chacha20_poly1305_encrypt(&stOpt, NULL, au8Tag));
  TEST_CHECK(DM_OK == dm_crypto_chacha20_poly1305_decrypt(&stOpt, au8Tag, NULL));

  /* 4) 篡改密文 / 篡改 AAD / 篡改 tag 均返 DM_CRYPTO_AUTH 且 pu8Plain 擦零 */
  stOpt.pu8Aad = au8Aad;
  stOpt.uAadLen = sizeof(au8Aad);
  stOpt.pu8Input = au8Ct;
  stOpt.uInputLen = 114u;
  memcpy(au8Tag, au8ExpTag, 16u);

  au8Ct[0] ^= 0x01u;
  memset(au8Pt, 0xAA, sizeof(au8Pt));
  TEST_CHECK(DM_CRYPTO_AUTH == dm_crypto_chacha20_poly1305_decrypt(&stOpt, au8Tag, au8Pt));
  TEST_CHECK(0 == memcmp(au8Pt, au8Zero, sizeof(au8Pt)));
  au8Ct[0] ^= 0x01u;

  au8Aad[5] ^= 0x40u;
  memset(au8Pt, 0xBB, sizeof(au8Pt));
  TEST_CHECK(DM_CRYPTO_AUTH == dm_crypto_chacha20_poly1305_decrypt(&stOpt, au8Tag, au8Pt));
  TEST_CHECK(0 == memcmp(au8Pt, au8Zero, sizeof(au8Pt)));
  au8Aad[5] ^= 0x40u;

  au8Tag[15] ^= 0x80u;
  memset(au8Pt, 0xCC, sizeof(au8Pt));
  TEST_CHECK(DM_CRYPTO_AUTH == dm_crypto_chacha20_poly1305_decrypt(&stOpt, au8Tag, au8Pt));
  TEST_CHECK(0 == memcmp(au8Pt, au8Zero, sizeof(au8Pt)));
  au8Tag[15] ^= 0x80u;

  /* 5) 非法参数与长度超限 */
  TEST_CHECK(DM_INVALID == dm_crypto_chacha20_poly1305_encrypt(NULL, au8Ct, au8Tag));
  TEST_CHECK(DM_INVALID == dm_crypto_chacha20_poly1305_decrypt(NULL, au8Tag, au8Pt));
  TEST_CHECK(DM_INVALID == dm_crypto_chacha20_poly1305_encrypt(&stOpt, au8Ct, NULL));
  stOpt.pu8Aad = NULL;
  stOpt.uAadLen = 4u;
  TEST_CHECK(DM_INVALID == dm_crypto_chacha20_poly1305_encrypt(&stOpt, au8Ct, au8Tag));
  stOpt.uAadLen = 0u;
  stOpt.pu8Input = NULL;
  stOpt.uInputLen = 8u;
  TEST_CHECK(DM_INVALID == dm_crypto_chacha20_poly1305_encrypt(&stOpt, au8Ct, au8Tag));
  stOpt.pu8Input = au8Ct;
  TEST_CHECK(DM_INVALID == dm_crypto_chacha20_poly1305_decrypt(&stOpt, au8Tag, NULL));
#if SIZE_MAX > 0xFFFFFFFFu
  stOpt.uInputLen = (size_t)0x0000004000000000ull;
  TEST_CHECK(DM_RANGE == dm_crypto_chacha20_poly1305_encrypt(&stOpt, au8Ct, au8Tag));
  TEST_CHECK(DM_RANGE == dm_crypto_chacha20_poly1305_decrypt(&stOpt, au8Tag, au8Pt));
#endif

  /* 6) 8 线程并发加解密无竞态 */
  TEST_CHECK(0 == dm_barrier_init(&stBarrier, TEST_CP_CONC_THREADS));
  memset(astCtx, 0, sizeof(astCtx));
  for (u32I = 0u; u32I < TEST_CP_CONC_THREADS; u32I++)
  {
    astCtx[u32I].pstBarrier = &stBarrier;
    astCtx[u32I].u32Tid = u32I;
    TEST_CHECK(0 ==
               dm_thread_create(&astThreads[u32I], test__crypto_cp_conc_worker, &astCtx[u32I]));
  }
  for (u32I = 0u; u32I < TEST_CP_CONC_THREADS; u32I++)
  {
    (void)dm_thread_join(&astThreads[u32I]);
    TEST_CHECK(0 == astCtx[u32I].iFail);
  }
  dm_barrier_destroy(&stBarrier);
  return;
}

int main(void)
{
  const char *pcTagName = NULL;

  dm_mem_tag_init();
  /* 必须最先运行，确保 8 线程并发命中进程内首次 AES 加解密 */
  test__crypto_aes_gcm_concurrent_first();
  test__crypto_hkdf_vectors();
  test__crypto_aes_gcm_vectors();
  test__crypto_ed25519_x25519_vectors();
  test__crypto_tamper_weak_and_zero();
  test__crypto_chacha20_poly1305();

  pcTagName = dm_mem_tag_get_name(DM_MEM_TAG_EXT_4);
  TEST_CHECK((NULL != pcTagName) && (0 == strcmp(pcTagName, "ext.crypto")));
  TEST_CHECK(0u == dm_mem_leaked_bytes());
  TEST_CHECK(0u == dm_mem_bad_free_count());
  printf("==== test_ext_crypto: %d passed, %d failed ====\n", g_iPass, g_iFail);
  return (0 == g_iFail) ? 0 : 1;
}
