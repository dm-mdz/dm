# SQLite（第三方，原样不改）

- 版本：3.54.1，官方合并版 `sqlite-amalgamation-3540100.zip`
- 来源：https://www.sqlite.org/2026/sqlite-amalgamation-3540100.zip（2026-11-16 下载）
- 校验：SHA3-256 `92281c86e2957f9b9305890f9ac04204caa7b677cc868dc326d942689df28e30`（和官网下载页一致）
- 只留了 sqlite3.c、sqlite3.h、sqlite3ext.h，内容一个字没改（AR-18）
- 许可：公有领域（public domain），见 https://www.sqlite.org/copyright.html
- 编译开关在 public/core/libdm/libdm.mk：SQLITE_OMIT_LOAD_EXTENSION、SQLITE_DQS=0
- 升级：下新的合并版、校验哈希、整个替换这三个文件，改本文件的版本和哈希
