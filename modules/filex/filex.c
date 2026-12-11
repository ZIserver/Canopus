/*
 * filex -- a file manager for the watch, driven by an AstroBox plugin.
 *
 * Transport: CanopusConnect, the module<->plugin channel that shares the
 * Supervisor's L2 0x43 stream without touching the Manager's state. One message
 * is one frame of at most CANOPUS_CONNECT_DATA_MAX (480) bytes, so a file moves
 * as a short control frame plus a run of 475-byte data frames. This is not CPC2
 * and never goes through the install queue.
 *
 * Files live in files/ under the module's private data dir. Relative paths are
 * resolved by the Supervisor against that dir, so nothing here needs an absolute
 * path or a directory that may not exist.
 *
 * Two directions:
 *   plugin -> module   BEGIN / DATA / END / ABORT / LIST / DELETE / GET
 *   module -> plugin   START / DATA / END  (the answer to GET, or a push)
 *
 * The page only uses navigation_page, section, text, status_row, action_row and
 * button. None of those are capability-gated in the runtime, and the Band 9 v8
 * module-page backend renders all of them, so this module requests no capability
 * the backend might refuse.
 */
#include "canopus_abi.h"
#include "canopus_services.h"
#include "canopus_ui.h"
#include "canopus_module_entry.h"

#include <stddef.h>
#include <stdint.h>

#define FILEX_VERSION "0.2.0"
#define FILEX_DIR "files"

/* Frames the plugin sends. */
#define FILEX_OP_BEGIN 1u
#define FILEX_OP_DATA 2u
#define FILEX_OP_END 3u
#define FILEX_OP_ABORT 4u
#define FILEX_OP_LIST 0x10u
#define FILEX_OP_DELETE 0x11u
#define FILEX_OP_GET 0x12u
#define FILEX_OP_PING 0x20u

/* Frames the module sends when it pushes a file out. */
#define FILEX_EV_START 0x8Fu
#define FILEX_EV_DATA 0x90u
#define FILEX_EV_END 0x91u

/* Ack status codes. Everything the plugin needs to decide whether to continue. */
#define FILEX_OK 0u
#define FILEX_ERR_IDLE 1u
#define FILEX_ERR_IO 2u
#define FILEX_ERR_SIZE 3u
#define FILEX_ERR_NAME 4u
#define FILEX_ERR_ARG 5u
#define FILEX_ERR_BUSY 6u

#define FILEX_NAME_MAX 48u
#define FILEX_PATH_MAX 96u
#define FILEX_ENTRIES 16u
#define FILEX_ACK_BYTES 9u
/* DATA frame: op + offset, leaving 475 of the 480 a frame may carry. */
#define FILEX_CHUNK 475u

/* Page events. */
#define EV_OPEN 100u   /* EV_OPEN + index opens that file */
#define EV_BACK 200u
#define EV_DELETE 201u
#define EV_PUSH 202u

struct filex_entry {
    char name[FILEX_NAME_MAX + 1u];
    uint32_t size;
};

