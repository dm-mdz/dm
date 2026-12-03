# dm 适配 libuv 函数使用说明

> **Language**: 中文 | [English](dm_libuv_guide.en.md)

> 简体中文 | 按 linux 手册(man page)风格组织的公开 API 参考。
>
> 约定:所有 `dm_*` 函数成功返回 `0`(`DM_SUCCESS`),失败返回负错误码;
> 错误字符串一律用 `dm_errno_str(err)` 转换。参数标注 `in`(入参)/`out`(出参)。

---

## 1. 快速总览

- **只调 `dm_*`,不碰 `uv_*`**:适配层自动生成(`adapter.h` / `adapter.c`),每个 `uv_*`
  都有对应 `dm_*`。需要什么先查 `adapter.h`。
- **libuv 永不修改**:需要新能力改生成器 `tools/gen_dm_adapters.js` 后重跑。
- **句柄 vs 请求**:句柄长命(`init→start→stop→close`,必须 `dm_close`);请求一次性
  (`提交→完成→回收`,无需 close)。
- 完整可运行示例:`test/demo1_loop`、`test/demo2_handle`、`test/demo3_request`、`test/demo`。

---

## 2. 事件循环

### `int dm_loop_init(dm_loop_st *loop)`

- **用途**:创建并初始化事件循环。
- **参数**:
  - `loop`(out):待初始化的循环结构体。
- **返回值**:成功 `0`;失败负错误码。
- **注意**:后续所有句柄/请求都绑定在该 loop 上;程序结束前调 `dm_loop_close`。

### `int dm_loop_close(dm_loop_st *loop)`

- **用途**:关闭循环并释放内部资源。
- **参数**:`loop`(io):已初始化的循环。
- **返回值**:成功 `0`;若仍有活跃句柄/请求返回 `DM_EBUSY`。
- **注意**:必须先关闭/回收所有句柄与请求。

### `int dm_run(dm_loop_st *loop, dm_run_mode_et mode)`

- **用途**:运行事件循环,驱动所有回调。
- **参数**:
  - `loop`(io):事件循环。
  - `mode`(in):`DM_RUN_DEFAULT`(持续运行到排空)/ `DM_RUN_ONCE`(跑一轮)/
    `DM_RUN_NOWAIT`(立即处理一轮,不阻塞)。
- **返回值**:非 0 = 循环仍活着(还有活跃项);0 = 已排空。
- **示例**:

```c
dm_loop_init(&loop);
...                      /* 注册句柄/请求 */
dm_run(&loop, DM_RUN_DEFAULT);
dm_loop_close(&loop);
```

- **另见**:`dm_stop`、`dm_loop_alive`、`dm_backend_timeout`。

### `void dm_stop(dm_loop_st *loop)`

- **用途**:让 `dm_run` 尽快返回(回调里调用可优雅退出)。
- **参数**:`loop`(io):事件循环。

### `int dm_loop_alive(const dm_loop_st *loop)`

- **用途**:查询是否还有活跃句柄/请求/待办。
- **参数**:`loop`(in):事件循环。
- **返回值**:1 = 还活着;0 = 已排空。

### `int dm_backend_timeout(const dm_loop_st *loop)`

- **用途**:查询下一次 poll 阻塞时长(毫秒)。
- **参数**:`loop`(in):事件循环。
- **返回值**:poll 超时毫秒数;有 idle/待办时为 0(不阻塞)。

### `uint64_t dm_now(const dm_loop_st *loop)`

- **用途**:取循环内部单调时间(毫秒),用于计时。
- **参数**:`loop`(in):事件循环。
- **返回值**:单调毫秒数。

---

## 3. 定时器

### `int dm_timer_init(dm_loop_st *loop, dm_timer_st *handle)`

- **用途**:初始化定时器句柄。
- **参数**:
  - `loop`(in):所属事件循环。
  - `handle`(out):待初始化的定时器。
- **返回值**:成功 `0`。
- **另见**:`dm_timer_start`。

### `int dm_timer_start(dm_timer_st *handle, dm_timer_cb cb, uint64_t timeout, uint64_t repeat)`

