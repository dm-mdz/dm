# dm libuv Adapter Function Reference

> **Language**: [中文](dm_libuv_guide.md) | English

> Public API reference organized in Linux man-page style.
>
> Convention: all `dm_*` functions return `0` (`DM_SUCCESS`) on success and a negative error code on failure; always convert error codes to human-readable strings with `dm_errno_str(err)`. Parameters are annotated as `in` (input), `out` (output), or `io` (input/output).

---

## 1. Quick Overview

- **Call only `dm_*`, never `uv_*`**: The adapter layer (`adapter.h` / `adapter.c`) is auto-generated, providing a 1:1 `dm_*` counterpart for every `uv_*` function. Check `adapter.h` first whenever you need a primitive.
- **libuv is never modified**: To expose new capabilities, update the generator `tools/gen_dm_adapters.js` and regenerate.
- **Handles vs. Requests**: Handles are long-lived (`init → start → stop → close`, must call `dm_close`); requests are one-shot (`submit → complete → reclaimed`, no `close` needed).
- Runnable examples: `test/demo1_loop`, `test/demo2_handle`, `test/demo3_request`, `test/demo`.

---

## 2. Event Loop

### `int dm_loop_init(dm_loop_st *loop)`

- **Purpose**: Create and initialize an event loop.
- **Parameters**:
  - `loop` (`out`): Loop struct to initialize.
- **Returns**: `0` on success; negative error code on failure.
- **Notes**: All subsequent handles and requests bind to this loop; call `dm_loop_close` before program exit.

### `int dm_loop_close(dm_loop_st *loop)`

- **Purpose**: Close the loop and release its internal resources.
- **Parameters**: `loop` (`io`): Initialized event loop.
- **Returns**: `0` on success; `DM_EBUSY` if active handles or requests still remain.
- **Notes**: All handles and requests must be closed/completed first.

### `int dm_run(dm_loop_st *loop, dm_run_mode_et mode)`

- **Purpose**: Run the event loop and dispatch callbacks.
- **Parameters**:
  - `loop` (`io`): Event loop.
  - `mode` (`in`): `DM_RUN_DEFAULT` (run until drained) / `DM_RUN_ONCE` (run one iteration) / `DM_RUN_NOWAIT` (poll once without blocking).
- **Returns**: Non-zero if the loop is still alive (active handles/requests remain); `0` if drained.
- **Example**:

```c
dm_loop_init(&loop);
...                      /* register handles/requests */
dm_run(&loop, DM_RUN_DEFAULT);
dm_loop_close(&loop);
```

- **See also**: `dm_stop`, `dm_loop_alive`, `dm_backend_timeout`.

### `void dm_stop(dm_loop_st *loop)`

- **Purpose**: Request `dm_run` to return as soon as possible (safe to call from callbacks for graceful exit).
- **Parameters**: `loop` (`io`): Event loop.

### `int dm_loop_alive(const dm_loop_st *loop)`

- **Purpose**: Query whether active handles, requests, or pending work remain.
- **Parameters**: `loop` (`in`): Event loop.
- **Returns**: `1` if alive; `0` if drained.

### `int dm_backend_timeout(const dm_loop_st *loop)`

- **Purpose**: Query the next poll block timeout (in milliseconds).
- **Parameters**: `loop` (`in`): Event loop.
- **Returns**: Poll timeout in milliseconds; `0` (non-blocking) when idle/pending work exists.

### `uint64_t dm_now(const dm_loop_st *loop)`

- **Purpose**: Return the loop's cached monotonic timestamp (in milliseconds) for timing.
- **Parameters**: `loop` (`in`): Event loop.
- **Returns**: Monotonic milliseconds.

---

## 3. Timers

### `int dm_timer_init(dm_loop_st *loop, dm_timer_st *handle)`

- **Purpose**: Initialize a timer handle.
- **Parameters**:
  - `loop` (`in`): Owning event loop.
  - `handle` (`out`): Timer handle to initialize.
- **Returns**: `0` on success.
- **See also**: `dm_timer_start`.

### `int dm_timer_start(dm_timer_st *handle, dm_timer_cb cb, uint64_t timeout, uint64_t repeat)`

