/*
 * filex -- receive files from an AstroBox plugin and keep them on the watch.
 *
 * The transport is CanopusConnect, the module<->plugin channel that shares the
 * Supervisor's L2 0x43 stream without touching the Manager's state. One message
 * is one frame of at most CANOPUS_CONNECT_DATA_MAX (480) bytes, so a file
 * arrives as BEGIN, a run of DATA frames, then END. The protocol is a byte
 * stream the plugin builds; it is not CPC2 and never goes through the install
 * queue.
 *
 * Files land in <module data dir>/files/. Relative paths are resolved by the
 * Supervisor against the module's private directory, so nothing here needs an
 * absolute path or a directory that may not exist.
 */
#include "canopus_abi.h"
#include "canopus_services.h"
#include "canopus_ui.h"
#include "canopus_module_entry.h"

#include <stddef.h>
#include <stdint.h>

#define FILEX_VERSION "0.1.0"
#define FILEX_DIR "files"

/* Frames the plugin sends. */
#define FILEX_OP_BEGIN 1u
#define FILEX_OP_DATA 2u
#define FILEX_OP_END 3u
#define FILEX_OP_ABORT 4u
#define FILEX_OP_LIST 0x10u
#define FILEX_OP_DELETE 0x11u
#define FILEX_OP_PING 0x20u

/* Ack status codes. Everything the plugin needs to decide whether to continue. */
#define FILEX_OK 0u
#define FILEX_ERR_IDLE 1u
#define FILEX_ERR_IO 2u
#define FILEX_ERR_SIZE 3u
#define FILEX_ERR_NAME 4u
#define FILEX_ERR_ARG 5u

#define FILEX_NAME_MAX 48u
#define FILEX_PATH_MAX 96u
#define FILEX_LIST_MAX 8u
#define FILEX_ACK_BYTES 9u

struct filex_state {
    const struct canopus_context_v1 *ctx;
    int listening;
    /* Active transfer. fd is -1 whenever nothing is being written. */
    int32_t fd;
    uint32_t size;
    uint32_t written;
    char name[FILEX_NAME_MAX + 1u];
    char path[FILEX_PATH_MAX];
    /* Last finished transfer, shown on the page and in the status row. */
    uint32_t done_bytes;
    uint32_t done_count;
    uint8_t last_status;
    /* Page bookkeeping: the UI context is only valid between on_open and
     * on_close, so it is never retained past that window. */
    uint8_t opened;
    uint8_t render_failed;
};

static struct filex_state s_state;

static uint32_t fx_len(const char *s, uint32_t cap)
{
    uint32_t n = 0u;
    if (s == 0) return 0u;
    while (n < cap && s[n] != '\0') n++;
    return n;
}

static void fx_copy(char *out, uint32_t cap, const char *in, uint32_t n)
{
    uint32_t i;
    if (n >= cap) n = cap - 1u;
    for (i = 0u; i < n; i++) out[i] = in[i];
    out[n] = '\0';
}

/* A name becomes a path component under files/, so it may not escape: no
 * separators, no dot-leading names, and nothing the FS would treat specially. */
static int fx_name_ok(const uint8_t *name, uint32_t len)
{
    uint32_t i;
    if (len == 0u || len > FILEX_NAME_MAX) return 0;
    if (name[0] == '.') return 0;
    for (i = 0u; i < len; i++) {
        uint8_t c = name[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
            continue;
        return 0;
    }
    return 1;
}

static uint32_t fx_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void fx_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void fx_reply(uint8_t status, uint32_t written, uint32_t size)
{
    uint8_t frame[FILEX_ACK_BYTES];
    const struct canopus_context_v1 *ctx = s_state.ctx;
    if (ctx == 0 || ctx->connect == 0 || ctx->connect->send == 0) return;
    frame[0] = status;
    fx_put_u32(frame + 1u, written);
    fx_put_u32(frame + 5u, size);
    (void)ctx->connect->send(ctx, CANOPUS_CONNECT_BINARY, frame, sizeof(frame));
}

static void fx_reply_text(const char *text)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    uint32_t n;
    if (ctx == 0 || ctx->connect == 0 || ctx->connect->send == 0) return;
    n = fx_len(text, 4096u);
    (void)ctx->connect->send(ctx, CANOPUS_CONNECT_TEXT, text, n);
}

