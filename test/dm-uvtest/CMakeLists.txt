# dm-uvtest —— 适配后的 libuv 测试子集。
# 源码由 tools/adapt_uvtest_to_dm.js 把公共 uv_* 接口替换为 dm_*。
# 目录里只保留实际编译的测试。要加测试:从 public/core/libuv/test 拷来 test-xxx.c,
# 运行 node tools/adapt_uvtest_to_dm.js 转换,再加进下面的列表和 main.c。
dm_add_test(dm-uvtest dm_uvtest main.c
  test-timer.c
  test-idle.c
  test-loop-time.c
  test-hrtime.c
  test-get-loadavg.c)
target_include_directories(dm_uvtest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(dm_uvtest PRIVATE dm_static)
if(MSVC)
  target_compile_options(dm_uvtest PRIVATE /utf-8)
elseif(UNIX AND NOT APPLE)
  target_compile_definitions(dm_uvtest PRIVATE _GNU_SOURCE)
endif()