- **用途**:启动定时器(重复调用会重置计时)。
- **参数**:
  - `handle`(io):已 init 的定时器。
  - `cb`(in):触发回调,原型 `void dm_timer_cb(dm_timer_st *handle)`。
  - `timeout`(in):首次触发延迟,**毫秒**。
  - `repeat`(in):周期,**毫秒**;0 = 只触发一次。
- **返回值**:成功 `0`;失败负错误码。
- **示例**:

```c
dm_timer_start(&timer, on_timer, 100, 50);   /* 100ms 后开始,每 50ms 一次 */
```

- **注意**:定时器内部用**最小二叉堆**排序,触发顺序 = 到期顺序,与启动顺序无关。

### `int dm_timer_stop(dm_timer_st *handle)`

- **用途**:停止定时器(不会触发回调)。
- **参数**:`handle`(io):定时器。
- **返回值**:成功 `0`;未在运行返回 `DM_EBUSY`。

### `int dm_timer_again(dm_timer_st *handle)`

- **用途**:按 `repeat` 重新启动定时器(常用作看门狗/周期任务)。
- **参数**:`handle`(io):定时器。
- **返回值**:成功 `0`。

### `void dm_timer_set_repeat(dm_timer_st *handle, uint64_t repeat)`

- **用途**:设置周期(毫秒)。
- **参数**:`handle`(io):定时器;`repeat`(in):新周期。

### `uint64_t dm_timer_get_repeat(const dm_timer_st *handle)`

- **用途**:读取周期(毫秒)。
- **参数**:`handle`(in):定时器。
- **返回值**:当前周期毫秒数。

---

## 4. idle / prepare / check

三兄弟**每轮迭代都执行**,顺序 `idle(2) → prepare(3) → check(5)`。用途:

- `idle`:无事件可做时的背景任务;**存在时 poll 不睡(空转,费 CPU)**,适合短期低优先级。
- `prepare`:poll 之前,准备本轮 I/O。
- `check`:poll 之后,本轮 I/O 收尾。

以下以 idle 为例,`prepare` / `check` 前缀替换即可。

### `int dm_idle_init(dm_loop_st *loop, dm_idle_st *handle)`

- **用途**:初始化 idle 句柄。
- **参数**:`loop`(in):事件循环;`handle`(out):句柄。
- **返回值**:成功 `0`。

### `int dm_idle_start(dm_idle_st *handle, dm_idle_cb cb)`

- **用途**:启动 idle(回调原型 `void dm_idle_cb(dm_idle_st *handle)`)。
- **参数**:`handle`(io):句柄;`cb`(in):回调。
- **返回值**:成功 `0`。
- **示例**:

```c
dm_idle_init(&loop, &idle);
dm_idle_start(&idle, on_idle);   /* 每轮都执行,直到 dm_idle_stop */
```

- **注意**:长期挂 idle 会烧 CPU;要"每轮干点活但不空转"用 prepare/check。

---

## 5. async(跨线程唤醒)

### `int dm_async_init(dm_loop_st *loop, dm_async_st *async, dm_async_cb async_cb)`

- **用途**:初始化 async 句柄(回调 `void dm_async_cb(dm_async_st *handle)`)。
- **参数**:
  - `loop`(in):事件循环(回调在此循环线程执行)。
  - `async`(out):句柄。
  - `async_cb`(in):唤醒回调。
- **返回值**:成功 `0`。

### `int dm_async_send(dm_async_st *async)`

- **用途**:唤醒循环线程(可跨线程调用,线程安全)。
- **参数**:`async`(io):async 句柄。
- **返回值**:成功 `0`。
- **示例**:

```c
/* 工作线程: */
dm_async_send(&g_async);      /* 触发循环线程上的 on_async */
```

- **注意**:回调执行前多次 send 只算一次唤醒(**可合并**);机制 = 原子 pending 标志 +
  eventfd/pipe 唤醒通道(与线程池 `wq_async` 同一机制)。

---

## 6. 流读写(TCP / pipe 通用)

### `int dm_read_start(dm_stream_st *stream, dm_alloc_cb alloc_cb, dm_read_cb read_cb)`

