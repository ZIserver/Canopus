/*
 * filex -- browse the watch filesystem and move files to/from an AstroBox plugin.
 *
 * Transport: CanopusConnect, the module<->plugin channel that shares the
 * Supervisor's L2 0x43 stream without touching the Manager's state. One message
 * is one frame of at most CANOPUS_CONNECT_DATA_MAX (480) bytes, so a payload
 * moves as a short control frame plus a run of data frames. This is not CPC2 and
 * never goes through the install queue.
 *
 * Scope: the Supervisor's fs service resolves absolute paths anywhere except its
 * own state (/data/canopus, /dev/canopus, /canopus), so this module can walk the
 * whole filesystem. It adds no restriction of its own beyond refusing a path that
 * cannot be canonicalised.
 *
 *   plugin -> module   LIST <path> / GET <path> / DELETE <path>
 *                      BEGIN / DATA / END / ABORT   (upload into a directory)
 *   module -> plugin   LIST_BEGIN / LIST_DATA / LIST_END
 *                      PUSH_START / PUSH_DATA / PUSH_END   (answer to GET)
 *                      ACK [status][written:u32][size:u32]
 *
 * A directory listing is a text body of "name\tsize\ttype\n" lines, where type is
 * 'd' or 'f'. It is streamed in offset-ordered frames so a directory larger than
 * one frame arrives intact.
 */
#include "canopus_abi.h"
#include "canopus_services.h"
#include "canopus_ui.h"
#include "canopus_module_entry.h"

#include <stddef.h>
#include <stdint.h>

#define FILEX_VERSION "0.3.8"

/* Frames the plugin sends. */
#define FILEX_OP_BEGIN 1u
#define FILEX_OP_DATA 2u
#define FILEX_OP_END 3u
#define FILEX_OP_ABORT 4u
#define FILEX_OP_LIST 0x10u
#define FILEX_OP_DELETE 0x11u
#define FILEX_OP_GET 0x12u
#define FILEX_OP_PING 0x20u

/* Frames the module sends. */
#define FILEX_EV_LIST_BEGIN 0xA0u
#define FILEX_EV_LIST_DATA 0xA1u
#define FILEX_EV_LIST_END 0xA2u
#define FILEX_EV_PUSH_START 0x8Fu
#define FILEX_EV_PUSH_DATA 0x90u
#define FILEX_EV_PUSH_END 0x91u

#define FILEX_OK 0u
#define FILEX_ERR_IDLE 1u
#define FILEX_ERR_IO 2u
#define FILEX_ERR_SIZE 3u
#define FILEX_ERR_NAME 4u
#define FILEX_ERR_ARG 5u
#define FILEX_ERR_BUSY 6u

#define FILEX_PATH_MAX 200u
#define FILEX_NAME_MAX 48u
/* Entries one directory listing holds. The body is capped at two data frames so
 * a burst stays at LIST_BEGIN + 2 DATA + LIST_END = four frames, which is what
 * the event queue behind connect->send takes without pacing. A larger directory
 * is listed up to this bound and the remainder is reported beside it. */
#define FILEX_ENTRIES 32u
#define FILEX_BODY_MAX (2u * FILEX_CHUNK)
#define FILEX_ACK_BYTES 9u
/* DATA frame: op + offset, leaving 475 of the 480 a frame may carry. */
#define FILEX_CHUNK 475u

/* Page events. */
#define EV_ENTRY 100u   /* EV_ENTRY + index: a directory is entered, a file opened */
#define EV_UP 200u
#define EV_DELETE 201u
#define EV_PUSH 202u

struct filex_entry {
    char name[FILEX_NAME_MAX + 1u];
    uint32_t size;
    uint8_t is_dir;
};

