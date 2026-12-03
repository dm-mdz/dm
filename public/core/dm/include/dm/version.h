/**
 ******************************************************************************
 * @file    version.h
 * @author  MDZ
 * @version 0.1.0
 * @brief   dm 库自身版本号宏定义（独立于内置 libuv 版本）。
 ******************************************************************************
 */
#ifndef DM_VERSION_H
#define DM_VERSION_H

/*
 * dm 库版本号。
 *
 * 这是 dm 自身的版本,与内置的 libuv 版本完全独立
 * (libuv 版本通过 dm_uv_version / dm_uv_version_string 单独获取)。
 * 修改 DM_VERSION_* 时请同步 CMake 里的 project(VERSION ...)。
 */

#define DM_VERSION_MAJOR 0 /* 主版本 */
#define DM_VERSION_MINOR 1 /* 次版本 */
#define DM_VERSION_PATCH 0 /* 修订版本 */

/* 发布版设为 1;设为 0 时,版本字符串会追加 DM_VERSION_SUFFIX。 */
#define DM_VERSION_IS_RELEASE 0
#define DM_VERSION_SUFFIX "dev"

#define DM_VERSION_HEX                                                                             \
  (((0u + DM_VERSION_MAJOR) << 16u) | ((0u + DM_VERSION_MINOR) << 8u) | (0u + DM_VERSION_PATCH))

#endif /* DM_VERSION_H */
