# link 通信内核与四协议（TCP / UDP / IPC / TLS）+ 系统场景端到端测试。
dm_add_test(link test_link test_link.c)
target_link_libraries(test_link PRIVATE dm_static)
if(DM_ENABLE_TLS)
  target_compile_definitions(test_link PRIVATE DM_ENABLE_TLS=1)
endif()
dm_enable_strict_warnings(test_link)
