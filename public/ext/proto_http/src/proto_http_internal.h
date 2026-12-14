/**
 ******************************************************************************
 * @file    proto_http_internal.h
 * @brief   public/ext/proto_http 模块私有桥接声明（仅 http.c 与 ws.c 内部包含）。
 ******************************************************************************
 */
#ifndef DM_PROTO_HTTP_INTERNAL_H
#define DM_PROTO_HTTP_INTERNAL_H

#include <dm/link_http.h>
#include <dm/mem.h>

/* 本扩展私有内存标签（映射到核心预留槽，不污染公共头文件） */
#define DM_MEM_TAG_HTTP DM_MEM_TAG_EXT_2 /* "ext.http" */
#define DM_MEM_TAG_WS DM_MEM_TAG_EXT_3   /* "ext.ws" */

int dm__ext_ws_register(void);
void dm__ws_routes_clear(void);
int dm__ws_has_route(dm_in const char *pcPath);
int dm__ws_handshake_accept(dm_in const char *pcKey, dm_out char *pcAccept, dm_in size_t uCap);
void *dm__ws_session_open(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcPath,
                          dm_io dm_stream_st *pstStream, dm_io void *pvHttpConn);
void dm__ws_session_mark_closing(dm_io void *pvSess);
int dm__ws_session_feed(dm_io void *pvSess, dm_in const uint8 *pu8Data, dm_in uint32 u32Len);
void dm__ws_session_close(dm_io void *pvSess, dm_in int iReason);

uint32 dm__http_max_ws_frame_get(void);
void dm__http_conn_close_by_id(dm_in dm_conn_id_t u64ConnID, dm_in int iReason);

#endif /* DM_PROTO_HTTP_INTERNAL_H */
