# DM 扩展 proto_http (DM_EXT_HTTP)：HTTP/1.1 + 流式大包路由 + 自定义头 + WS + SSE 单测。
dm_add_test(ext_http test_ext_http test_ext_http.c)
target_link_libraries(test_ext_http PRIVATE dm_ext_http)
dm_enable_strict_warnings(test_ext_http)
