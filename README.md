# Forge standard library

String views, builders, mutexes, native threads and commands use opaque int64
 tokens. Older SDK headers and generated C are incompatible. Regenerate C and
rebuild all clients with matching headers and libraries. Views borrow their
source bytes: resetting either arena invalidates them. Callers must keep
non-arena sources alive. Pins protect lifetime, not concurrent mutation.

Received text has two forms. `fr_fs_read`, `fr_fs_list_dir`, `fr_tcp_recv`,
`fr_udp_recv`, `fr_http_get` and `fr_http_post` return malloc'd memory that C
callers free. The matching `*_text` functions and `fr_tcp_recv_some` return
memory in the current arena: never free it; it lasts until the arena is reset
(`str_reset_arena`) or its owner is torn down. Nothing reclaims it earlier.
Arena text ends at the first NUL byte, so binary data is not supported.

`fr_doc_get`, `fr_http_req_method`, `fr_http_req_path`, `fr_http_req_body`,
`fr_udp_peer`, `fr_proc_output`, `fr_proc_stdout`, `fr_proc_stderr`,
`fr_lsp_read_message` and `fr_lsp_message` return borrowed storage that a later
call overwrites or frees; do not free it. Their `*_text` forms
(`fr_lsp_read_message_text` for the reader) return an arena copy that stays
valid across those calls: empty for a missing value, NULL if the arena cannot
allocate. Forge code calls the `*_text` forms.

`fr_tcp_recv` reads until EOF and returns NULL past 8 MiB. `fr_tcp_recv_some(sock, max_bytes)`
performs one receive of at most `max_bytes`, clamped to 8 MiB: empty only on
EOF; NULL on error, a nonpositive size, or a chunk containing NUL (that whole
chunk is consumed).

`fr_http_exchange` (wrapped as `http_client.http_request` in `forge/http_client.fg`),
`fr_http_get` and `fr_http_post` share one HTTP/1.1 client with an 8 MiB response
limit (status line and headers included), Content-Length, chunked and
close-delimited decoding, hostname and IPv6 resolution via `getaddrinfo` with
address fallback, one total deadline, mandatory OpenSSL certificate and hostname
verification with SNI for `https://` (or `Err` when TLS is disabled), and no
redirect following. Direct coroutine calls to `http_client.http_request` and
`http_exchange` run on the 16-thread offload pool and suspend; calls in helper
functions or `native main` block the calling thread (including `getaddrinfo`).

Sockets, HTTP servers and HTTP requests stay plain integers, but `tcp_*`,
`udp_*` and `http_*` accept only a number that the library opened as the kind the
call expects. Any other number gives the call's usual failure value, and close
does nothing. Listen and bind take ports 0 to 65535; connect and send take 1 to
65535. C code that opens its own stream socket or listener registers it with
`fr_tcp_adopt(fd, FR_TCP_STREAM)` or `fr_tcp_adopt(fd, FR_TCP_LISTENER)`.
`fr_http_accept` takes such a listener over, after which only
`fr_http_server_close` closes it. Close registered sockets through the library:
a raw `close` leaves a stale entry.

These checks catch the wrong kind, not a stale number. The system reuses
descriptor numbers, so a number kept after close is accepted again once a new
socket of the same kind receives it. A close that races another call on the same
socket has the same effect. Do not use a socket after closing it. Telling the two
apart needs generation-checked handles (ownership plan, task 11).

Modules written in Forge live in `forge/NAME.fg` and install to
`share/forge/std`, where the compiler finds them for `import NAME;`. They have no C
interface. The compiler build copies them into its SDK.

