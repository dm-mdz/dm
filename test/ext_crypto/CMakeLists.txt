# DM 扩展 crypto (DM_EXT_CRYPTO)：CSPRNG / HKDF / AES-256-GCM / Ed25519 / X25519 单测。
dm_add_test(ext_crypto test_ext_crypto test_ext_crypto.c)
target_link_libraries(test_ext_crypto PRIVATE dm_ext_crypto)
dm_enable_strict_warnings(test_ext_crypto)
