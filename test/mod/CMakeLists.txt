# ============================================================================
# test_mod —— 动态业务模块热加载/热替换/热卸载 + 在途排空与原子回滚测试。
#
# 硬前提（S2 #5）：test_mod 与所有演示动态库必须统一链接共享库 dm（DM_SHARED），
# 确保全进程共用唯一一份 g_astReqRoutes 路由表与 SLUB 内存池。
# ============================================================================

function(dm_add_test_mod target src)
  add_library(${target} SHARED ${src})
  target_compile_definitions(${target} PRIVATE DM_SHARED)
  target_link_libraries(${target} PRIVATE dm)
  set_target_properties(${target} PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    LIBRARY_OUTPUT_DIRECTORY "${DM_OUTPUT_TEST}/mod"
    RUNTIME_OUTPUT_DIRECTORY "${DM_OUTPUT_TEST}/mod"
    BUILD_RPATH "${DM_OUTPUT_LIB}")
  dm_enable_strict_warnings(${target})
endfunction()

dm_add_test_mod(mod_demo_v1 mod_demo_v1.c)
dm_add_test_mod(mod_demo_v2 mod_demo_v2.c)
dm_add_test_mod(mod_demo_bad_abi mod_demo_bad_abi.c)
dm_add_test_mod(mod_demo_fail_init mod_demo_fail_init.c)

dm_add_test(mod test_mod test_mod.c)
target_compile_definitions(test_mod PRIVATE
  DM_SHARED
  DM_MOD_V1_PATH="$<TARGET_FILE:mod_demo_v1>"
  DM_MOD_V2_PATH="$<TARGET_FILE:mod_demo_v2>"
  DM_MOD_BAD_ABI_PATH="$<TARGET_FILE:mod_demo_bad_abi>"
  DM_MOD_FAIL_INIT_PATH="$<TARGET_FILE:mod_demo_fail_init>")
target_link_libraries(test_mod PRIVATE dm dm_plug_full_static)
set_target_properties(test_mod PROPERTIES
  BUILD_RPATH "${DM_OUTPUT_LIB}")
add_dependencies(test_mod mod_demo_v1 mod_demo_v2 mod_demo_bad_abi mod_demo_fail_init)
dm_enable_strict_warnings(test_mod)

if(WIN32)
  if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.22")
    set_tests_properties(test_mod PROPERTIES
      ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:dm>")
  else()
    string(REPLACE ";" "\\;" _dm_escaped_path "$ENV{PATH}")
    set_tests_properties(test_mod PROPERTIES
      ENVIRONMENT "PATH=$<TARGET_FILE_DIR:dm>\\;${_dm_escaped_path}")
  endif()
endif()
