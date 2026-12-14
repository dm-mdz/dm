# DM 扩展 db_sqlite (DM_EXT_SQLITE)：WAL / FK / FTS5 / 串行线程 / 背压 / 迁移 / 热备单测。
dm_add_test(ext_sqlite test_ext_sqlite test_ext_sqlite.c)
target_link_libraries(test_ext_sqlite PRIVATE dm_ext_sqlite)
dm_enable_strict_warnings(test_ext_sqlite)
