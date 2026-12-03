# dm 基础设施测试:list / hash / mem / tlv / log。
dm_add_test(dmlib test_dmlib test_dmlib.c)
target_link_libraries(test_dmlib PRIVATE dm_static)
dm_enable_strict_warnings(test_dmlib)