- **Purpose**: Start a timer (calling again resets the schedule).
- **Parameters**:
  - `handle` (`io`): Initialized timer handle.
  - `cb` (`in`): Callback with prototype `void dm_timer_cb(dm_timer_st *handle)`.
  - `timeout` (`in`): Initial firing delay in **milliseconds**.
  - `repeat` (`in`): Repeat interval in **milliseconds**; `0` = one-shot.
- **Returns**: `0` on success; negative error code on failure.
- **Example**:

```c
dm_timer_start(&timer, on_timer, 100, 50);   /* start after 100ms, repeat every 50ms */
```

- **Notes**: Timers are ordered in a **min-heap**, so firing order follows expiration time regardless of start order.

### `int dm_timer_stop(dm_timer_st *handle)`

- **Purpose**: Stop a timer (callback will not fire).
- **Parameters**: `handle` (`io`): Timer handle.
- **Returns**: `0` on success; `DM_EBUSY` if not running.

### `int dm_timer_again(dm_timer_st *handle)`

- **Purpose**: Restart the timer using its `repeat` interval (commonly used for watchdogs / periodic tasks).
- **Parameters**: `handle` (`io`): Timer handle.
- **Returns**: `0` on success.

### `void dm_timer_set_repeat(dm_timer_st *handle, uint64_t repeat)`

- **Purpose**: Set the repeat interval (in milliseconds).
- **Parameters**: `handle` (`io`): Timer handle; `repeat` (`in`): New interval.

### `uint64_t dm_timer_get_repeat(const dm_timer_st *handle)`

- **Purpose**: Read the repeat interval (in milliseconds).
- **Parameters**: `handle` (`in`): Timer handle.
- **Returns**: Current repeat interval in milliseconds.

---

## 4. idle / prepare / check

These three handles **run on every loop iteration** in order: `idle(2) → prepare(3) → check(5)`:

- `idle`: Background work when nothing else is pending; **while active, poll does not sleep (spins CPU)** — suited only for short-lived low-priority tasks.
- `prepare`: Runs right before I/O polling.
- `check`: Runs right after I/O polling to finalize iteration work.

Below uses `idle` as the template; replace the prefix with `prepare` or `check` for the others.

### `int dm_idle_init(dm_loop_st *loop, dm_idle_st *handle)`

- **Purpose**: Initialize an idle handle.
- **Parameters**: `loop` (`in`): Event loop; `handle` (`out`): Handle.
- **Returns**: `0` on success.

### `int dm_idle_start(dm_idle_st *handle, dm_idle_cb cb)`

- **Purpose**: Start an idle handle (callback prototype `void dm_idle_cb(dm_idle_st *handle)`).
- **Parameters**: `handle` (`io`): Handle; `cb` (`in`): Callback.
- **Returns**: `0` on success.
- **Example**:

```c
dm_idle_init(&loop, &idle);
dm_idle_start(&idle, on_idle);   /* runs every tick until dm_idle_stop */
```

- **Notes**: Keeping an `idle` handle active long-term burns CPU; use `prepare`/`check` to run per-iteration hooks without busy-spinning.

---

## 5. async (Cross-Thread Wakeup)

### `int dm_async_init(dm_loop_st *loop, dm_async_st *async, dm_async_cb async_cb)`