Independent native C library extracted from [Forge](https://github.com/forge-language/forge)
commit `725aefb`. Apache-2.0; bundled third-party files keep their original notices.

```sh
cmake -S . -B build -DFORGE_RUNTIME_SOURCE_DIR=../forge-runtime
cmake --build build -j2
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$PWD/build/install"
```

Consume an installed package with `find_package(ForgeStd CONFIG REQUIRED)` and
link `ForgeStd::stdlib`. Headers install under `include/` and archives under `lib/`.

The standard library depends on ForgeRuntime. Set `FORGE_RUNTIME_SOURCE_DIR` for a
local runtime checkout, install ForgeRuntime into `CMAKE_PREFIX_PATH`, or let
FetchContent obtain the commit pinned in `cmake/dependencies.cmake`.

OpenCL, io_uring and OpenSSL are optional. Disable them with `FORGE_ENABLE_GPU`,
`FORGE_ENABLE_IO_URING` and `FORGE_ENABLE_TLS`. Missing dependencies use the existing
runtime fallbacks. `lib/forge.link` records additional libraries for Forge's driver.

`fr_proc_run_cmd` (Forge `proc_run_cmd`) runs an `os_command` handle without a
shell and captures stdout, up to 1 MiB, for `fr_proc_output`. It borrows the
handle, so the caller still frees it, and returns `fr_os_command_run`'s exit
codes. `fr_proc_run` keeps its shell behavior and exit codes, but prints
`forge: warning: proc_run uses the shell; use os_command` to stderr once per
process. `fr_proc_output` returns the calling thread's last synchronous result.

`fr_json_get_string` and `fr_json_get_int` match only top-level object keys;
nested values and string contents are skipped. `fr_json_get_int` and
`fr_json_get_path_int` set `errno` to `EINVAL` and return 0 for a non-integer. A
result of 0 is therefore ambiguous. `fr_json_try_get_string`, `_int`, `_float` and
`_bool` validate the whole document first and report a malformed document, a
missing member, a wrong type and an unrepresentable value as separate codes.
`forge/json_value.fg` builds the Forge type `Json` on the same reader.

HTTP worker startup retains the original listening socket and its queued clients.
The listener remains exclusive before multi-worker serving begins. On Linux and
macOS, startup tries to enable port sharing and add worker listeners; if a bind
fails, workers share the original nonblocking listener. Other platforms retain
the original worker when additional listeners cannot be created. Allocation or
first-thread failure serves on the original socket in the caller. Port zero is
resolved to the actual bound port before creating additional listeners. Sharing
is enabled only after the first worker starts, so those early fallbacks keep an
exclusive listener. These servers and their detached-worker contexts have
process lifetime; this is not a
graceful shutdown API or a cross-platform throughput guarantee.

Every `http_serve_*` mode reads requests through one nonblocking table per
listener and hands workers only complete request heads. A head may be 8192 bytes
and must arrive, TLS handshake included, within 5 seconds of the accept; the
response must be read within 30 seconds. Slow clients therefore hold a table
entry, never a worker. A listener keeps 256 unfinished clients: a new one evicts
the oldest incomplete request, or the oldest unread response if none is
incomplete. Clients whose descriptor number is 4096 or higher are closed.
`http_serve_prepared` and `http_serve_ok` return once a response has been sent in
full and leave other clients pending for the next call. Request bodies are
ignored in these modes. `http_server_close` ends a serve call that accepts on the
calling thread; calls that started several accept threads do not return.

HTTP workers inherit the caller's CPU affinity rather than imposing a CPU-ID
mapping. With a matching runtime advertising
`FORGE_PLATFORM_HAS_AVAILABLE_CPU_COUNT`, automatic HTTP pool sizes use the
caller's allowed CPU count. Older pinned runtime headers retain the prior online
count fallback, without introducing an unresolved new runtime symbol. Explicit
thread counts retain their existing meaning. `thread_cpu_count()` continues to
report the runtime's online CPU count. `thread_pin()` is an explicit best-effort
Linux request, may replace an inherited mask, and ignores out-of-range int64 IDs
before narrowing them to C int. Placement success must be checked through the OS.
Actual pinning depends on the selected runtime; the older pinned Linux helper
remains a no-op.
Existing backend sizing rules still apply, including TLS's minimum and multiplier
and io_uring's multiplier; an affinity-aware input does not remove their deliberate
oversubscription.