struct filex_state {
    const struct canopus_context_v1 *ctx;
    int listening;
    /* Active inbound transfer. fd is -1 whenever nothing is being written. */
    int32_t fd;
    uint32_t size;
    uint32_t written;
    char path[FILEX_PATH_MAX];
    /* Outbound push, so a second request cannot interleave with the first.
     * Sent from a timer rather than from the inbound callback: a synchronous
     * loop outruns the transport, send() starts refusing, the loop broke out
     * without PUSH_END and the plugin sat at the last percentage forever. */
    uint8_t pushing;
    int32_t push_timer;
    int32_t push_fd;
    uint32_t push_off;
    uint32_t push_size;
    /* Directory the page and the plugin are looking at. One spare slot so a
     * directory can be inserted without overflowing the array. */
    char cwd[FILEX_PATH_MAX];
    struct filex_entry entries[FILEX_ENTRIES + 1u];
    uint32_t entry_count;
    uint32_t scan_skipped;
    uint32_t scan_long;    /* name too long for a page row */
    uint32_t scan_join;    /* cwd + name did not fit a path */
    uint32_t scan_stat;    /* stat refused the joined path */
    uint32_t scan_nosize;  /* listed, but stat could not supply a size */
    char scan_bad_name[FILEX_NAME_MAX + 1u]; /* first name stat refused */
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

/* Joins cwd and a child name. A cwd of "/" yields "/name". Returns 0 on
 * success, -1 when the result would not fit. */
static int fx_join(char *out, uint32_t cap, const char *base, const char *name,
                   uint32_t name_len)
{
    uint32_t used = fx_len(base, cap), i;
    if (used == 0u) {
        if (cap < 2u) return -1;
        out[used++] = '/';
    } else if (base[used - 1u] != '/') {
        if (used + 1u >= cap) return -1;
        out[used++] = '/';
    }
    for (i = 0u; i < name_len; i++) {
        if (used + 1u >= cap) return -1;
        out[used++] = name[i];
    }
    out[used] = '\0';
    return 0;
}

/* The parent of an absolute path, or "/" at the root. */
static void fx_parent(char *out, uint32_t cap, const char *path)
{
    uint32_t n = fx_len(path, cap);
    while (n > 1u && path[n - 1u] != '/') n--;
    if (n > 1u) n--; /* drop the separator, keep the leading one */
    if (n == 0u) n = 1u;
    fx_copy(out, cap, path, n);
}

/* Reads one directory into s_state.entries. Directories sort first so the page
 * can show them together; the order is otherwise the filesystem's.
 *
 * Every way this can fail is counted separately rather than collapsing into one
 * "skipped" total: a name that is too long, a path that does not fit, and a
 * stat that refuses are three different problems with three different fixes.
 * The first refused name is kept so a garbage directory record is visible. */
#define FILEX_SCAN_OK 0u
#define FILEX_SCAN_NO_SERVICE 1u
#define FILEX_SCAN_NO_DIR 2u
#define FILEX_SCAN_NO_STAT 3u
#define FILEX_SCAN_PROTECTED 4u
#define FILEX_SCAN_TOO_LONG 5u

/* The Supervisor's fs service refuses its own state: the module registry, the
 * control nodes and every module's private directory. A module cannot list
 * those, and answering "cannot open" for them is misleading -- the request was
 * refused on purpose. Checked here so the page can say so. */
static int fx_path_protected(const char *path)
{
    static const char *const owned[] = {"/data/canopus", "/dev/canopus", "/canopus"};
    uint32_t i, k;
    for (i = 0u; i < sizeof(owned) / sizeof(owned[0]); i++) {
        for (k = 0u; owned[i][k] != '\0'; k++) {
            char a = path[k], b = owned[i][k];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
        }
        if (owned[i][k] == '\0' && (path[k] == '\0' || path[k] == '/')) return 1;
    }
    return 0;
}

static int fx_scan(const char *path)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    void *dir;
    struct canopus_fs_dirent entry;
    s_state.entry_count = 0u;
    s_state.scan_skipped = 0u;
    s_state.scan_long = 0u;
    s_state.scan_join = 0u;
    s_state.scan_stat = 0u;
    s_state.scan_nosize = 0u;
    s_state.scan_bad_name[0] = '\0';
    if (ctx == 0 || ctx->fs == 0 || ctx->fs->opendir == 0 ||
        ctx->fs->readdir == 0 || ctx->fs->closedir == 0)
        return FILEX_SCAN_NO_SERVICE;
    if (ctx->fs->stat == 0) return FILEX_SCAN_NO_STAT;
    if (fx_len(path, FILEX_PATH_MAX) >= FILEX_PATH_MAX - 1u)
        return FILEX_SCAN_TOO_LONG;
    if (fx_path_protected(path)) return FILEX_SCAN_PROTECTED;
    dir = ctx->fs->opendir(ctx, path);
    if (dir == 0) return FILEX_SCAN_NO_DIR;
    while (ctx->fs->readdir(ctx, dir, &entry) == 0) {
        struct canopus_fs_stat st;
        char child[FILEX_PATH_MAX];
        struct filex_entry *slot;
        uint32_t at, n = fx_len(entry.name, sizeof(entry.name));
        if (n == 0u || n > FILEX_NAME_MAX) {
            s_state.scan_long++;
            s_state.scan_skipped++;
            continue;
        }
        if ((n == 1u && entry.name[0] == '.') ||
            (n == 2u && entry.name[0] == '.' && entry.name[1] == '.'))
            continue;
        if (fx_join(child, sizeof(child), path, entry.name, n) != 0) {
            s_state.scan_join++;
            s_state.scan_skipped++;
            continue;
        }
        /* The directory record already says whether this is a directory, so the
         * listing never depends on stat. Band 9 has no recovered stat primitive
         * and its fallback opens every entry to answer, which fails on files
         * this build cannot open read-only -- stat is therefore best effort and
         * only supplies the size. An entry with no size is still listed. */
        {
            uint8_t is_dir = entry.is_dir;
            uint32_t size = 0u;
            if (ctx->fs->stat(ctx, child, &st) == 0) size = st.size;
            else s_state.scan_nosize++;
            /* The bound is checked before anything is moved. A directory is
             * inserted by shifting the tail up, so checking afterwards left a
             * duplicated entry behind on every overflow: entries[at] and
             * entries[at+1] became the same record while the count stayed put. */
            if (s_state.entry_count >= FILEX_ENTRIES) {
                s_state.scan_skipped++;
                continue;
            }
            /* Keep directories at the front: a directory goes after the last
             * directory, a file after the last file. The shift needs one free
             * slot, so the array is sized FILEX_ENTRIES + 1. */
            if (is_dir) {
                at = 0u;
                while (at < s_state.entry_count && s_state.entries[at].is_dir) at++;
                for (uint32_t i = s_state.entry_count; i > at; i--)
                    s_state.entries[i] = s_state.entries[i - 1u];
                slot = &s_state.entries[at];
            } else {
                slot = &s_state.entries[s_state.entry_count];
            }
            fx_copy(slot->name, sizeof(slot->name), entry.name, n);
            slot->size = size;
            slot->is_dir = is_dir;
            s_state.entry_count++;
        }
    }
    (void)ctx->fs->closedir(ctx, dir);
    return FILEX_SCAN_OK;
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
    s_state.size = 0u;
    s_state.written = 0u;
}

