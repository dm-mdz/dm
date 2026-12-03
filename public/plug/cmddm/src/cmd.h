/**
 ******************************************************************************
 * @file    cmd.h
 * @brief   cmddm 纯客户端本地命令表分发与排版接口（仅 cmddm 内部使用，0 libdm 依赖）。
 ******************************************************************************
 */
#ifndef DM_CMDDM_CMD_H
#define DM_CMDDM_CMD_H

#include <plug_client.h>

#define DM_CMDDM_EXIT_OK 0  /* 命令执行成功 */
#define DM_CMDDM_EXIT_ERR 1 /* 网络/协议或 DM 核心返回错误 */
#define DM_CMDDM_EXIT_ARG 2 /* 本地命令行或命令参数错误 */

/* 打印本地运维命令帮助表到 stdout（无需联网） */
void dm_cmddm_print_help(void);

/* 执行一条已切分的命令（argc/argv）；返回退出码 0/1/2 */
int dm_cmddm_exec_argv(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs, dm_in int argc,
                       dm_in char **argv);

/* 分词并执行交互模式单行命令；返回退出码 0/1/2，输入 exit/quit 返回 -1 */
int dm_cmddm_exec_line(dm_io dm_plug_client_t *pstCli, dm_in uint32 u32TimeoutMs,
                       dm_io char *pcLine);

#endif /* DM_CMDDM_CMD_H */