static void fx_discard_transfer(void)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    if (s_state.fd >= 0 && ctx != 0 && ctx->fs != 0 && ctx->fs->close != 0)
        (void)ctx->fs->close(ctx, s_state.fd);
    s_state.fd = -1;
    /* A partial file is worse than none: the size check would fail on the next
     * attempt and the leftover bytes would still occupy the partition. */
    if (s_state.path[0] != '\0' && ctx != 0 && ctx->fs != 0 &&
        ctx->fs->remove != 0)
        (void)ctx->fs->remove(ctx, s_state.path);
    s_state.path[0] = '\0';
    s_state.name[0] = '\0';
    s_state.size = 0u;
    s_state.written = 0u;
}

static int fx_begin(const uint8_t *data, uint32_t len)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    uint32_t name_len, size, used;
    if (ctx == 0 || ctx->fs == 0 || ctx->fs->open == 0) return -1;
    if (len < 6u) {
        fx_reply(FILEX_ERR_ARG, 0u, 0u);
        return 0;
    }
    name_len = data[0];
    if (name_len == 0u || len != 1u + name_len + 4u ||
        !fx_name_ok(data + 1u, name_len)) {
        fx_reply(FILEX_ERR_NAME, 0u, 0u);
        return 0;
    }
    size = fx_u32(data + 1u + name_len);
    if (size == 0u) {
        fx_reply(FILEX_ERR_SIZE, 0u, 0u);
        return 0;
    }
    if (s_state.fd >= 0) fx_discard_transfer();
    fx_copy(s_state.name, sizeof(s_state.name), (const char *)(data + 1u), name_len);
    used = 0u;
    for (uint32_t i = 0u; FILEX_DIR[i] != '\0' && used + 1u < sizeof(s_state.path); i++)
        s_state.path[used++] = FILEX_DIR[i];
    if (used + 1u < sizeof(s_state.path)) s_state.path[used++] = '/';
    for (uint32_t i = 0u; i < name_len && used + 1u < sizeof(s_state.path); i++)
        s_state.path[used++] = (char)data[1u + i];
    s_state.path[used] = '\0';
    /* Relative path: the Supervisor creates the module data dir and resolves
     * this under it, so files/ has to exist first. */
    if (ctx->fs->mkdir != 0) (void)ctx->fs->mkdir(ctx, FILEX_DIR);
    s_state.fd = ctx->fs->open(ctx, s_state.path, CANOPUS_FS_WRITE);
    if (s_state.fd < 0) {
        s_state.path[0] = '\0';
        fx_reply(FILEX_ERR_IO, 0u, 0u);
        return 0;
    }
    s_state.size = size;
    s_state.written = 0u;
    fx_reply(FILEX_OK, 0u, size);
    return 0;
}

static int fx_data(const uint8_t *data, uint32_t len)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    uint32_t offset, chunk;
    if (len < 5u) {
        fx_reply(FILEX_ERR_ARG, s_state.written, s_state.size);
        return 0;
    }
    if (s_state.fd < 0) {
        fx_reply(FILEX_ERR_IDLE, 0u, 0u);
        return 0;
    }
    offset = fx_u32(data);
    chunk = len - 4u;
    /* Frames can be dropped or reordered on a lossy link; an offset that does
     * not continue the stream is fatal for this transfer rather than a silent
     * hole in the file. */
    if (offset != s_state.written || chunk > s_state.size - s_state.written) {
        fx_discard_transfer();
        fx_reply(FILEX_ERR_SIZE, 0u, 0u);
        return 0;
    }
    if (ctx == 0 || ctx->fs == 0 || ctx->fs->write == 0) {
        fx_discard_transfer();
        fx_reply(FILEX_ERR_IO, 0u, 0u);
        return 0;
    }
    {
        uint32_t done = 0u;
        while (done < chunk) {
            int32_t n = ctx->fs->write(ctx, s_state.fd, data + 4u + done, chunk - done);
            if (n <= 0 || (uint32_t)n > chunk - done) {
                fx_discard_transfer();
                fx_reply(FILEX_ERR_IO, 0u, 0u);
                return 0;
            }
            done += (uint32_t)n;
        }
    }
    s_state.written += chunk;
    return 0;
}