/* Sends a text body as LIST_BEGIN / LIST_DATA / LIST_END so a directory larger
 * than one frame arrives intact and the plugin can verify the offsets.
 *
 * The event queue behind connect->send has finite depth and refuses a frame
 * with BUSY when it is full. Dropping the frame silently produced a listing
 * that began and never ended, which the plugin could not tell from an empty
 * directory. A refused frame aborts the whole body instead. */
static int fx_send_list_body(const char *body, uint32_t total)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    uint8_t head[5u];
    uint32_t off = 0u;
    if (ctx == 0 || ctx->connect == 0 || ctx->connect->send == 0) return -1;
    head[0] = FILEX_EV_LIST_BEGIN;
    fx_put_u32(head + 1u, total);
    if (ctx->connect->send(ctx, CANOPUS_CONNECT_BINARY, head, sizeof(head)) < 0)
        return -1;
    while (off < total) {
        uint8_t frame[5u + FILEX_CHUNK];
        uint32_t n = total - off;
        if (n > FILEX_CHUNK) n = FILEX_CHUNK;
        frame[0] = FILEX_EV_LIST_DATA;
        fx_put_u32(frame + 1u, off);
        for (uint32_t i = 0u; i < n; i++) frame[5u + i] = (uint8_t)body[off + i];
        if (ctx->connect->send(ctx, CANOPUS_CONNECT_BINARY, frame, 5u + n) < 0)
            return -1;
        off += n;
    }
    head[0] = FILEX_EV_LIST_END;
    return ctx->connect->send(ctx, CANOPUS_CONNECT_BINARY, head, 1u) < 0 ? -1 : 0;
}