struct filex_state {
    const struct canopus_context_v1 *ctx;
    int listening;
    /* Active inbound transfer. fd is -1 whenever nothing is being written. */
    int32_t fd;
    uint32_t size;
    uint32_t written;
    char name[FILEX_NAME_MAX + 1u];
    char path[FILEX_PATH_MAX];
    /* Outbound push, so a second request cannot interleave with the first. */
    uint8_t pushing;
    /* Directory snapshot the page renders. */
    struct filex_entry files[FILEX_ENTRIES];
    uint32_t file_count;
    uint32_t total_bytes;
    /* Page state: LIST shows the directory, DETAIL one file. */
    uint8_t opened;
    uint8_t detail;
    uint32_t selected;
    char notice[40];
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

static void fx_notice(const char *text)
{
    fx_copy(s_state.notice, sizeof(s_state.notice), text, fx_len(text, 64u));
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
    n = fx_len(text, CANOPUS_CONNECT_DATA_MAX);
    (void)ctx->connect->send(ctx, CANOPUS_CONNECT_TEXT, text, n);
}

/* Builds files/<name> into out. Returns 0 on success. */
static int fx_join(char *out, uint32_t cap, const char *name, uint32_t name_len)
{
    uint32_t used = 0u, i;
    for (i = 0u; FILEX_DIR[i] != '\0'; i++) {
        if (used + 1u >= cap) return -1;
        out[used++] = FILEX_DIR[i];
    }
    if (used + 1u >= cap) return -1;
    out[used++] = '/';
    for (i = 0u; i < name_len; i++) {
        if (used + 1u >= cap) return -1;
        out[used++] = name[i];
    }
    out[used] = '\0';
    return 0;
}

/* Reads files/ into s_state. Called by the page and before every LIST reply, so
 * the device and the plugin never disagree about what is stored. */
static void fx_scan(void)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    void *dir;
    struct canopus_fs_dirent entry;
    s_state.file_count = 0u;
    s_state.total_bytes = 0u;
    if (ctx == 0 || ctx->fs == 0 || ctx->fs->opendir == 0 ||
        ctx->fs->readdir == 0 || ctx->fs->closedir == 0)
        return;
    dir = ctx->fs->opendir(ctx, FILEX_DIR);
    if (dir == 0) return;
    while (s_state.file_count < FILEX_ENTRIES &&
           ctx->fs->readdir(ctx, dir, &entry) == 0) {
        struct canopus_fs_stat st;
        char path[FILEX_PATH_MAX];
        struct filex_entry *slot;
        uint32_t n;
        if (entry.is_dir) continue;
        n = fx_len(entry.name, sizeof(entry.name));
        if (!fx_name_ok((const uint8_t *)entry.name, n)) continue;
        if (fx_join(path, sizeof(path), entry.name, n) != 0) continue;
        if (ctx->fs->stat == 0 || ctx->fs->stat(ctx, path, &st) != 0) continue;
        slot = &s_state.files[s_state.file_count++];
        fx_copy(slot->name, sizeof(slot->name), entry.name, n);
        slot->size = st.size;
        s_state.total_bytes += st.size;
    }
    (void)ctx->fs->closedir(ctx, dir);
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
    uint32_t name_len, size;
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
    if (fx_join(s_state.path, sizeof(s_state.path), s_state.name, name_len) != 0) {
        s_state.path[0] = '\0';
        fx_reply(FILEX_ERR_NAME, 0u, 0u);
        return 0;
    }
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
    s_state.path[0] = '\0';
    s_state.name[0] = '\0';
    s_state.size = 0u;
    s_state.written = 0u;
    fx_scan();
    fx_reply(FILEX_OK, written, size);
    return 0;
}

/* One "name size\n" line per file. The plugin parses this, so the format is
 * part of the contract: ASCII, one file per line, no trailing separator. An
 * unreadable directory answers a distinct word so the plugin can tell "empty"
 * from "cannot read". */
static void fx_list(void)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    char out[CANOPUS_CONNECT_DATA_MAX + 1u];
    uint32_t used = 0u, i;
    fx_scan();
    if (ctx == 0 || ctx->fs == 0 || ctx->fs->opendir == 0) {
        fx_reply_text("err opendir");
        return;
    }
    for (i = 0u; i < s_state.file_count; i++) {
        const struct filex_entry *e = &s_state.files[i];
        uint32_t name_len = fx_len(e->name, sizeof(e->name));
        uint32_t digits = 1u, v = e->size, d;
        char num[11];
        while (v >= 10u) { v /= 10u; digits++; }
        if (used + name_len + digits + 2u > CANOPUS_CONNECT_DATA_MAX) break;
        for (d = 0u; d < name_len; d++) out[used++] = e->name[d];
        out[used++] = ' ';
        d = digits;
        v = e->size;
        while (d > 0u) { num[d - 1u] = (char)('0' + (v % 10u)); v /= 10u; d--; }
        for (d = 0u; d < digits; d++) out[used++] = num[d];
        out[used++] = '\n';
    }
    if (used > 0u && out[used - 1u] == '\n') used--;
    out[used] = '\0';
    fx_reply_text(out);
}

