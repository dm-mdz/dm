# cmddm 真实双进程端到端测试（拉起 dm_main 并通过真实 cmddm 进程覆盖 TCP/UDP/IPC/TLS + 热替换 + 冷重启）。
dm_add_test(cmddm test_cmddm test_cmddm.c)
add_dependencies(test_cmddm dm_main cmddm)
target_link_libraries(test_cmddm PRIVATE dm_plug_full_static)
target_compile_definitions(test_cmddm PRIVATE
  DM_MAIN_BIN="$<TARGET_FILE:dm_main>"
  CMDDM_BIN="$<TARGET_FILE:cmddm>"
  DM_MOD_V1_PATH="$<TARGET_FILE:mod_demo_v1>"
  DM_MOD_V2_PATH="$<TARGET_FILE:mod_demo_v2>")
if(DM_ENABLE_PROTO_UDP)
  target_compile_definitions(test_cmddm PRIVATE DM_ENABLE_PROTO_UDP=1)
endif()
if(DM_ENABLE_PROTO_IPC)
  target_compile_definitions(test_cmddm PRIVATE DM_ENABLE_PROTO_IPC=1)
endif()
if(DM_ENABLE_TLS)
  target_compile_definitions(test_cmddm PRIVATE DM_ENABLE_TLS=1)
endif()
dm_enable_strict_warnings(test_cmddm)