static void fx_send_listing(const char *path)
{
    static char body[4096];
    uint32_t used = 0u, i;
    int rc = fx_scan(path);
    if (rc != FILEX_SCAN_OK) {
        /* A distinct answer per failure so an unreadable directory is never
         * mistaken for an empty one, and a path the Supervisor refuses on
         * purpose is not reported as one that merely failed to open. */
        static const char *const why[] = {"err nosvc", "err opendir", "err stat",
                                          "err protected", "err toolong"};
        fx_reply_text(why[rc - 1u]);
        return;
    }
    /* One entry per line, capped so a burst still fits the event queue behind
     * connect->send. */
    for (i = 0u; i < s_state.entry_count; i++) {
        const struct filex_entry *e = &s_state.entries[i];
        uint32_t name_len = fx_len(e->name, sizeof(e->name));
        uint32_t digits = 1u, v = e->size, d;
        char num[11];
        while (v >= 10u) { v /= 10u; digits++; }
        /* name + tab + digits + tab + type + newline */
        if (used + name_len + digits + 4u > FILEX_BODY_MAX) break;
        for (d = 0u; d < name_len; d++) body[used++] = e->name[d];
        body[used++] = '\t';
        d = digits;
        v = e->size;
        while (d > 0u) { num[d - 1u] = (char)('0' + (v % 10u)); v /= 10u; d--; }
        for (d = 0u; d < digits; d++) body[used++] = num[d];
        body[used++] = '\t';
        body[used++] = e->is_dir ? 'd' : 'f';
        body[used++] = '\n';
    }
    if (used > 0u && body[used - 1u] == '\n') used--;
    /* A partial directory is still worth showing, so the entries that fit are
     * sent as a normal listing. The remainder goes out as a separate text frame
     * first: answering only with a count hid every entry the directory actually
     * had, which is what made /data look empty. */
    if (s_state.scan_skipped != 0u || i < s_state.entry_count) {
        char note[48];
        char num[11];
        uint32_t n = 0u, k, v, d;
        uint32_t count = s_state.scan_skipped + (s_state.entry_count - i);
        static const char pfx[] = "skip ";
        static const char key[] = " nosize=";
        for (k = 0u; pfx[k] != '\0' && n + 1u < sizeof(note); k++) note[n++] = pfx[k];
        v = count;
        d = 0u;
        if (v == 0u) num[d++] = '0';
        while (v > 0u) { num[d++] = (char)('0' + (v % 10u)); v /= 10u; }
        while (d > 0u && n + 1u < sizeof(note)) note[n++] = num[--d];
        for (k = 0u; key[k] != '\0' && n + 1u < sizeof(note); k++) note[n++] = key[k];
        v = s_state.scan_nosize;
        d = 0u;
        if (v == 0u) num[d++] = '0';
        while (v > 0u) { num[d++] = (char)('0' + (v % 10u)); v /= 10u; }
        while (d > 0u && n + 1u < sizeof(note)) note[n++] = num[--d];
        note[n] = '\0';
        fx_reply_text(note);
    }
    (void)fx_send_list_body(body, used);
}