- **用途**:开始读流。
- **参数**:
  - `stream`(io):流句柄(TCP/pipe 均兼容)。
  - `alloc_cb`(in):分配读缓冲的回调。
  - `read_cb`(in):读到数据的回调。
- **返回值**:成功 `0`;句柄正在关闭返回 `DM_EBUSY`。

### `int dm_read_stop(dm_stream_st *stream)`

- **用途**:停止读流。
- **参数**:`stream`(io):流句柄。
- **返回值**:成功 `0`。

### `int dm_write(dm_write_st *req, dm_stream_st *handle, const dm_buf_st bufs[], unsigned int nbufs, dm_write_cb cb)`

- **用途**:写数据到流。
- **参数**:
  - `req`(out):写请求(一次性,复用前须等回调完成)。
  - `handle`(io):流句柄。
  - `bufs`(in):数据块数组。
  - `nbufs`(in):块数。
  - `cb`(in):写完成回调 `void dm_write_cb(dm_write_st *req, int status)`。
- **返回值**:成功 `0`。
- **注意**:数据交给内核即返回;回调表示"这批数据已处理",**不代表对端收到**。
  回调内 `req` 已被回收,勿复用;数据用完自行 `dm_free`。

### `int dm_shutdown(dm_shutdown_st *req, dm_stream_st *handle, dm_shutdown_cb cb)`

- **用途**:优雅关闭写端(发送 FIN)。
- **参数**:`req`(out):关闭请求;`handle`(io):流;`cb`(in):完成回调。
- **返回值**:成功 `0`。

### 读回调与缓冲分配约定

```c
/* alloc_cb:libuv 请你分配读缓冲 */
void alloc_buffer(dm_handle_st *h, size_t suggested, dm_buf_st *buf)
{
  buf->base = dm_malloc(suggested ? suggested : 1);
  buf->len  = suggested;
}

/* read_cb:nread<0 表示错误/EOF;>0 是本次读到的字节数 */
void on_read(dm_stream_st *s, ssize_t nread, const dm_buf_st *buf)
{
  if (nread > 0) { /* 处理 buf->base 前 nread 字节 */ }
  if (nread < 0)  { dm_close((dm_handle_st *)s, NULL); }   /* EOF/错误 */
  dm_free(buf->base);
}
```

---

## 7. TCP

### `int dm_tcp_init(dm_loop_st *loop, dm_tcp_st *handle)`

- **用途**:初始化 TCP 句柄。
- **参数**:`loop`(in):事件循环;`handle`(out):句柄。
- **返回值**:成功 `0`。

### `int dm_tcp_bind(dm_tcp_st *handle, const struct sockaddr *addr, unsigned int flags)`

- **用途**:绑定本地地址。
- **参数**:`handle`(io):TCP 句柄;`addr`(in):sockaddr(IPv4/IPv6);
  `flags`(in):`DM_TCP_IPV6ONLY` 等,0 = 默认。
- **返回值**:成功 `0`;地址已占用返回 `DM_EADDRINUSE`。

### `int dm_listen(dm_stream_st *stream, int backlog, dm_connection_cb cb)`

- **用途**:开始监听(接客)。
- **参数**:`stream`(io):已 bind 的 TCP;`backlog`(in):等待队列长度;
  `cb`(in):新连接回调 `void dm_connection_cb(dm_stream_st *server, int status)`。
- **返回值**:成功 `0`。
- **注意**:回调里**必须 `dm_tcp_accept`**,且每个连接用**独立句柄**(libuv 不允许
  accept 进已连接的句柄,会返回 `DM_EBUSY`)。

### `int dm_tcp_accept(dm_tcp_st *server, dm_tcp_st *client)`

- **用途**:接受一个连接。
- **参数**:`server`(io):监听句柄;`client`(out):新连接句柄(需已 init)。
- **返回值**:成功 `0`;无待处理连接返回 `DM_EAGAIN`。

### `int dm_tcp_connect(dm_connect_st *req, dm_tcp_st *handle, const struct sockaddr *addr, dm_connect_cb cb)`