static int fx_end(void)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    uint32_t written, size;
    int32_t fd;
    if (s_state.fd < 0) {
        fx_reply(FILEX_ERR_IDLE, 0u, 0u);
        return 0;
    }
    fd = s_state.fd;
    s_state.fd = -1;
    written = s_state.written;
    size = s_state.size;
    if (ctx == 0 || ctx->fs == 0 || ctx->fs->close == 0) {
        fx_discard_transfer();
        fx_reply(FILEX_ERR_IO, 0u, 0u);
        return 0;
    }
    if (ctx->fs->close(ctx, fd) != 0 || written != size) {
        fx_discard_transfer();
        fx_reply(FILEX_ERR_SIZE, written, size);
        return 0;
    }
    s_state.done_bytes = written;
    s_state.done_count += 1u;
    s_state.last_status = FILEX_OK;
    s_state.path[0] = '\0';
    s_state.name[0] = '\0';
    s_state.size = 0u;
    s_state.written = 0u;
    fx_reply(FILEX_OK, written, size);
    return 0;
}

/* One "name size\n" line per file. The plugin parses this, so the format is
 * part of the contract: ASCII, one file per line, no trailing separator. */
static void fx_list(void)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    char out[CANOPUS_CONNECT_DATA_MAX + 1u];
    uint32_t used = 0u, count = 0u;
    void *dir;
    struct canopus_fs_dirent entry;
    if (ctx == 0 || ctx->fs == 0 || ctx->fs->opendir == 0 ||
        ctx->fs->readdir == 0 || ctx->fs->closedir == 0) {
        fx_reply_text("err fs");
        return;
    }
    dir = ctx->fs->opendir(ctx, FILEX_DIR);
    if (dir == 0) {
        fx_reply_text("");
        return;
    }
    while (count < FILEX_LIST_MAX && ctx->fs->readdir(ctx, dir, &entry) == 0) {
        struct canopus_fs_stat st;
        char path[FILEX_PATH_MAX];
        uint32_t n = 0u;
        if (entry.is_dir) continue;
        for (uint32_t i = 0u; FILEX_DIR[i] != '\0' && n + 1u < sizeof(path); i++)
            path[n++] = FILEX_DIR[i];
        if (n + 1u < sizeof(path)) path[n++] = '/';
        for (uint32_t i = 0u; entry.name[i] != '\0' && n + 1u < sizeof(path); i++)
            path[n++] = entry.name[i];
        path[n] = '\0';
        if (ctx->fs->stat == 0 || ctx->fs->stat(ctx, path, &st) != 0) continue;
        /* name + space + up to 10 digits + newline */
        {
            uint32_t name_len = fx_len(entry.name, sizeof(entry.name));
            uint32_t digits = 1u;
            uint32_t v = st.size;
            while (v >= 10u) { v /= 10u; digits++; }
            if (used + name_len + digits + 2u > CANOPUS_CONNECT_DATA_MAX) break;
            for (uint32_t i = 0u; i < name_len; i++) out[used++] = entry.name[i];
            out[used++] = ' ';
            {
                char num[11];
                uint32_t d = digits;
                uint32_t sv = st.size;
                while (d > 0u) { num[d - 1u] = (char)('0' + (sv % 10u)); sv /= 10u; d--; }
                for (uint32_t i = 0u; i < digits; i++) out[used++] = num[i];
            }
            out[used++] = '\n';
            count++;
        }
    }
    (void)ctx->fs->closedir(ctx, dir);
    if (used > 0u && out[used - 1u] == '\n') used--;
    out[used] = '\0';
    fx_reply_text(out);
}