/* Streams one file out as PUSH_START / PUSH_DATA / PUSH_END. The plugin
 * reassembles from the offsets, so a dropped frame is detectable instead of
 * silently shifting every later byte.
 *
 * The chunks leave from a timer, not from this call: sending a whole file in
 * one burst made send() return an error partway through, which ended the loop
 * without PUSH_END. A few chunks per tick let the link drain, and a refused
 * send just leaves the offset for the next tick. */
#define FILEX_PUSH_CHUNKS 2u
#define FILEX_PUSH_TICK_MS 10u

static void fx_push_finish(void)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    if (s_state.push_timer >= 0) {
        (void)ctx->time->timer_destroy(ctx, s_state.push_timer);
        s_state.push_timer = -1;
    }
    if (s_state.push_fd >= 0) {
        (void)ctx->fs->close(ctx, s_state.push_fd);
        s_state.push_fd = -1;
    }
    s_state.pushing = 0u;
}

static void fx_push_tick(const struct canopus_context_v1 *ctx, int32_t timer,
                         void *cookie)
{
    static uint8_t chunk[FILEX_CHUNK];
    static uint8_t frame[5u + FILEX_CHUNK];
    uint32_t sent = 0u;
    (void)cookie;
    if (ctx == 0 || timer != s_state.push_timer || !s_state.pushing) return;
    while (s_state.push_off < s_state.push_size && sent < FILEX_PUSH_CHUNKS) {
        uint32_t want = s_state.push_size - s_state.push_off;
        int32_t got;
        if (want > FILEX_CHUNK) want = FILEX_CHUNK;
        got = ctx->fs->read(ctx, s_state.push_fd, chunk, want);
        if (got <= 0 || (uint32_t)got != want) {
            fx_push_finish();
            fx_reply(FILEX_ERR_IO, s_state.push_off, s_state.push_size);
            return;
        }
        frame[0] = FILEX_EV_PUSH_DATA;
        fx_put_u32(frame + 1u, s_state.push_off);
        for (want = 0u; want < (uint32_t)got; want++) frame[5u + want] = chunk[want];
        if (ctx->connect->send(ctx, CANOPUS_CONNECT_BINARY, frame,
                               5u + (uint32_t)got) < 0)
            return; /* the link is full: keep the offset and retry next tick */
        s_state.push_off += (uint32_t)got;
        sent++;
    }
    if (s_state.push_off >= s_state.push_size) {
        uint8_t tail[1u];
        tail[0] = FILEX_EV_PUSH_END;
        (void)ctx->connect->send(ctx, CANOPUS_CONNECT_BINARY, tail, 1u);
        fx_push_finish();
        fx_reply(FILEX_OK, s_state.push_off, s_state.push_size);
    }
}

