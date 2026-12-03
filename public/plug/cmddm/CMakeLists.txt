# ============================================================================
# cmddm —— 独立运维控制终端进程（纯客户端，0 libdm 依赖）。
#
# 仅链接 dm_plug_full_static（TCP/UDP/IPC/TLS），通过零依赖契约头
# <dm/sys_proto.h> + <dm/tlv.h> 与运行中的 dm_main 通信。
# ============================================================================

add_executable(cmddm
  src/cmd.c
  src/cmddm_main.c)
target_link_libraries(cmddm PRIVATE dm_plug_full_static)
set_target_properties(cmddm PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
dm_enable_strict_warnings(cmddm)