static void fx_delete(const uint8_t *data, uint32_t len)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    char path[FILEX_PATH_MAX];
    uint32_t name_len, used = 0u;
    if (len < 1u) {
        fx_reply(FILEX_ERR_ARG, 0u, 0u);
        return;
    }
    name_len = data[0];
    if (name_len == 0u || len != 1u + name_len || !fx_name_ok(data + 1u, name_len)) {
        fx_reply(FILEX_ERR_NAME, 0u, 0u);
        return;
    }
    if (ctx == 0 || ctx->fs == 0 || ctx->fs->remove == 0) {
        fx_reply(FILEX_ERR_IO, 0u, 0u);
        return;
    }
    for (uint32_t i = 0u; FILEX_DIR[i] != '\0' && used + 1u < sizeof(path); i++)
        path[used++] = FILEX_DIR[i];
    if (used + 1u < sizeof(path)) path[used++] = '/';
    for (uint32_t i = 0u; i < name_len && used + 1u < sizeof(path); i++)
        path[used++] = (char)data[1u + i];
    path[used] = '\0';
    fx_reply(ctx->fs->remove(ctx, path) == 0 ? FILEX_OK : FILEX_ERR_IO, 0u, 0u);
}

static void fx_on_message(const struct canopus_context_v1 *ctx, uint32_t kind,
                          const void *data, uint32_t len, void *user_data)
{
    const uint8_t *frame = (const uint8_t *)data;
    (void)user_data;
    if (ctx == 0 || data == 0 || len == 0u) return;
    /* The listener belongs to this activation only; a message that arrives
     * after deactivate is dropped rather than writing through a stale fd. */
    if (!s_state.listening || s_state.ctx != ctx) return;
    if (kind != CANOPUS_CONNECT_BINARY) {
        /* A text frame is a probe, not part of the transfer protocol. */
        if (kind == CANOPUS_CONNECT_TEXT) fx_reply_text("filex " FILEX_VERSION);
        return;
    }
    switch (frame[0]) {
    case FILEX_OP_BEGIN:
        (void)fx_begin(frame + 1u, len - 1u);
        break;
    case FILEX_OP_DATA:
        (void)fx_data(frame + 1u, len - 1u);
        break;
    case FILEX_OP_END:
        (void)fx_end();
        break;
    case FILEX_OP_ABORT:
        fx_discard_transfer();
        fx_reply(FILEX_OK, 0u, 0u);
        break;
    case FILEX_OP_LIST:
        fx_list();
        break;
    case FILEX_OP_DELETE:
        fx_delete(frame + 1u, len - 1u);
        break;
    case FILEX_OP_PING:
        fx_reply_text("filex " FILEX_VERSION);
        break;
    default:
        fx_reply(FILEX_ERR_ARG, 0u, 0u);
        break;
    }
}

/* ---- page ------------------------------------------------------------- */