- **用途**:发起连接。
- **参数**:`req`(out):连接请求;`handle`(io):TCP 句柄;`addr`(in):目标地址;
  `cb`(in):完成回调 `void dm_connect_cb(dm_connect_st *req, int status)`。
- **返回值**:成功 `0`(异步);`status` 非 0 表示连接失败。

### `int dm_tcp_nodelay(dm_tcp_st *handle, int enable)`

- **用途**:开关 `TCP_NODELAY`(禁 Nagle,降低小包延迟)。
- **参数**:`handle`(io):TCP;`enable`(in):1 开 / 0 关。
- **返回值**:成功 `0`。

### 服务器/客户端示例

```c
/* 服务器 */
void on_connection(dm_stream_st *server, int status)
{
  dm_tcp_st *client = dm_malloc(sizeof(dm_tcp_st));
  dm_tcp_init(server->loop, client);
  if (dm_tcp_accept((dm_tcp_st *)server, client) == 0)
  {
    dm_read_start((dm_stream_st *)client, alloc_buffer, on_read);
  }
}
```

完整 TCP 中继见 `test/demo/clent-server.c`。

---

## 8. pipe

### `int dm_pipe(dm_file fds[2], int read_flags, int write_flags)`

- **用途**:创建系统匿名管道。
- **参数**:`fds`(out):`fds[0]` 读端、`fds[1]` 写端;
  `read_flags`/`write_flags`(in):`DM_NONBLOCK_PIPE` 等,0 = 默认。
- **返回值**:成功 `0`。

### `int dm_pipe_init(dm_loop_st *loop, dm_pipe_st *handle, int ipc)`

- **用途**:初始化管道句柄。
- **参数**:`loop`(in):事件循环;`handle`(out):句柄;`ipc`(in):是否 IPC 管道。
- **返回值**:成功 `0`。

### `int dm_pipe_open(dm_pipe_st *handle, dm_file file)`

- **用途**:把系统 fd 绑进循环。
- **参数**:`handle`(io):管道句柄;`file`(in):fd。
- **返回值**:成功 `0`。

### `void dm_pipe_connect(dm_connect_st *req, dm_pipe_st *handle, const char *name, dm_connect_cb cb)`

- **用途**:连接 Unix 命名管道。
- **参数**:`req`(out):连接请求;`handle`(io):句柄;`name`(in):路径;`cb`(in):回调。

### 示例

```c
dm_file fds[2];
dm_pipe(fds, 0, 0);
dm_pipe_init(&loop, &p_r, 0);
dm_pipe_init(&loop, &p_w, 0);
dm_pipe_open(&p_r, fds[0]);
dm_pipe_open(&p_w, fds[1]);
dm_read_start((dm_stream_st *)&p_r, alloc_buffer, on_read);
dm_write(&wr, (dm_stream_st *)&p_w, &buf, 1, on_write);
```

---

## 9. signal

### `int dm_signal_init(dm_loop_st *loop, dm_signal_st *handle)`

- **用途**:初始化信号句柄。
- **参数**:`loop`(in):事件循环;`handle`(out):句柄。
- **返回值**:成功 `0`。

### `int dm_signal_start(dm_signal_st *handle, dm_signal_cb cb, int signum)`

- **用途**:注册信号处理。
- **参数**:`handle`(io):句柄;`cb`(in):回调 `void dm_signal_cb(dm_signal_st *handle, int signum)`;
  `signum`(in):信号编号(如 `SIGINT`、`SIGTERM`)。
- **返回值**:成功 `0`;已有处理返回 `DM_EINVAL`。
- **示例**:

```c
dm_signal_start(&sig, on_sig, SIGINT);   /* 循环线程回调,可安全 dm_stop 收尾 */
```

---

## 10. 句柄通用(关闭与引用)

### `void dm_close(dm_handle_st *handle, dm_close_cb close_cb)`

- **用途**:标记句柄关闭(**延迟释放**)。
- **参数**:`handle`(io):任意句柄;`close_cb`(in):关闭回调
  `void dm_close_cb(dm_handle_st *handle)`,可传 NULL。
- **注意**:关闭在循环的 **closing 阶段**才真正执行;回调里释放你分配的内存,
  避免 use-after-free。**每个句柄用完必须 close**,否则循环不退出。