static void fx_push(const char *path)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    static char label[FILEX_NAME_MAX + 1u];
    uint8_t header[2u + FILEX_NAME_MAX + 4u];
    struct canopus_fs_stat st;
    int32_t fd;
    uint32_t n, name_len, start;

    if (s_state.pushing) {
        fx_reply(FILEX_ERR_BUSY, 0u, 0u);
        return;
    }
    if (ctx == 0 || ctx->fs == 0 || ctx->fs->open == 0 || ctx->fs->read == 0 ||
        ctx->fs->stat == 0 || ctx->connect == 0 || ctx->connect->send == 0 ||
        ctx->time == 0 || ctx->time->timer_create == 0) {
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
    /* The plugin names the saved file, so send the last path component. */
    start = fx_len(path, FILEX_PATH_MAX);
    while (start > 0u && path[start - 1u] != '/') start--;
    name_len = fx_len(path + start, FILEX_PATH_MAX) - start;
    if (name_len > FILEX_NAME_MAX) name_len = FILEX_NAME_MAX;
    fx_copy(label, sizeof(label), path + start, name_len);

    header[0] = FILEX_EV_PUSH_START;
    header[1] = (uint8_t)name_len;
    for (n = 0u; n < name_len; n++) header[2u + n] = (uint8_t)label[n];
    fx_put_u32(header + 2u + name_len, st.size);
    if (ctx->connect->send(ctx, CANOPUS_CONNECT_BINARY, header,
                           2u + name_len + 4u) < 0) {
        (void)ctx->fs->close(ctx, fd);
        fx_reply(FILEX_ERR_IO, 0u, 0u);
        return;
    }
    s_state.pushing = 1u;
    s_state.push_fd = fd;
    s_state.push_off = 0u;
    s_state.push_size = st.size;
    s_state.push_timer = ctx->time->timer_create(ctx, FILEX_PUSH_TICK_MS, 1,
                                                fx_push_tick, 0);
    if (s_state.push_timer < 0 ||
        ctx->time->timer_start(ctx, s_state.push_timer) < 0) {
        s_state.pushing = 0u;
        (void)ctx->fs->close(ctx, fd);
        s_state.push_fd = -1;
        fx_reply(FILEX_ERR_IO, 0u, 0u);
    }
}

/* An upload names a directory plus a file name, so the plugin can drop a file
 * into whatever directory the browser is showing. */
static int fx_begin(const uint8_t *data, uint32_t len)
{
    const struct canopus_context_v1 *ctx = s_state.ctx;
    uint32_t dir_len, name_len, size;
    if (ctx == 0 || ctx->fs == 0 || ctx->fs->open == 0) return -1;
    if (len < 7u) {
        fx_reply(FILEX_ERR_ARG, 0u, 0u);
        return 0;
    }
    dir_len = data[0];
    if (dir_len == 0u || len < 2u + dir_len) {
        fx_reply(FILEX_ERR_NAME, 0u, 0u);
        return 0;
    }
    name_len = data[1u + dir_len];
    if (name_len == 0u || len != 2u + dir_len + name_len + 4u) {
        fx_reply(FILEX_ERR_NAME, 0u, 0u);
        return 0;
    }
    for (uint32_t i = 0u; i < name_len; i++) {
        uint8_t c = data[2u + dir_len + i];
        if (c == '/' || c < 0x20u) {
            fx_reply(FILEX_ERR_NAME, 0u, 0u);
            return 0;
        }
    }
    size = fx_u32(data + 2u + dir_len + name_len);
    if (size == 0u) {
        fx_reply(FILEX_ERR_SIZE, 0u, 0u);
        return 0;
    }
    if (s_state.fd >= 0) fx_discard_transfer();
    {
        char dir[FILEX_PATH_MAX];
        uint32_t n = dir_len < sizeof(dir) - 1u ? dir_len : sizeof(dir) - 1u;
        fx_copy(dir, sizeof(dir), (const char *)(data + 1u), n);
        if (fx_join(s_state.path, sizeof(s_state.path), dir,
                    (const char *)(data + 2u + dir_len), name_len) != 0) {
            s_state.path[0] = '\0';
            fx_reply(FILEX_ERR_NAME, 0u, 0u);
            return 0;
        }
    }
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
    s_state.size = 0u;
    s_state.written = 0u;
    (void)fx_scan(s_state.cwd);
    fx_reply(FILEX_OK, written, size);
    return 0;
}

/* Reads a length-prefixed path argument and copies it into out. */
static int fx_arg_path(const uint8_t *data, uint32_t len, char *out, uint32_t cap,
                       uint32_t *rest)
{
    uint32_t n;
    if (len < 1u) return -1;
    n = data[0];
    if (n == 0u || len != 1u + n || n >= cap) return -1;
    fx_copy(out, cap, (const char *)(data + 1u), n);
    if (rest != 0) *rest = 1u + n;
    return 0;
}