- **Purpose**: Initialize an async handle (callback `void dm_async_cb(dm_async_st *handle)`).
- **Parameters**:
  - `loop` (`in`): Event loop (the callback executes on this loop's thread).
  - `async` (`out`): Handle.
  - `async_cb` (`in`): Wakeup callback.
- **Returns**: `0` on success.

### `int dm_async_send(dm_async_st *async)`

- **Purpose**: Wake up the event-loop thread (thread-safe; callable from any thread).
- **Parameters**: `async` (`io`): Async handle.
- **Returns**: `0` on success.
- **Example**:

```c
/* worker thread: */
dm_async_send(&g_async);      /* triggers on_async on the loop thread */
```

- **Notes**: Multiple calls before the callback runs may be **coalesced** into a single callback invocation; backed by an atomic pending flag + eventfd/pipe wakeup channel (same mechanism as thread-pool `wq_async`).

---

## 6. Stream I/O (Shared by TCP / pipe)

### `int dm_read_start(dm_stream_st *stream, dm_alloc_cb alloc_cb, dm_read_cb read_cb)`

- **Purpose**: Start reading from a stream.
- **Parameters**:
  - `stream` (`io`): Stream handle (compatible with TCP and pipe).
  - `alloc_cb` (`in`): Callback that allocates read buffers.
  - `read_cb` (`in`): Callback invoked when data/EOF/error arrives.
- **Returns**: `0` on success; `DM_EBUSY` if the handle is closing.

### `int dm_read_stop(dm_stream_st *stream)`

- **Purpose**: Stop reading from a stream.
- **Parameters**: `stream` (`io`): Stream handle.
- **Returns**: `0` on success.

### `int dm_write(dm_write_st *req, dm_stream_st *handle, const dm_buf_st bufs[], unsigned int nbufs, dm_write_cb cb)`

- **Purpose**: Write data buffers to a stream.
- **Parameters**:
  - `req` (`out`): Write request (one-shot; wait for completion before reusing).
  - `handle` (`io`): Stream handle.
  - `bufs` (`in`): Array of buffer descriptors.
  - `nbufs` (`in`): Number of buffers.
  - `cb` (`in`): Completion callback `void dm_write_cb(dm_write_st *req, int status)`.
- **Returns**: `0` on success.
- **Notes**: Returns once queued; completion means the OS accepted the write, **not that the peer has received it**. Free user buffers yourself after completion.

### `int dm_shutdown(dm_shutdown_st *req, dm_stream_st *handle, dm_shutdown_cb cb)`

- **Purpose**: Gracefully shut down the write half of a stream (sends FIN).
- **Parameters**: `req` (`out`): Shutdown request; `handle` (`io`): Stream; `cb` (`in`): Completion callback.
- **Returns**: `0` on success.

### Read & Buffer Allocation Convention

```c
/* alloc_cb: libuv asks you to allocate a read buffer */
void alloc_buffer(dm_handle_st *h, size_t suggested, dm_buf_st *buf)
{
  buf->base = dm_malloc(suggested ? suggested : 1);
  buf->len  = suggested;
}

/* read_cb: nread < 0 means error/EOF; > 0 is bytes read */
void on_read(dm_stream_st *s, ssize_t nread, const dm_buf_st *buf)
{
  if (nread > 0) { /* process first nread bytes of buf->base */ }
  if (nread < 0)  { dm_close((dm_handle_st *)s, NULL); }   /* EOF/error */
  dm_free(buf->base);
}
```

---

## 7. TCP

### `int dm_tcp_init(dm_loop_st *loop, dm_tcp_st *handle)`

- **Purpose**: Initialize a TCP handle.
- **Parameters**: `loop` (`in`): Event loop; `handle` (`out`): Handle.
- **Returns**: `0` on success.

### `int dm_tcp_bind(dm_tcp_st *handle, const struct sockaddr *addr, unsigned int flags)`

- **Purpose**: Bind a TCP handle to a local address.
- **Parameters**: `handle` (`io`): TCP handle; `addr` (`in`): `sockaddr` (IPv4/IPv6); `flags` (`in`): e.g., `DM_TCP_IPV6ONLY`, `0` = default.
- **Returns**: `0` on success; `DM_EADDRINUSE` if the address is already bound.

### `int dm_listen(dm_stream_st *stream, int backlog, dm_connection_cb cb)`

- **Purpose**: Start listening for incoming connections.
- **Parameters**: `stream` (`io`): Bound TCP stream; `backlog` (`in`): Pending queue length; `cb` (`in`): New connection callback `void dm_connection_cb(dm_stream_st *server, int status)`.
- **Returns**: `0` on success.
- **Notes**: You **must call `dm_tcp_accept`** inside the callback using a **separate initialized handle** per connection (accepting into an already-connected handle returns `DM_EBUSY`).

### `int dm_tcp_accept(dm_tcp_st *server, dm_tcp_st *client)`

- **Purpose**: Accept an incoming connection.
- **Parameters**: `server` (`io`): Listening handle; `client` (`out`): Newly initialized client handle.
- **Returns**: `0` on success; `DM_EAGAIN` if no connection is pending.

### `int dm_tcp_connect(dm_connect_st *req, dm_tcp_st *handle, const struct sockaddr *addr, dm_connect_cb cb)`

- **Purpose**: Initiate an outbound TCP connection.
- **Parameters**: `req` (`out`): Connect request; `handle` (`io`): TCP handle; `addr` (`in`): Target address; `cb` (`in`): Completion callback `void dm_connect_cb(dm_connect_st *req, int status)`.
- **Returns**: `0` on successful async submission; non-zero `status` in callback indicates connection failure.

### `int dm_tcp_nodelay(dm_tcp_st *handle, int enable)`

- **Purpose**: Toggle `TCP_NODELAY` (disables Nagle's algorithm to lower small-packet latency).
- **Parameters**: `handle` (`io`): TCP handle; `enable` (`in`): `1` enable / `0` disable.
- **Returns**: `0` on success.

### Server / Client Example

```c
/* Server */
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

See `test/demo/clent-server.c` for a full TCP relay example.

---

## 8. pipe

### `int dm_pipe(dm_file fds[2], int read_flags, int write_flags)`

- **Purpose**: Create an OS anonymous pipe.
- **Parameters**: `fds` (`out`): `fds[0]` read end, `fds[1]` write end; `read_flags`/`write_flags` (`in`): e.g., `DM_NONBLOCK_PIPE`, `0` = default.
- **Returns**: `0` on success.

### `int dm_pipe_init(dm_loop_st *loop, dm_pipe_st *handle, int ipc)`

- **Purpose**: Initialize a pipe handle.
- **Parameters**: `loop` (`in`): Event loop; `handle` (`out`): Pipe handle; `ipc` (`in`): Enable handle-passing over IPC (`1` or `0`).
- **Returns**: `0` on success.

### `int dm_pipe_open(dm_pipe_st *handle, dm_file file)`

- **Purpose**: Attach an existing OS file descriptor to a pipe handle.
- **Parameters**: `handle` (`io`): Pipe handle; `file` (`in`): File descriptor.
- **Returns**: `0` on success.

### `void dm_pipe_connect(dm_connect_st *req, dm_pipe_st *handle, const char *name, dm_connect_cb cb)`

- **Purpose**: Connect to a Unix domain socket or Windows named pipe.
- **Parameters**: `req` (`out`): Connect request; `handle` (`io`): Pipe handle; `name` (`in`): Path; `cb` (`in`): Completion callback.

### Example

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

- **Purpose**: Initialize a signal handle.
- **Parameters**: `loop` (`in`): Event loop; `handle` (`out`): Signal handle.
- **Returns**: `0` on success.

### `int dm_signal_start(dm_signal_st *handle, dm_signal_cb cb, int signum)`

- **Purpose**: Register a signal handler.
- **Parameters**: `handle` (`io`): Signal handle; `cb` (`in`): Callback `void dm_signal_cb(dm_signal_st *handle, int signum)`; `signum` (`in`): Signal number (e.g., `SIGINT`, `SIGTERM`).
- **Returns**: `0` on success; `DM_EINVAL` if invalid/already started.
- **Example**:

```c
dm_signal_start(&sig, on_sig, SIGINT);   /* runs on loop thread; safe to call dm_stop */
```

---

## 10. Common Handle Operations (Close & Reference Counting)

### `void dm_close(dm_handle_st *handle, dm_close_cb close_cb)`

- **Purpose**: Schedule a handle for closing (**deferred release**).
- **Parameters**: `handle` (`io`): Any handle; `close_cb` (`in`): Close callback `void dm_close_cb(dm_handle_st *handle)` (may be `NULL`).
- **Notes**: Actual teardown runs during the loop's **closing phase**; free heap-allocated handle memory inside `close_cb` to avoid use-after-free. **Every initialized handle must be closed**, or the loop will not exit.

### `int dm_is_closing(const dm_handle_st *handle)`

- **Purpose**: Query whether a handle is closing or closed.
- **Parameters**: `handle` (`in`): Handle.
- **Returns**: `1` if closing/closed, `0` otherwise.

### `void dm_ref(dm_handle_st *handle)` / `void dm_unref(dm_handle_st *handle)`

- **Purpose**: Control whether a handle keeps the event loop alive (referenced by default).
- **Parameters**: `handle` (`io`): Handle.
- **Notes**: An unreferenced handle **still runs** while the loop is active, but will not prevent the loop from exiting on its own (useful for background heartbeats).

---

## 11. Filesystem

Common `dm_fs_*` conventions:

- **`cb == NULL` (synchronous)**: Executes immediately and blocks, returning the result directly (e.g., fd or byte count).
- **`cb != NULL` (asynchronous)**: Returns `0` immediately; completion result arrives in `req->result`.
- Callback prototype: `void dm_fs_cb(dm_fs_st *req)`; `req->result` holds the result or negative error code.
- Internal pattern: `INIT` → `PATH` → `POST` (runs inline synchronously, or dispatches to the thread pool asynchronously).

### `int dm_fs_open(dm_loop_st *loop, dm_fs_st *req, const char *path, int flags, int mode, dm_fs_cb cb)`

- **Purpose**: Open or create a file.
- **Parameters**: `loop` (`in`): Loop; `req` (`out`): Request; `path` (`in`): Path; `flags` (`in`): `O_RDONLY`/`O_WRONLY`/`O_CREAT`, etc.; `mode` (`in`): Permissions (e.g., `0644`); `cb` (`in`): Callback or `NULL`.
- **Returns**: File descriptor synchronously; `0` asynchronously.

```c
/* Synchronous */
dm_file fd = dm_fs_open(&loop, &req, "a.txt", O_WRONLY | O_CREAT, 0644, NULL);

/* Asynchronous */
void on_open(dm_fs_st *req)
{
  dm_fs_close(&loop, req, (dm_file)req->result, NULL);
}
dm_fs_open(&loop, &req, "a.txt", O_WRONLY | O_CREAT, 0644, on_open);
```

> Never pass `NULL` for slow filesystem operations on the event-loop thread (it will block the loop).

### `int dm_fs_close(dm_loop_st *loop, dm_fs_st *req, dm_file file, dm_fs_cb cb)`

- **Purpose**: Close a file descriptor.
- **Parameters**: `loop` (`in`); `req` (`out`); `file` (`in`): fd; `cb` (`in`): Callback or `NULL`.
- **Returns**: `0` on success.

### `int dm_fs_read(dm_loop_st *loop, dm_fs_st *req, dm_file file, const dm_buf_st bufs[], unsigned int nbufs, int64_t offset, dm_fs_cb cb)`

- **Purpose**: Read from a file.
- **Parameters**: `bufs` (`in`): Read buffers (`base`/`len` pre-populated); `offset` (`in`): File offset (`-1` = current position); remaining parameters as above.
- **Returns**: Bytes read (or negative error) synchronously; `0` asynchronously with result in `req->result`.

### `int dm_fs_write(dm_loop_st *loop, dm_fs_st *req, dm_file file, const dm_buf_st bufs[], unsigned int nbufs, int64_t offset, dm_fs_cb cb)`

- **Purpose**: Write to a file. Parameters match `dm_fs_read`; returns bytes written synchronously.

### `int dm_fs_stat(dm_loop_st *loop, dm_fs_st *req, const char *path, dm_fs_cb cb)`

- **Purpose**: Query file metadata; results are written to `req->statbuf`.

### `int dm_fs_mkdir(dm_loop_st *loop, dm_fs_st *req, const char *path, int mode, dm_fs_cb cb)`

- **Purpose**: Create a directory (`mode` (`in`): permissions).

### `int dm_fs_unlink(dm_loop_st *loop, dm_fs_st *req, const char *path, dm_fs_cb cb)`

- **Purpose**: Remove a file.

---

## 12. Thread Pool (`queue_work`)

### `int dm_queue_work(dm_loop_st *loop, dm_work_st *req, dm_work_cb work_cb, dm_after_work_cb after_work_cb)`

- **Purpose**: Offload blocking or CPU-heavy work to the thread pool so the event loop never stalls.
- **Parameters**:
  - `loop` (`in`): Event loop.
  - `req` (`out`): Work request (wait for completion before reusing).
  - `work_cb` (`in`): `void dm_work_cb(dm_work_st *req)`, runs on a **thread-pool worker thread**.
  - `after_work_cb` (`in`): `void dm_after_work_cb(dm_work_st *req, int status)`, runs back on the **event-loop thread**.
- **Returns**: `0` on success.
- **Example**:

```c
void work(dm_work_st *req)          { /* thread pool: CPU-intensive or blocking work */ }
void after(dm_work_st *req, int st) { /* loop thread: finalize and reply */ }
dm_queue_work(&loop, &req, work, after);
```

- **Notes**: **Never** call non-thread-safe `dm_*` loop APIs inside `work_cb`; a non-zero `status` in `after_work_cb` indicates cancellation or failure.

### `int dm_cancel(dm_req_st *req)`

- **Purpose**: Cooperatively cancel a pending request (work/fs/DNS only).
- **Parameters**: `req` (`io`): Request.
- **Returns**: `0` on success; **`DM_EBUSY` if already started**.
- **Notes**: Only cancels requests that have been submitted but not yet picked up by a worker thread; canceled requests deliver `DM_ECANCELED` to `after_work_cb`.

---

## 13. DNS

### `int dm_getaddrinfo(dm_loop_st *loop, dm_getaddrinfo_st *req, dm_getaddrinfo_cb cb, const char *node, const char *service, const struct addrinfo *hints)`

- **Purpose**: Asynchronously resolve hostnames and services.
- **Parameters**: `loop` (`in`); `req` (`out`); `cb` (`in`): `void dm_getaddrinfo_cb(dm_getaddrinfo_st *req, int status, struct addrinfo *res)`; `node` (`in`): Hostname or IP; `service` (`in`): Service name or port; `hints` (`in`): Filter criteria or `NULL`.
- **Returns**: `0` on success.
- **Notes**: Always free `res` with `dm_freeaddrinfo(res)`.

### `void dm_freeaddrinfo(struct addrinfo *ai)`

- **Purpose**: Free the address list returned by `dm_getaddrinfo`.

---

## 14. Threads & Synchronization

### `int dm_thread_create(dm_thread_t *tid, dm_thread_cb entry, void *arg)`

- **Purpose**: Spawn a new OS thread.
- **Parameters**: `tid` (`out`): Thread handle; `entry` (`in`): Entry function `void dm_thread_cb(void *arg)`; `arg` (`in`): Context pointer passed to the thread.
- **Returns**: `0` on success.

### `int dm_thread_join(dm_thread_t *tid)`

- **Purpose**: Wait for a thread to terminate.
- **Parameters**: `tid` (`io`): Thread handle.
- **Returns**: `0` on success.
- **Example**:

```c
void worker(void *arg) { (void)arg; /* heavy work */ }
dm_thread_t tid;
dm_thread_create(&tid, worker, NULL);
dm_thread_join(&tid);
```

### `dm_thread_t dm_thread_self(void)`

- **Purpose**: Return the current thread identifier (64-bit `HANDLE` on Windows; print with `%p`).

### Mutexes

```c
int dm_mutex_init(dm_mutex_t *handle);      /* initialize, 0 on success */
void dm_mutex_lock(dm_mutex_t *handle);     /* acquire lock */
void dm_mutex_unlock(dm_mutex_t *handle);   /* release lock */
```

- `dm_mutex_init_recursive(dm_mutex_t *handle)`: Recursive (re-entrant) mutex.

---

## 15. Utility Functions

### `uint64_t dm_hrtime(void)`

- **Purpose**: High-resolution monotonic clock in nanoseconds (for benchmarking/timing).
- **Returns**: Monotonic nanoseconds.
- **Example**:

```c
uint64_t t0 = dm_hrtime();
/* ... */
printf("elapsed %llu ms\n", (unsigned long long)((dm_hrtime() - t0) / 1000000));
```

### `const char *dm_errno_str(int err)`

- **Purpose**: Convert an error code to a human-readable string (**single unified entry point**).
- **Notes**: Covers both DM core error codes and libuv error codes. Always use this instead of calling `dm_strerror` directly (which covers libuv only). Use `dm_strerror_r` when thread-safe buffering is needed.

### `unsigned int dm_uv_version(void)` / `const char *dm_uv_version_string(void)`

- **Purpose**: Return the vendored libuv version (packed integer / string), independent of DM's own version.

---

## 16. Callback Reference

| Callback | Prototype | Triggered When |
| --- | --- | --- |
| `dm_alloc_cb` | `void (dm_handle_st *h, size_t suggested, dm_buf_st *buf)` | Allocating a buffer before a stream read |
| `dm_read_cb` | `void (dm_stream_st *s, ssize_t nread, const dm_buf_st *buf)` | Data read, EOF, or read error |
| `dm_write_cb` | `void (dm_write_st *req, int status)` | Write request completed |
| `dm_connection_cb` | `void (dm_stream_st *server, int status)` | Incoming connection ready to accept |
| `dm_connect_cb` | `void (dm_connect_st *req, int status)` | Outbound connect completed |
| `dm_timer_cb` | `void (dm_timer_st *handle)` | Timer expired |
| `dm_idle_cb` | `void (dm_idle_st *handle)` | Each loop `idle` phase |
| `dm_async_cb` | `void (dm_async_st *handle)` | Async wakeup received |
| `dm_signal_cb` | `void (dm_signal_st *handle, int signum)` | OS signal received |
| `dm_work_cb` | `void (dm_work_st *req)` | Running on a thread-pool worker |
| `dm_after_work_cb` | `void (dm_work_st *req, int status)` | Completed and returned to loop thread |
| `dm_fs_cb` | `void (dm_fs_st *req)` | Filesystem op done (`req->result` holds result) |
| `dm_close_cb` | `void (dm_handle_st *handle)` | Handle fully closed and safe to free |

A non-zero `status` / `req->result` in callbacks is a negative error code; inspect it with `dm_errno_str`.

---

## 17. DM Native Extensions (Not libuv Adapters)

| Function | Purpose |
| --- | --- |
| `dm_version` / `dm_version_string` / `dm_version_hex` | DM's own version (independent of libuv) |
| `dm_hello(void)` | Smoke-test startup banner |
| `dm_loop_configure(loop, option, ...)` | Hand-written adapter for libuv's sole variadic function |
| `dm_malloc` / `dm_free` / `dm_calloc` / `dm_realloc` / `dm_reallocf` | DM memory interface (default SLUB allocator; overridable via `dm_replace_allocator`) |
| `dm_codec_encode_*` / `dm_codec_decode_*` / `dm_codec_encode` / `dm_codec_decode` | Byte-stream codec (fixed **network big-endian**; primitive types + scenario dispatch table) |

Codec example (custom struct, fixed big-endian network byte order):

```c
dm_codec_init(&codec, buf, sizeof(buf));   /* no endianness param; always big-endian */

/* Style A: Composition — write encode/decode functions combining primitive codecs */
static int person_encode(dm_codec_t *c, const person_t *p)
{
  int r = dm_codec_encode_string(c, p->name);
  if (r != DM_SUCCESS) return r;
  return dm_codec_encode_uint8(c, p->age);
}

/* Style B: Scenario Table — register struct codecs by scenario enum */
dm_codec_register(DM_CODEC_MSG, msg_encode, msg_decode);
dm_codec_encode(&codec, DM_CODEC_MSG, &msg);
```

---

## 18. FAQ

1. **Loop does not exit / `dm_loop_close` returns `DM_EBUSY`**: One or more handles have not been passed to `dm_close` (or requests are still in flight).
2. **Preventing a background handle from keeping the loop alive**: Call `dm_unref`.
3. **Accessing freed memory in callbacks**: `dm_close` is asynchronous; free heap handles inside `close_cb`, never immediately after calling `dm_close`.
4. **Read buffer leaks**: Buffers delivered to `dm_read_cb` were allocated in `alloc_cb`; remember to call `dm_free`.
5. **Cleaning test artifacts**: `python build.py test clean` cleans all test modules by default.