static void fx_delete_name(const uint8_t *data, uint32_t len)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    char path[FILEX_PATH_MAX];
    uint32_t name_len;
    if (len < 1u) {
        fx_reply(FILEX_ERR_ARG, 0u, 0u);
        return;
    }
    name_len = data[0];
    if (name_len == 0u || len != 1u + name_len || !fx_name_ok(data + 1u, name_len)) {
        fx_reply(FILEX_ERR_NAME, 0u, 0u);
        return;
    }
    if (ctx == 0 || ctx->fs == 0 || ctx->fs->remove == 0 ||
        fx_join(path, sizeof(path), (const char *)(data + 1u), name_len) != 0) {
        fx_reply(FILEX_ERR_IO, 0u, 0u);
        return;
    }
    fx_reply(ctx->fs->remove(ctx, path) == 0 ? FILEX_OK : FILEX_ERR_IO, 0u, 0u);
    fx_scan();
}

/* Streams one stored file out as START / DATA / END. The plugin reassembles
 * from the offsets, so a dropped frame is detectable instead of silently
 * shifting every later byte. */
static void fx_push(const char *name, uint32_t name_len)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    static uint8_t chunk[FILEX_CHUNK];
    uint8_t header[1u + 1u + FILEX_NAME_MAX + 4u];
    char path[FILEX_PATH_MAX];
    struct canopus_fs_stat st;
    int32_t fd;
    uint32_t off = 0u, n;

    if (s_state.pushing) {
        fx_reply(FILEX_ERR_BUSY, 0u, 0u);
        return;
    }
    if (ctx == 0 || ctx->fs == 0 || ctx->fs->open == 0 || ctx->fs->read == 0 ||
        ctx->fs->stat == 0 || ctx->connect == 0 || ctx->connect->send == 0 ||
        fx_join(path, sizeof(path), name, name_len) != 0) {
        fx_reply(FILEX_ERR_IO, 0u, 0u);
        return;
    }
    if (ctx->fs->stat(ctx, path, &st) != 0 || st.is_dir || st.size == 0u) {
        fx_reply(FILEX_ERR_IO, 0u, 0u);
        return;
    }
    fd = ctx->fs->open(ctx, path, CANOPUS_FS_READ);
    if (fd < 0) {
        fx_reply(FILEX_ERR_IO, 0u, 0u);
        return;
    }
    s_state.pushing = 1u;
    header[0] = FILEX_EV_START;
    header[1] = (uint8_t)name_len;
    for (n = 0u; n < name_len; n++) header[2u + n] = (uint8_t)name[n];
    fx_put_u32(header + 2u + name_len, st.size);
    (void)ctx->connect->send(ctx, CANOPUS_CONNECT_BINARY, header,
                             2u + name_len + 4u);
    while (off < st.size) {
        uint32_t want = st.size - off;
        uint8_t frame[5u + FILEX_CHUNK];
        int32_t got;
        if (want > FILEX_CHUNK) want = FILEX_CHUNK;
        got = ctx->fs->read(ctx, fd, chunk, want);
        if (got <= 0 || (uint32_t)got != want) break;
        frame[0] = FILEX_EV_DATA;
        fx_put_u32(frame + 1u, off);
        for (n = 0u; n < want; n++) frame[5u + n] = chunk[n];
        if (ctx->connect->send(ctx, CANOPUS_CONNECT_BINARY, frame,
                               5u + want) < 0)
            break;
        off += want;
    }
    (void)ctx->fs->close(ctx, fd);
    s_state.pushing = 0u;
    {
        uint8_t tail[1u];
        tail[0] = FILEX_EV_END;
        (void)ctx->connect->send(ctx, CANOPUS_CONNECT_BINARY, tail, 1u);
    }
    fx_reply(off == st.size ? FILEX_OK : FILEX_ERR_IO, off, st.size);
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
        fx_delete_name(frame + 1u, len - 1u);
        break;
    case FILEX_OP_GET:
        if (len < 2u) {
            fx_reply(FILEX_ERR_ARG, 0u, 0u);
            break;
        }
        {
            uint32_t name_len = frame[1];
            if (name_len == 0u || len != 2u + name_len ||
                !fx_name_ok(frame + 2u, name_len)) {
                fx_reply(FILEX_ERR_NAME, 0u, 0u);
                break;
            }
            fx_push((const char *)(frame + 2u), name_len);
        }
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