static void fx_on_message(const struct canopus_context_v1 *ctx, uint32_t kind,
                          const void *data, uint32_t len, void *user_data)
{
    const uint8_t *frame = (const uint8_t *)data;
    char path[FILEX_PATH_MAX];
    (void)user_data;
    if (ctx == 0 || data == 0 || len == 0u) return;
    /* The listener belongs to this activation only; a message that arrives
     * after deactivate is dropped rather than writing through a stale fd. */
    if (!s_state.listening || s_state.ctx != ctx) return;
    if (kind != CANOPUS_CONNECT_BINARY) {
        if (kind == CANOPUS_CONNECT_TEXT) {
            uint8_t head[1u];
            head[0] = FILEX_EV_LIST_END;
            (void)ctx->connect->send(ctx, CANOPUS_CONNECT_BINARY, head, 1u);
        }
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
        if (fx_arg_path(frame + 1u, len - 1u, path, sizeof(path), 0) != 0) {
            fx_reply(FILEX_ERR_ARG, 0u, 0u);
            break;
        }
        fx_copy(s_state.cwd, sizeof(s_state.cwd), path, fx_len(path, sizeof(path)));
        fx_send_listing(s_state.cwd);
        break;
    case FILEX_OP_DELETE:
        if (fx_arg_path(frame + 1u, len - 1u, path, sizeof(path), 0) != 0 ||
            ctx->fs == 0 || ctx->fs->remove == 0) {
            fx_reply(FILEX_ERR_ARG, 0u, 0u);
            break;
        }
        fx_reply(ctx->fs->remove(ctx, path) == 0 ? FILEX_OK : FILEX_ERR_IO, 0u, 0u);
        (void)fx_scan(s_state.cwd);
        break;
    case FILEX_OP_GET:
        if (fx_arg_path(frame + 1u, len - 1u, path, sizeof(path), 0) != 0) {
            fx_reply(FILEX_ERR_NAME, 0u, 0u);
            break;
        }
        fx_push(path);
        break;
    case FILEX_OP_PING:
        fx_reply(FILEX_OK, s_state.entry_count, 0u);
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
    fx_section(t, 2u, s_state.cwd);
    rc = ctx->ui->end(t);
    if (rc != 0) return rc;
    if (s_state.entry_count == 0u) {
        fx_text(t, 10u, "空目录");
    }
    /* A row per entry: a directory reads "目录", a file its byte count. */
    for (i = 0u; i < s_state.entry_count; i++) {
        if (s_state.entries[i].is_dir) {
            fx_action(t, 20u + i, s_state.entries[i].name, "目录", EV_ENTRY + i);
        } else {
            fx_u32_text(value, sizeof(value), s_state.entries[i].size);
            fx_action(t, 20u + i, s_state.entries[i].name, value, EV_ENTRY + i);
        }
    }
    if (fx_len(s_state.cwd, sizeof(s_state.cwd)) > 1u)
        fx_button(t, 40u, "上一级", EV_UP);
    return 0;
}

static int fx_render_detail(const struct canopus_context_v1 *ctx,
                            struct canopus_ui_tree_v1 *t)
{
    const struct filex_entry *e;
    char value[24];
    int rc;
    if (s_state.selected >= s_state.entry_count) {
        s_state.detail = 0u;
        return fx_render_list(ctx, t);
    }
    e = &s_state.entries[s_state.selected];
    fx_section(t, 2u, e->name);
    rc = ctx->ui->end(t);
    if (rc != 0) return rc;
    fx_u32_text(value, sizeof(value), e->size);
    fx_status(t, 10u, "大小", value);
    fx_button(t, 30u, "发送到手机", EV_PUSH);
    fx_button(t, 31u, "删除", EV_DELETE);
    fx_button(t, 32u, "返回", EV_UP);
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
    if (s_state.cwd[0] == '\0') fx_copy(s_state.cwd, sizeof(s_state.cwd), "/", 1u);
    (void)fx_scan(s_state.cwd);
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
    if (id >= EV_ENTRY && id < EV_ENTRY + FILEX_ENTRIES) {
        uint32_t index = id - EV_ENTRY;
        if (index < s_state.entry_count && s_state.entries[index].is_dir) {
            char next[FILEX_PATH_MAX];
            if (fx_join(next, sizeof(next), s_state.cwd,
                        s_state.entries[index].name,
                        fx_len(s_state.entries[index].name,
                               sizeof(s_state.entries[index].name))) == 0) {
                /* Only descend when the directory really opens. Entering first
                 * and scanning after left the old listing on screen with the
                 * new path above it, which reads as an empty directory. */
                int rc = fx_scan(next);
                if (rc == FILEX_SCAN_OK) {
                    fx_copy(s_state.cwd, sizeof(s_state.cwd), next,
                            fx_len(next, sizeof(next)));
                    s_state.detail = 0u;
                    fx_notice("");
                } else {
                    static const char *const why[] = {
                        "目录服务不可用", "无法打开", "stat 不可用",
                        "受保护（Canopus 自己的状态）", "路径过长"};
                    fx_notice(why[rc - 1u]);
                }
            }
        } else {
            s_state.selected = index;
            s_state.detail = 1u;
            fx_notice("");
        }
    } else if (id == EV_UP) {
        if (s_state.detail) {
            s_state.detail = 0u;
        } else {
            char parent[FILEX_PATH_MAX];
            fx_parent(parent, sizeof(parent), s_state.cwd);
            if (fx_scan(parent) == FILEX_SCAN_OK)
                fx_copy(s_state.cwd, sizeof(s_state.cwd), parent,
                        fx_len(parent, sizeof(parent)));
        }
        fx_notice("");
    } else if (id == EV_DELETE) {
        char path[FILEX_PATH_MAX];
        if (s_state.selected < s_state.entry_count && ctx->fs != 0 &&
            ctx->fs->remove != 0 &&
            fx_join(path, sizeof(path), s_state.cwd,
                    s_state.entries[s_state.selected].name,
                    fx_len(s_state.entries[s_state.selected].name,
                           sizeof(s_state.entries[s_state.selected].name))) == 0) {
            (void)ctx->fs->remove(ctx, path);
            fx_notice("已删除");
        }
        s_state.detail = 0u;
        (void)fx_scan(s_state.cwd);
    } else if (id == EV_PUSH) {
        char path[FILEX_PATH_MAX];
        if (s_state.selected < s_state.entry_count &&
            fx_join(path, sizeof(path), s_state.cwd,
                    s_state.entries[s_state.selected].name,
                    fx_len(s_state.entries[s_state.selected].name,
                           sizeof(s_state.entries[s_state.selected].name))) == 0) {
            if (ctx->connect != 0 && ctx->connect->remote_listening != 0 &&
                ctx->connect->remote_listening(ctx) == 1) {
                fx_push(path);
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
    s_state.push_fd = -1;
    s_state.push_timer = -1;
    s_state.listening = 0;
    s_state.opened = 0u;
    s_state.detail = 0u;
    s_state.pushing = 0u;
    s_state.cwd[0] = '\0';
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
    s_state.notice[0] = '\0';
    s_state.entry_count = 0u;
    fx_copy(s_state.cwd, sizeof(s_state.cwd), "/data", 5u);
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
    /* A push may still be mid-flight when the module stops; release its fd and
     * tick timer before the context disappears. */
    if (s_state.ctx != 0 && s_state.pushing) fx_push_finish();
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
        canopus_status_put_u32(&tmp, 3u);
        canopus_status_put_u32(&tmp, (uint32_t)s_state.listening);
        canopus_status_put_u32(&tmp, s_state.entry_count);
        canopus_status_put_u32(&tmp, (uint32_t)s_state.fd >= 0 ? 1u : 0u);
        canopus_status_put_u32(&tmp, s_state.pushing);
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