static int fx_render(const struct canopus_context_v1 *ctx,
                     struct canopus_ui_context_v1 *ui)
{
    static const char *const titles[] = {"文件传输"};
    struct canopus_ui_tree_v1 *t;
    struct canopus_ui_navigation_page_props_v1 page = {
        sizeof(page), titles[0], 12u};
    struct canopus_ui_section_props_v1 section = {sizeof(section), "接收目录", 12u};
    struct canopus_ui_text_props_v1 text;
    char line[64];
    uint32_t used;
    int32_t rc;
    if (ctx == 0 || ui == 0 || ctx->ui == 0) return -1;
    rc = ctx->ui->tree_begin(ui, &t);
    if (rc != 0) return rc;
    rc = ctx->ui->navigation_page(t, 1u, &page);
    if (rc == 0) rc = ctx->ui->section(t, 2u, &section);
    if (rc == 0) {
        /* Three fixed lines: the v8 module backend has no scrollable list, so
         * the page reports state instead of enumerating an unbounded set. */
        const char *state = s_state.fd >= 0 ? "正在接收" : "等待传输";
        text = (struct canopus_ui_text_props_v1){sizeof(text), state,
                                                 (uint32_t)fx_len(state, 16u),
                                                 CANOPUS_UI_TEXT_BODY};
        rc = ctx->ui->text(t, 10u, &text);
    }
    if (rc == 0) {
        used = 0u;
        {
            const char *p = "已完成 ";
            while (*p && used + 1u < sizeof(line)) line[used++] = *p++;
        }
        {
            uint32_t v = s_state.done_count;
            char num[11];
            uint32_t d = 0u;
            if (v == 0u) num[d++] = '0';
            while (v > 0u) { num[d++] = (char)('0' + (v % 10u)); v /= 10u; }
            while (d > 0u && used + 1u < sizeof(line)) line[used++] = num[--d];
        }
        {
            const char *p = " 个";
            while (*p && used + 1u < sizeof(line)) line[used++] = *p++;
        }
        line[used] = '\0';
        text = (struct canopus_ui_text_props_v1){sizeof(text), line, used,
                                                 CANOPUS_UI_TEXT_BODY};
        rc = ctx->ui->text(t, 11u, &text);
    }
    if (rc == 0) {
        const char *hint = "用 AstroBox 插件发送文件";
        text = (struct canopus_ui_text_props_v1){sizeof(text), hint,
                                                 (uint32_t)fx_len(hint, 32u),
                                                 CANOPUS_UI_TEXT_BODY};
        rc = ctx->ui->text(t, 12u, &text);
    }
    if (rc == 0) rc = ctx->ui->end(t);
    if (rc != 0) {
        ctx->ui->tree_abort(t);
        return rc;
    }
    return ctx->ui->tree_commit(t);
}

static int32_t fx_on_open(const struct canopus_context_v1 *ctx,
                          struct canopus_ui_context_v1 *ui, void *user_data)
{
    int32_t rc;
    (void)user_data;
    s_state.opened = 1u;
    rc = fx_render(ctx, ui);
    if (rc != 0) {
        s_state.opened = 0u;
        s_state.render_failed = 1u;
    }
    return rc;
}

static void fx_on_close(const struct canopus_context_v1 *ctx, void *user_data)
{
    (void)ctx;
    (void)user_data;
    s_state.opened = 0u;
}

static int32_t fx_on_event(const struct canopus_context_v1 *ctx,
                           struct canopus_ui_context_v1 *ui,
                           const struct canopus_ui_event_v1 *event,
                           void *user_data)
{
    (void)event;
    (void)user_data;
    return fx_render(ctx, ui);
}

/* ---- module ----------------------------------------------------------- */

static int fx_prepare(const struct canopus_context_v1 *ctx)
{
    (void)ctx;
    s_state.fd = -1;
    s_state.listening = 0;
    s_state.opened = 0u;
    return 0;
}

static int fx_activate(const struct canopus_context_v1 *ctx)
{
    if (ctx == 0 || ctx->fs == 0 || ctx->connect == 0 ||
        ctx->connect->listen == 0)
        return CANOPUS_SVC_ERR_UNSUPPORTED;
    if (!canopus_services_has(ctx, CANOPUS_SVC_CONNECT, 1))
        return CANOPUS_SVC_ERR_UNSUPPORTED;
    s_state.ctx = ctx;
    s_state.fd = -1;
    s_state.done_bytes = 0u;
    s_state.done_count = 0u;
    s_state.last_status = FILEX_OK;
    s_state.path[0] = '\0';
    s_state.name[0] = '\0';
    if (ctx->fs->mkdir != 0) (void)ctx->fs->mkdir(ctx, FILEX_DIR);
    if (ctx->connect->listen(ctx, fx_on_message, &s_state) != 0)
        return CANOPUS_SVC_ERR_IO;
    s_state.listening = 1;
    return 0;
}

static int fx_deactivate(const struct canopus_context_v1 *ctx)
{
    /* Removing the listener first means no callback can start after the fd is
     * closed below. */
    s_state.listening = 0;
    if (ctx != 0 && ctx->connect != 0 && ctx->connect->listen != 0)
        (void)ctx->connect->listen(ctx, 0, 0);
    fx_discard_transfer();
    s_state.ctx = 0;
    return 0;
}