static void fx_u32_text(char *out, uint32_t cap, uint32_t v)
{
    char num[11];
    uint32_t d = 0u, used = 0u;
    if (v == 0u) num[d++] = '0';
    while (v > 0u) { num[d++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (d > 0u && used + 1u < cap) out[used++] = num[--d];
    out[used] = '\0';
}

static void fx_text(struct canopus_ui_tree_v1 *t, uint32_t key, const char *s)
{
    struct canopus_ui_text_props_v1 p = {
        sizeof(p), s, fx_len(s, CANOPUS_UI_STRING_CAPACITY), CANOPUS_UI_TEXT_BODY};
    (void)s_state.ctx->ui->text(t, key, &p);
}

static void fx_status(struct canopus_ui_tree_v1 *t, uint32_t key,
                      const char *label, const char *value)
{
    struct canopus_ui_status_row_props_v1 p = {
        sizeof(p), label, fx_len(label, 64u), value, fx_len(value, 64u)};
    (void)s_state.ctx->ui->status_row(t, key, &p);
}

static void fx_action(struct canopus_ui_tree_v1 *t, uint32_t key,
                      const char *label, const char *detail, uint32_t event)
{
    struct canopus_ui_action_row_props_v1 p = {
        sizeof(p), label, fx_len(label, 64u), detail, fx_len(detail, 64u),
        event, 1u};
    (void)s_state.ctx->ui->action_row(t, key, &p);
}

static void fx_button(struct canopus_ui_tree_v1 *t, uint32_t key,
                      const char *label, uint32_t event)
{
    struct canopus_ui_button_props_v1 p = {
        sizeof(p), label, fx_len(label, 64u), event, 1u};
    (void)s_state.ctx->ui->button(t, key, &p);
}

static void fx_section(struct canopus_ui_tree_v1 *t, uint32_t key, const char *title)
{
    struct canopus_ui_section_props_v1 p = {sizeof(p), title, fx_len(title, 64u)};
    (void)s_state.ctx->ui->section(t, key, &p);
}

static int fx_render_list(const struct canopus_context_v1 *ctx,
                          struct canopus_ui_tree_v1 *t)
{
    char value[24];
    uint32_t i;
    int rc;
    fx_section(t, 2u, "文件");
    rc = ctx->ui->end(t);
    if (rc != 0) return rc;
    fx_u32_text(value, sizeof(value), s_state.file_count);
    fx_status(t, 10u, "已存文件", value);
    fx_u32_text(value, sizeof(value), s_state.total_bytes);
    fx_status(t, 11u, "占用字节", value);
    if (s_state.file_count == 0u) {
        fx_text(t, 12u, "还没有文件");
        fx_text(t, 13u, "用 AstroBox 插件上传");
        return 0;
    }
    for (i = 0u; i < s_state.file_count; i++) {
        fx_u32_text(value, sizeof(value), s_state.files[i].size);
        fx_action(t, 20u + i, s_state.files[i].name, value, EV_OPEN + i);
    }
    return 0;
}

static int fx_render_detail(const struct canopus_context_v1 *ctx,
                            struct canopus_ui_tree_v1 *t)
{
    const struct filex_entry *e;
    char value[24];
    int rc;
    if (s_state.selected >= s_state.file_count) {
        s_state.detail = 0u;
        return fx_render_list(ctx, t);
    }
    e = &s_state.files[s_state.selected];
    fx_section(t, 2u, e->name);
    rc = ctx->ui->end(t);
    if (rc != 0) return rc;
    fx_u32_text(value, sizeof(value), e->size);
    fx_status(t, 10u, "大小", value);
    fx_button(t, 30u, "发送到手机", EV_PUSH);
    fx_button(t, 31u, "删除", EV_DELETE);
    fx_button(t, 32u, "返回", EV_BACK);
    return 0;
}

static int fx_render(const struct canopus_context_v1 *ctx,
                     struct canopus_ui_context_v1 *ui)
{
    struct canopus_ui_tree_v1 *t;
    struct canopus_ui_navigation_page_props_v1 page = {
        sizeof(page), "文件管理", 12u};
    int32_t rc;
    if (ctx == 0 || ui == 0 || ctx->ui == 0) return -1;
    rc = ctx->ui->tree_begin(ui, &t);
    if (rc != 0) return rc;
    rc = ctx->ui->navigation_page(t, 1u, &page);
    if (rc != 0) {
        ctx->ui->tree_abort(t);
        return rc;
    }
    rc = s_state.detail ? fx_render_detail(ctx, t) : fx_render_list(ctx, t);
    if (rc == 0 && s_state.notice[0] != '\0') fx_text(t, 90u, s_state.notice);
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
    fx_scan();
    s_state.detail = 0u;
    s_state.opened = 1u;
    rc = fx_render(ctx, ui);
    if (rc != 0) s_state.opened = 0u;
    return rc;
}

static void fx_on_close(const struct canopus_context_v1 *ctx, void *user_data)
{
    (void)ctx;
    (void)user_data;
    s_state.opened = 0u;
    s_state.detail = 0u;
}

static int32_t fx_on_event(const struct canopus_context_v1 *ctx,
                           struct canopus_ui_context_v1 *ui,
                           const struct canopus_ui_event_v1 *event,
                           void *user_data)
{
    uint32_t id;
    (void)user_data;
    if (ctx == 0 || event == 0) return -1;
    id = event->event_id;
    if (id >= EV_OPEN && id < EV_OPEN + FILEX_ENTRIES) {
        s_state.selected = id - EV_OPEN;
        s_state.detail = 1u;
        fx_notice("");
    } else if (id == EV_BACK) {
        s_state.detail = 0u;
        fx_notice("");
    } else if (id == EV_DELETE) {
        const struct canopus_context_v1 *c = s_state.ctx;
        char path[FILEX_PATH_MAX];
        if (s_state.selected < s_state.file_count && c != 0 && c->fs != 0 &&
            c->fs->remove != 0 &&
            fx_join(path, sizeof(path), s_state.files[s_state.selected].name,
                    fx_len(s_state.files[s_state.selected].name,
                           sizeof(s_state.files[s_state.selected].name))) == 0) {
            (void)c->fs->remove(c, path);
            fx_notice("已删除");
        }
        s_state.detail = 0u;
        fx_scan();
    } else if (id == EV_PUSH) {
        if (s_state.selected < s_state.file_count) {
            uint32_t n = fx_len(s_state.files[s_state.selected].name,
                                sizeof(s_state.files[s_state.selected].name));
            if (s_state.ctx != 0 && s_state.ctx->connect != 0 &&
                s_state.ctx->connect->remote_listening != 0 &&
                s_state.ctx->connect->remote_listening(s_state.ctx) == 1) {
                fx_push(s_state.files[s_state.selected].name, n);
                fx_notice("已发送到手机");
            } else {
                fx_notice("插件未在监听");
            }
        }
    }
    return fx_render(ctx, ui);
}

/* ---- module ----------------------------------------------------------- */

static int fx_prepare(const struct canopus_context_v1 *ctx)
{
    (void)ctx;
    s_state.fd = -1;
    s_state.listening = 0;
    s_state.opened = 0u;
    s_state.detail = 0u;
    s_state.pushing = 0u;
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
    s_state.path[0] = '\0';
    s_state.name[0] = '\0';
    s_state.notice[0] = '\0';
    s_state.file_count = 0u;
    s_state.total_bytes = 0u;
    if (ctx->fs->mkdir != 0) (void)ctx->fs->mkdir(ctx, FILEX_DIR);
    if (ctx->connect->listen(ctx, fx_on_message, &s_state) != 0)
        return CANOPUS_SVC_ERR_IO;
    s_state.listening = 1;
    fx_scan();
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
        canopus_status_put_u32(&tmp, 2u);
        canopus_status_put_u32(&tmp, (uint32_t)s_state.listening);
        canopus_status_put_u32(&tmp, s_state.file_count);
        canopus_status_put_u32(&tmp, s_state.total_bytes);
        canopus_status_put_u32(&tmp, (uint32_t)s_state.fd >= 0 ? 1u : 0u);
        canopus_status_writer_publish(&tmp);
        *writer = tmp;
    }
    return 0;
}

static const struct canopus_ui_entry_v1 s_entry = {
    .struct_size = sizeof(struct canopus_ui_entry_v1),
    .label = "文件管理",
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
    struct canopus_app_entry_v1 app = {sizeof(app), "文件管理", 0, 0, 0u};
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
