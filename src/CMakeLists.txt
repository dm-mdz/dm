# ============================================================================
# dm_main —— 守护进程(本体交付件:完整 libuv 调度的那一份)。
#
# 源码用 GLOB_RECURSE 收集(与 dm 库同样的做法):新增业务服务或场景文件(含子目录)不需要改本文件。
#   src/main.c             入口与进程级设施
#   src/service/**/*.c     用户业务服务层(共享状态、1:N/N:1 收敛、默认主循环)
#   src/scenario/**/*.c    用户业务场景层(独立业务入口,严禁平级互调)
#
# 链接共享库 dm;可执行文件及其运行时 DLL(dm.dll、uv.dll)都落在 build/bin,
# 可直接运行。dm 库会传播 libuv 头文件路径(其公共头文件包含 <uv.h>),
# 因此源码只需包含 <dm.h> 并使用 dm_* 名字。
# ============================================================================

file(GLOB_RECURSE dm_main_sources CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/*.c")

add_executable(dm_main ${dm_main_sources})
set_target_properties(dm_main PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON)
# src/ 进包含路径:源码可用 "service/xxx.h" 等相对本目录的写法
target_include_directories(dm_main PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(dm_main PRIVATE DM_SHARED)
target_link_libraries(dm_main PRIVATE dm)
dm_enable_strict_warnings(dm_main)
