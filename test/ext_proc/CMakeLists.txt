# DM 扩展 proc_ext (DM_EXT_PROC)：隔离进程、整树强杀、时间戳防复用与跨平台 PTY/ConPTY 单测。
dm_add_test(ext_proc test_ext_proc test_ext_proc.c)
target_link_libraries(test_ext_proc PRIVATE dm_ext_proc)
dm_enable_strict_warnings(test_ext_proc)
