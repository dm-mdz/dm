# dm 基础设施测试:list / hash / mem / tlv / log / gather + v3.4 flock / sha256 / fs_util。
dm_add_test(dmlib test_dmlib test_dmlib.c)
target_link_libraries(test_dmlib PRIVATE dm_static)
if(DM_ENABLE_GATHER)
  target_compile_definitions(test_dmlib PRIVATE DM_ENABLE_GATHER=1)
endif()
dm_enable_strict_warnings(test_dmlib)

if(DM_ENABLE_FS_TOOLS)
  # v3.4 跨进程锁辅助子进程（不作为独立 CTest 用例，仅由 test_infra_v34 经 dm_spawn 调用）
  add_executable(flock_helper flock_helper.c)
  set_target_properties(flock_helper PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY "${DM_OUTPUT_TEST}/dmlib")
  target_link_libraries(flock_helper PRIVATE dm_static)
  dm_enable_strict_warnings(flock_helper)

  dm_add_test(dmlib test_infra_v34 test_infra_v34.c)
  target_link_libraries(test_infra_v34 PRIVATE dm_static)
  if(WIN32)
    target_link_libraries(test_infra_v34 PRIVATE advapi32)
  endif()
  target_compile_definitions(test_infra_v34 PRIVATE
    FLOCK_HELPER_BIN="$<TARGET_FILE:flock_helper>")
  add_dependencies(test_infra_v34 flock_helper)
  dm_enable_strict_warnings(test_infra_v34)
endif()

dm_add_test(dmlib test_rbtree test_rbtree.c)
target_link_libraries(test_rbtree PRIVATE dm_static)
dm_enable_strict_warnings(test_rbtree)
