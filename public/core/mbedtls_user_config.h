/**
 ******************************************************************************
 * @file    mbedtls_user_config.h
 * @brief   mbedTLS 3.6.8 LTS 构建期用户配置（通过 MBEDTLS_USER_CONFIG_FILE 注入）。
 *
 * 1. 关闭 MBEDTLS_SELF_TEST：消除内置自检代码体积及 TSan 下的全局静态初始化竞争；
 * 2. POSIX 平台启用 MBEDTLS_THREADING_C + MBEDTLS_THREADING_PTHREAD，保障
 *    PSA Crypto / 熵源 / 共享 ssl_config 在多线程场景（如 dm_plug_full 后台 IO
 *    线程与主循环并发）下的线程安全；
 * 3. 本文件仅由 mbedTLS 自身构建链包含，绝不对外暴露给业务公共头。
 ******************************************************************************
 */
#ifndef DM_MBEDTLS_USER_CONFIG_H
#define DM_MBEDTLS_USER_CONFIG_H

#undef MBEDTLS_SELF_TEST

/* 启用只读 ROM AES 查找表，跳过 aes_gen_tables() 运行期懒初始化，
 * 消除多线程并发首次 AES-GCM 加解密时写全局 round_constants/S-box 的数据竞争。 */
#define MBEDTLS_AES_ROM_TABLES

#ifndef _WIN32
#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_PTHREAD
#endif

#endif /* DM_MBEDTLS_USER_CONFIG_H */
