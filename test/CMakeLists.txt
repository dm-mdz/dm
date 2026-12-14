# ============================================================================
# 模块化测试套件。
#
# test/ 下每个含 CMakeLists.txt 的子目录都是一个测试模块,被独立编译到
# build/test/<模块>/。新增模块 = 新建一个文件夹,并在其中调用 dm_add_test()。
#
#   dm_add_test(<模块> <目标> <源文件...>)
#     - 用 <源文件...> 创建可执行文件 <目标>
#     - 将其输出到 build/test/<模块>/
#     - 注册到 CTest,使 `python build.py test` 可以运行它
# ============================================================================

function(dm_add_test module target)
  add_executable(${target} ${ARGN})
  set_target_properties(${target} PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY "${DM_OUTPUT_TEST}/${module}")
  add_test(NAME "${target}" COMMAND "${target}")
endfunction()

# 测试共用代码目录(无 CMakeLists.txt,故不会被上面的 glob 当成模块):
#   common/plug_host.c —— 插件宿主驱动,test/plug 与 test/cmddm 共用同一份。
# 模块要用它:把 "${DM_TEST_COMMON_DIR}/plug_host.c" 加进源文件,并把
# "${DM_TEST_COMMON_DIR}" 加进 include 目录。
set(DM_TEST_COMMON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/common" CACHE INTERNAL "")

# 自动发现模块:每个含 CMakeLists.txt 的目录都会被构建。
# CONFIGURE_DEPENDS:新增/删除模块目录后无需手动 reconfigure —— 与 build.py 的
# "有 CMakeCache 就不重复 configure" 策略配合,做到"新建文件夹即生效"。
file(GLOB module_manifests CONFIGURE_DEPENDS RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
     "${CMAKE_CURRENT_SOURCE_DIR}/*/CMakeLists.txt")
foreach(manifest IN LISTS module_manifests)
  get_filename_component(module "${manifest}" DIRECTORY)
  # 按模块依赖与核心裁剪开关跳过对应测试目录
  if(module STREQUAL "plug" AND NOT DM_BUILD_PLUG)
    continue()
  endif()
  if(module STREQUAL "mod" AND
     (NOT DM_ENABLE_MOD OR NOT DM_ENABLE_PROTO_TCP OR NOT DM_BUILD_PLUG))
    continue()
  endif()
  if(module STREQUAL "cmddm" AND
     (NOT DM_BUILD_PLUG OR NOT DM_BUILD_CMDDM OR NOT DM_BUILD_MAIN OR
      NOT DM_ENABLE_SYS_SCENE OR NOT DM_ENABLE_MOD OR NOT DM_ENABLE_PROTO_TCP))
    continue()
  endif()
  if(module STREQUAL "ext_http" AND NOT DM_EXT_HTTP)
    continue()
  endif()
  if(module STREQUAL "ext_crypto" AND NOT DM_EXT_CRYPTO)
    continue()
  endif()
  if(module STREQUAL "ext_sqlite" AND NOT DM_EXT_SQLITE)
    continue()
  endif()
  if(module STREQUAL "ext_json" AND NOT DM_EXT_JSON)
    continue()
  endif()
  if(module STREQUAL "ext_proc" AND NOT DM_EXT_PROC)
    continue()
  endif()
  add_subdirectory("${module}" "${module}")
endforeach()

if(TARGET test_cmddm AND TARGET mod_demo_v1 AND TARGET mod_demo_v2)
  add_dependencies(test_cmddm mod_demo_v1 mod_demo_v2)
endif()