### `int dm_is_closing(const dm_handle_st *handle)`

- **用途**:查询是否已进入关闭流程。
- **参数**:`handle`(in):句柄。
- **返回值**:1 = closing,0 = 未关闭。

### `void dm_ref(dm_handle_st *handle)` / `void dm_unref(dm_handle_st *handle)`

- **用途**:控制句柄是否阻止循环退出(默认 ref)。
- **参数**:`handle`(io):句柄。
- **注意**:unref 的句柄**仍会执行**,只是不把循环"吊"在那里(适合后台心跳等)。

---

## 11. 文件系统

`dm_fs_*` 统一约定:

- **cb 传 NULL = 同步**:当场执行并阻塞,直接返回结果(如 fd)。
- **cb 非 NULL = 异步**:立即返回 0,结果在回调里的 `req->result`。
- 回调原型:`void dm_fs_cb(dm_fs_st *req)`;`req->result` 为结果或负错误码。
- 内部宏范式:`INIT`(初始化)→ `PATH`(路径)→ `POST`(同步当场跑 / 异步投线程池)。

### `int dm_fs_open(dm_loop_st *loop, dm_fs_st *req, const char *path, int flags, int mode, dm_fs_cb cb)`

- **用途**:打开/创建文件。
- **参数**:`loop`(in):循环;`req`(out):请求;`path`(in):路径;
  `flags`(in):`O_RDONLY`/`O_WRONLY`/`O_CREAT` 等;`mode`(in):权限(如 0644);
  `cb`(in):回调,可 NULL。
- **返回值**:同步时返回 fd;异步返回 0。

```c
/* 同步 */
dm_file fd = dm_fs_open(&loop, &req, "a.txt", O_WRONLY | O_CREAT, 0644, NULL);

/* 异步 */
void on_open(dm_fs_st *req)
{
  dm_fs_close(&loop, req, (dm_file)req->result, NULL);
}
dm_fs_open(&loop, &req, "a.txt", O_WRONLY | O_CREAT, 0644, on_open);
```

> 绝不要在循环线程对慢操作传 NULL 同步调用(会卡死循环)。

### `int dm_fs_close(dm_loop_st *loop, dm_fs_st *req, dm_file file, dm_fs_cb cb)`

- **用途**:关闭文件。
- **参数**:`loop`(in);`req`(out);`file`(in):fd;`cb`(in):可 NULL。
- **返回值**:同步时 `0`;异步返回 `0`。

### `int dm_fs_read(dm_loop_st *loop, dm_fs_st *req, dm_file file, const dm_buf_st bufs[], unsigned int nbufs, int64_t offset, dm_fs_cb cb)`

- **用途**:读文件。
- **参数**:`bufs`(in):读缓冲(须先填 base/len);`offset`(in):偏移(-1 = 当前位置);
  其余同上。
- **返回值**:同步时返回读到的字节数(或负错误码);异步返回 0,结果在 `req->result`。

### `int dm_fs_write(dm_loop_st *loop, dm_fs_st *req, dm_file file, const dm_buf_st bufs[], unsigned int nbufs, int64_t offset, dm_fs_cb cb)`

- **用途**:写文件。参数同 `dm_fs_read`;同步返回写入字节数。

### `int dm_fs_stat(dm_loop_st *loop, dm_fs_st *req, const char *path, dm_fs_cb cb)`

- **用途**:取文件属性。结果在 `req->statbuf`。

### `int dm_fs_mkdir(dm_loop_st *loop, dm_fs_st *req, const char *path, int mode, dm_fs_cb cb)`

- **用途**:创建目录。`mode`(in):权限。

### `int dm_fs_unlink(dm_loop_st *loop, dm_fs_st *req, const char *path, dm_fs_cb cb)`

- **用途**:删除文件。

---

## 12. 线程池(queue_work)

### `int dm_queue_work(dm_loop_st *loop, dm_work_st *req, dm_work_cb work_cb, dm_after_work_cb after_work_cb)`

