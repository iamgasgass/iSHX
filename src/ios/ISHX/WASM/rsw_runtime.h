//
//  rsw_runtime.h
//  iSHX
//
//  A rootshell-compatible WASM runtime: WASI Preview 1 programs, plus
//  rootshell's own host ABIs (`rootshell_socket_*`, `rootshell_terminal_*`),
//  as kitknox/rootshell's wasm/README.md documents them. It lets the
//  programs written for rootshell's local shell, siboot-pair.wasm first,
//  run unchanged from iSHX's shell: `./tool.wasm`.
//
//  Plain C on top of wasm3, with no iOS dependency, so it also builds and is
//  tested on Linux (Tests/rsw_test.c). What only an app can do (Bonjour,
//  notifications, the clipboard) comes in through `rsw_host`.
//

#ifndef RSW_RUNTIME_H
#define RSW_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// What the app does for the program.
typedef struct rsw_host {
    void *ctx;

    /// Publish a Bonjour service that points at `port` on this device.
    /// `type` is "_name._tcp", `txt` the raw TXT rdata (length-prefixed
    /// strings). Returns a handle for `withdraw`, or NULL with `err` set.
    ///
    /// Programs written for rootshell announce themselves with a raw mDNS
    /// packet to 224.0.0.251:5353, which rootshell may send because it holds
    /// Apple's multicast entitlement. An app signed with a free account has no
    /// such entitlement, so the runtime reads the announcement and has the
    /// system publish the same records instead (it needs the type declared in
    /// Info.plist NSBonjourServices). A goodbye (TTL 0) withdraws it.
    void *(*advertise)(void *ctx, const char *instance, const char *type,
                       uint16_t port, const uint8_t *txt, uint16_t txt_len,
                       char *err, size_t err_len);
    void (*withdraw)(void *ctx, void *handle);

    /// OSC 777 `notify;title;body`, which rootshell's terminal turns into a
    /// notification.
    void (*notify)(void *ctx, const char *title, const char *body);

    /// OSC 52 `c;<base64>`: put the decoded text on the clipboard.
    void (*copy)(void *ctx, const char *text, size_t len);

    /// OSC 1337 `OpenURL=:<base64>` (iTerm2's, which rootshell honours):
    /// open an http(s) link with iOS, in Safari. Other schemes never reach it.
    void (*open_url)(void *ctx, const char *url);

    /// rootshell_socket_tls_connect_host: a TLS connection to host:port,
    /// verified against the system's trust store, SNI = host. Returns a
    /// local stream socket that carries the plaintext both ways (the host
    /// pumps it to the TLS connection), or -1 with `*rs_errno` set to one
    /// of rootshell's errno values (14 refused, 73 timed out, 44 no such
    /// host, 29 anything else).
    int (*tls_connect)(void *ctx, const char *host, uint16_t port, int *rs_errno);

    /// rootshell_socket_bonjour_lookup: browse local. for `type`, resolve
    /// every instance, and write one line per instance,
    /// "<name>\t<host>\t<port>\t<addr>,<addr>...\n", whole lines only.
    /// Returns rootshell's errno (0, 2 EACCES, 42 ENOBUFS, 73 ETIMEDOUT).
    int (*bonjour_lookup)(void *ctx, const char *type, uint32_t timeout_ms,
                          char *out, size_t out_max, size_t *out_len);

    /// The program created (kind 'c'), removed ('r') or renamed ('m', from
    /// `path` to `path2`) something under the sandbox root. Paths are
    /// relative to the root. iSHX keeps the guest's file list in step.
    void (*fs_changed)(void *ctx, char kind, const char *path, const char *path2, int is_dir);
} rsw_host;

typedef struct rsw_options {
    const uint8_t *wasm;
    size_t wasm_len;

    int argc;
    const char *const *argv;
    int envc;
    const char *const *envp;

    /// The sandbox root, preopened as "/" (rootshell's document directory;
    /// in iSHX the shell's working directory). Paths cannot leave it.
    int root_dirfd;

    int in_fd;   // -1: stdin reads as end of file
    int out_fd;
    int err_fd;

    const rsw_host *host;

    /// Set non-zero from any thread to stop the program: every blocking call
    /// wakes within a quarter of a second and the program ends with 130.
    volatile int *abort_flag;

    /// When the program starts listening on this TCP port (0: never), print
    /// `stop_message` and end it with exit status 0. iSHX uses it for
    /// siboot-pair's hand-off to Open Minis on 61207, which has no one to
    /// hand off to: siboot runs in the same app and reads the file directly.
    uint16_t stop_on_listen_port;
    const char *stop_message;
} rsw_options;

/// Runs the module's `_start`. Returns the program's exit status, or -1 when
/// the module can't be loaded or traps, with the reason in `err`.
int rsw_run(const rsw_options *options, char *err, size_t err_len);

/// True when `data` begins with the WASM magic number.
int rsw_is_wasm(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* RSW_RUNTIME_H */
