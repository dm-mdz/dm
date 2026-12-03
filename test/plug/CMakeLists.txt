# dm_plug 双方案测试（方案 A 纯 libc 协议机 + 方案 B 四协议与双线程端到端）。
dm_add_test(plug test_plug test_plug.c)
target_link_libraries(test_plug PRIVATE dm_plug_full_static dm_static)
if(DM_ENABLE_TLS)
  target_compile_definitions(test_plug PRIVATE DM_ENABLE_TLS=1)
endif()
dm_enable_strict_warnings(test_plug)