- **用途**:把耗时工作丢到线程池,避免卡住事件循环。
- **参数**:
  - `loop`(in):事件循环。
  - `req`(out):工作请求(复用前须等上一次完成)。
  - `work_cb`(in):`void dm_work_cb(dm_work_st *req)`,在**线程池线程**执行。
  - `after_work_cb`(in):`void dm_after_work_cb(dm_work_st *req, int status)`,
    回到**循环线程**执行。
- **返回值**:成功 `0`。
- **示例**:

```c
void work(dm_work_st *req)          { /* 线程池线程:CPU 密集/阻塞调用 */ }
void after(dm_work_st *req, int st) { /* 循环线程:收尾 */ }
dm_queue_work(&loop, &req, work, after);
```

- **注意**:`work_cb` 里**不能**调非线程安全的 dm_* 接口;`after_work_cb` 的 `status`
  非 0 表示工作异常。

### `int dm_cancel(dm_req_st *req)`

- **用途**:协作式取消请求(仅 work/fs/DNS 等)。
- **参数**:`req`(io):请求。
- **返回值**:成功 `0`;**已开工返回 `DM_EBUSY`**。
- **注意**:只能取消"提交后、线程池取走前"的请求;取消后 `after_work_cb` 收 `DM_ECANCELED`。

---

## 13. DNS

### `int dm_getaddrinfo(dm_loop_st *loop, dm_getaddrinfo_st *req, dm_getaddrinfo_cb cb, const char *node, const char *service, const struct addrinfo *hints)`

- **用途**:异步解析域名/服务。
- **参数**:`loop`(in);`req`(out);`cb`(in):`void dm_getaddrinfo_cb(dm_getaddrinfo_st *req, int status, struct addrinfo *res)`;
  `node`(in):主机名或 IP;`service`(in):服务名或端口;`hints`(in):筛选条件,可 NULL。
- **返回值**:成功 `0`。
- **注意**:`res` 用完调 `dm_freeaddrinfo(res)` 释放。

### `void dm_freeaddrinfo(struct addrinfo *ai)`

- **用途**:释放 `dm_getaddrinfo` 的结果。

---

## 14. 线程与同步

### `int dm_thread_create(dm_thread_t *tid, dm_thread_cb entry, void *arg)`

- **用途**:创建线程。
- **参数**:`tid`(out):线程句柄;`entry`(in):线程函数 `void dm_thread_cb(void *arg)`;
  `arg`(in):传给线程的上下文。
- **返回值**:成功 `0`。

### `int dm_thread_join(dm_thread_t *tid)`

- **用途**:等待线程结束。
- **参数**:`tid`(io):线程句柄。
- **返回值**:成功 `0`。
- **示例**:

```c
void worker(void *arg) { (void)arg; /* 干重活 */ }
dm_thread_t tid;
dm_thread_create(&tid, worker, NULL);
dm_thread_join(&tid);
```

### `dm_thread_t dm_thread_self(void)`

- **用途**:取当前线程标识(Windows 上是 64 位 `HANDLE`,打印用 `%p`)。

### 互斥锁

```c
int dm_mutex_init(dm_mutex_t *handle);      /* 初始化,成功 0 */
void dm_mutex_lock(dm_mutex_t *handle);     /* 加锁 */
void dm_mutex_unlock(dm_mutex_t *handle);   /* 解锁 */
```

- `dm_mutex_init_recursive(dm_mutex_t *handle)`:可重入锁。

---

## 15. 工具函数

### `uint64_t dm_hrtime(void)`

- **用途**:单调时钟纳秒(测耗时)。
- **返回值**:纳秒数。
- **示例**:

```c
uint64_t t0 = dm_hrtime();
/* ... */
printf("elapsed %llu ms\n", (unsigned long long)((dm_hrtime() - t0) / 1000000));
```

### `const char *dm_errno_str(int err)`

- **用途**:错误码 → 可读描述(**统一入口**)。
- **注意**:同时覆盖 dm 自有错误码与 libuv 错误码;错误字符串一律用它,
  **不要直接用 `dm_strerror`**(只覆盖 libuv)。需要线程安全时用 `dm_strerror_r`。

### `unsigned int dm_uv_version(void)` / `const char *dm_uv_version_string(void)`