static int fx_stop(const struct canopus_context_v1 *ctx)
{
    (void)fx_deactivate(ctx);
    return 0;
}

static int fx_query(struct canopus_status_writer_v1 *writer)
{
    if (writer != 0) {
        struct canopus_status_writer_v1 tmp = *writer;
        canopus_status_put_u32(&tmp, 0x46494C45u); /* "FILE" */
        canopus_status_put_u32(&tmp, 1u);
        canopus_status_put_u32(&tmp, (uint32_t)s_state.listening);
        canopus_status_put_u32(&tmp, s_state.done_count);
        canopus_status_put_u32(&tmp, s_state.done_bytes);
        canopus_status_put_u32(&tmp, (uint32_t)s_state.last_status);
        canopus_status_writer_publish(&tmp);
        *writer = tmp;
    }
    return 0;
}

static const struct canopus_ui_entry_v1 s_entry = {
    .struct_size = sizeof(struct canopus_ui_entry_v1),
    .label = "文件传输",
    .on_open = fx_on_open,
    .on_event = fx_on_event,
    .on_back = 0,
    .on_close = fx_on_close,
    .user_data = 0,
    .page_count = 0u,
    .on_resume = 0,
};

static int fx_set_entry(const struct canopus_context_v1 *ctx)
{
    if (ctx == 0 || ctx->ui == 0 || ctx->ui->set_entry == 0)
        return CANOPUS_SVC_ERR_UNSUPPORTED;
    return ctx->ui->set_entry(ctx, &s_entry);
}

static int fx_register_app(const struct canopus_context_v1 *ctx)
{
    struct canopus_app_entry_v1 app = {
        sizeof(app), "文件传输", 0, 0, 0u};
    if (ctx == 0 || ctx->launcher == 0 || ctx->launcher->register_app == 0)
        return CANOPUS_SVC_ERR_UNSUPPORTED;
    return ctx->launcher->register_app(ctx, &app) < 0 ? CANOPUS_SVC_ERR_IO : 0;
}

/* Stage 1 registers the managed page and the app descriptor; stage 2 publishes
 * the Launcher entry. The Supervisor calls them in separate UI turns so each
 * one performs at most one app-registry mutation. A target without the
 * launcher or ui service is not an activation failure: the transfer channel
 * still works headless. */
static int32_t fx_publish_stage(const struct canopus_context_v1 *ctx,
                                uint32_t stage)
{
    int32_t rc;
    if (ctx == 0) return CANOPUS_SVC_ERR_ARGUMENT;
    if (stage == 1u) {
        rc = fx_set_entry(ctx);
        return rc == CANOPUS_SVC_ERR_UNSUPPORTED ? 0 : rc;
    }
    if (stage == 2u) {
        rc = fx_register_app(ctx);
        return rc == CANOPUS_SVC_ERR_UNSUPPORTED ? 0 : rc;
    }
    return 0;
}

static const struct canopus_module_descriptor_v1 g_descriptor = {
    .struct_size = sizeof(struct canopus_module_descriptor_v1),
    .abi_major = CANOPUS_ABI_MAJOR,
    .abi_minor = CANOPUS_ABI_MINOR,
    .flags = 0u,
    .module_id = "filex",
    .module_version = FILEX_VERSION,
    .build_id = "filex-" FILEX_VERSION,
    .target_id = "xiaomi-band-9-3.1.35",
    .prepare = fx_prepare,
    .activate = fx_activate,
    .deactivate = fx_deactivate,
    .stop = fx_stop,
    .query = fx_query,
    .publish_native_app = 0,
    .publish_native_app_stage = fx_publish_stage,
};

const struct canopus_module_descriptor_v1 *filex_descriptor(void)
{
    return &g_descriptor;
}

CANOPUS_MODULE_ENTRY(g_descriptor)

__attribute__((destructor)) static void fx_dtor(void)
{
    (void)fx_stop(0);
}
