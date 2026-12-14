# DM 扩展 json (DM_EXT_JSON)：yyjson + SLUB + 1MB 限额 + RFC 6901 + 敏感擦零单测。
dm_add_test(ext_json test_ext_json test_ext_json.c)
target_link_libraries(test_ext_json PRIVATE dm_ext_json)
dm_enable_strict_warnings(test_ext_json)