- **用途**:内置 libuv 版本(打包整数 / 字符串)。与 dm 自身版本独立。

---

## 16. 回调类型参考

| 回调               | 原型                                                        | 触发时机                    |
| ------------------ | ----------------------------------------------------------- | --------------------------- |
| `dm_alloc_cb`      | `void (dm_handle_st *h, size_t suggested, dm_buf_st *buf)`    | 读流前分配缓冲              |
| `dm_read_cb`       | `void (dm_stream_st *s, ssize_t nread, const dm_buf_st *buf)` | 读到数据/EOF/错误           |
| `dm_write_cb`      | `void (dm_write_st *req, int status)`                        | 写完成                      |
| `dm_connection_cb` | `void (dm_stream_st *server, int status)`                    | 新连接就绪                  |
| `dm_connect_cb`    | `void (dm_connect_st *req, int status)`                      | 连接完成                    |
| `dm_timer_cb`      | `void (dm_timer_st *handle)`                                 | 定时器到点                  |
| `dm_idle_cb`       | `void (dm_idle_st *handle)`                                  | 每轮 idle 阶段              |
| `dm_async_cb`      | `void (dm_async_st *handle)`                                 | 收到 async 唤醒             |
| `dm_signal_cb`     | `void (dm_signal_st *handle, int signum)`                    | 收到信号                    |
| `dm_work_cb`       | `void (dm_work_st *req)`                                     | 线程池执行                  |
| `dm_after_work_cb` | `void (dm_work_st *req, int status)`                         | 回循环线程                  |
| `dm_fs_cb`         | `void (dm_fs_st *req)`                                       | fs 完成,结果在`req->result` |
| `dm_close_cb`      | `void (dm_handle_st *handle)`                                | 句柄真正释放                |

回调里 `status`/`req->result` 非 0 为负错误码,用 `dm_errno_str` 查看。

---

## 17. dm 自有扩展(非 libuv 适配)

| 函数                                                                              | 用途                                                      |
| --------------------------------------------------------------------------------- | --------------------------------------------------------- |
| `dm_version` / `dm_version_string` / `dm_version_hex`                             | dm 自身版本(与 libuv 独立)                                |
| `dm_hello(void)`                                                                  | 冒烟测试横幅                                              |
| `dm_loop_configure(loop, option, ...)`                                            | libuv 唯一变参函数的手工适配                              |
| `dm_malloc` / `dm_free` / `dm_calloc` / `dm_realloc` / `dm_reallocf`              | dm 内存接口(默认系统分配器,可`dm_replace_allocator` 替换) |
| `dm_codec_encode_*` / `dm_codec_decode_*` / `dm_codec_encode` / `dm_codec_decode` | 字节流编解码器(固定**网络序大端**;常见类型 + 场景数组)    |

编解码器示例(自定义结构体,字节序固定网络序大端):

```c
dm_codec_init(&codec, buf, sizeof(buf));   /* 无端参,固定大端 */

/* 方式 A:组合 —— 自己写编解码函数,组合基本类型 */
static int person_encode(dm_codec_t *c, const person_t *p)
{
  int r = dm_codec_encode_string(c, p->name);
  if (r != DM_SUCCESS) return r;
  return dm_codec_encode_uint8(c, p->age);
}

/* 方式 B:场景数组 —— 按业务场景枚举挂结构体封解函数 */
dm_codec_register(DM_CODEC_MSG, msg_encode, msg_decode);
dm_codec_encode(&codec, DM_CODEC_MSG, &msg);
```

---

## 18. 常见问题

1. **循环不退出 / `dm_loop_close` 返回 `DM_EBUSY`**:还有句柄没 `dm_close`(或 request 未完成)。
2. **后台句柄不想阻止退出**:`dm_unref`。
3. **回调里访问已释放内存**:`dm_close` 是延迟的,在 `close_cb` 里释放,而不是回调里直接 free。
4. **读缓冲泄漏**:`dm_read_cb` 收到的 `buf` 由 `alloc_cb` 分配,记得 `dm_free`。
5. **`test clean` 清理**:`python build.py test clean` 缺省清理全部测试模块。
